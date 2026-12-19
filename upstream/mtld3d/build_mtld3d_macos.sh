#!/bin/bash
# Build a reproducible macOS arm64 production release bundle of athei/mtld3d
# at a pinned upstream commit, optionally applying HedgehogWSI's opt-in
# present.immediateLatest patch, using strictly repo-local workspaces and caches.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)

pin="19efe9cec6632602e7e5a94e6f2ac409082988fa"
default_patch="$here/patches/0001-mtld3d-add-opt-in-immediate-latest-presenter.patch"

out="$root/out/mtld3d-build"
patch_arg="default"
source_repo="${MTLD3D_SOURCE:-https://github.com/athei/mtld3d.git}"
wine_sdk="${WINE_SDK:-}"
llvm_mingw="${LLVM_MINGW:-}"
arm64x_lld="${ARM64X_LLD:-}"
rust_stable="${RUST_STABLE:-1.100.1}"
perf=0
keep_work=0

usage() {
    cat <<'EOF'
Usage: build_mtld3d_macos.sh [OPTIONS]

Clone athei/mtld3d at the pinned commit, apply the opt-in latest-frame
presenter patch (unless --patch none is passed), build the official production
release bundle via `make PROD=1 bundle`, and copy the resulting archives and
build_info.json into out/mtld3d-build/ (or --out).

Options:
  --out <dir>                 Output directory (default: out/mtld3d-build)
  --patch <default|none|path> Patch mode or custom patch file path
                              (default: default)
  --source <url|path>         Upstream mtld3d Git repository URL or local path
                              (env: MTLD3D_SOURCE,
                               default: https://github.com/athei/mtld3d.git)
  --wine-sdk <dir>            Optional Wine SDK directory (env: WINE_SDK;
                              when unset, mtld3d Makefile auto-fetches pinned
                              Mach9 v0.8.0)
  --llvm-mingw <dir>          Required llvm-mingw toolchain directory
                              (env: LLVM_MINGW)
  --arm64x-lld <path>         Path to ARM64X-capable lld-link executable
                              (env: ARM64X_LLD; defaults to
                              $LLVM_MINGW/bin/lld-link when executable)
  --rust-stable <ver>         Rust stable toolchain version for mtld3d
                              (env: RUST_STABLE, default: 1.100.1)
  --perf                      Pass PERF=1 to `make PROD=1 bundle`
  --keep-work                 Preserve temporary workspace under .cache/ on exit
  -h, --help                  Show this help message and exit
EOF
}

require_value() {
    if [[ $# -lt 2 || -z "$2" ]]; then
        echo "Error: missing value for $1" >&2
        usage >&2
        exit 2
    fi
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --out)
            require_value "$@"
            out=$2
            shift 2
            ;;
        --out=*)
            out=${1#*=}
            if [[ -z "$out" ]]; then
                echo "Error: missing value for --out" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --patch)
            require_value "$@"
            patch_arg=$2
            shift 2
            ;;
        --patch=*)
            patch_arg=${1#*=}
            if [[ -z "$patch_arg" ]]; then
                echo "Error: missing value for --patch" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --source)
            require_value "$@"
            source_repo=$2
            shift 2
            ;;
        --source=*)
            source_repo=${1#*=}
            if [[ -z "$source_repo" ]]; then
                echo "Error: missing value for --source" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --wine-sdk)
            require_value "$@"
            wine_sdk=$2
            shift 2
            ;;
        --wine-sdk=*)
            wine_sdk=${1#*=}
            if [[ -z "$wine_sdk" ]]; then
                echo "Error: missing value for --wine-sdk" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --llvm-mingw)
            require_value "$@"
            llvm_mingw=$2
            shift 2
            ;;
        --llvm-mingw=*)
            llvm_mingw=${1#*=}
            if [[ -z "$llvm_mingw" ]]; then
                echo "Error: missing value for --llvm-mingw" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --arm64x-lld)
            require_value "$@"
            arm64x_lld=$2
            shift 2
            ;;
        --arm64x-lld=*)
            arm64x_lld=${1#*=}
            if [[ -z "$arm64x_lld" ]]; then
                echo "Error: missing value for --arm64x-lld" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --rust-stable)
            require_value "$@"
            rust_stable=$2
            shift 2
            ;;
        --rust-stable=*)
            rust_stable=${1#*=}
            if [[ -z "$rust_stable" ]]; then
                echo "Error: missing value for --rust-stable" >&2
                usage >&2
                exit 2
            fi
            shift
            ;;
        --perf)
            perf=1
            shift
            ;;
        --keep-work)
            keep_work=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Error: unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

host_os=$(uname -s)
host_arch=$(uname -m)
if [[ "$host_os" != "Darwin" || "$host_arch" != "arm64" ]]; then
    echo "Error: this build requires a macOS arm64 (Apple Silicon) host (detected: $host_os $host_arch)." >&2
    echo "See mtld3d docs/BUILDING.md for supported build environments." >&2
    exit 1
fi

missing_tools=()
for tool in git make python3 rustup; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        missing_tools+=("$tool")
    fi
done
if [[ ${#missing_tools[@]} -gt 0 ]]; then
    echo "Error: missing required host tool(s): ${missing_tools[*]}" >&2
    echo "Install the prerequisites listed in mtld3d docs/BUILDING.md and retry." >&2
    exit 1
fi

if [[ -z "$llvm_mingw" ]]; then
    echo "Error: LLVM_MINGW is not set. Pass --llvm-mingw <dir> or export LLVM_MINGW." >&2
    echo "See mtld3d docs/BUILDING.md for llvm-mingw toolchain setup instructions." >&2
    exit 1
fi
if [[ ! -d "$llvm_mingw" ]]; then
    echo "Error: LLVM_MINGW directory does not exist: $llvm_mingw" >&2
    echo "See mtld3d docs/BUILDING.md for llvm-mingw toolchain setup instructions." >&2
    exit 1
fi
llvm_mingw=$(cd "$llvm_mingw" && pwd -P)

if [[ -z "$arm64x_lld" ]]; then
    candidate_lld="$llvm_mingw/bin/lld-link"
    if [[ -x "$candidate_lld" ]]; then
        arm64x_lld="$candidate_lld"
    else
        echo "Error: ARM64X_LLD is not set and $candidate_lld is not executable." >&2
        echo "Pass --arm64x-lld <path> or export ARM64X_LLD (see mtld3d docs/BUILDING.md)." >&2
        exit 1
    fi
else
    if [[ -x "$arm64x_lld" ]]; then
        arm64x_lld="$(cd "$(dirname "$arm64x_lld")" && pwd -P)/$(basename "$arm64x_lld")"
    elif resolved_lld=$(command -v "$arm64x_lld" 2>/dev/null); then
        arm64x_lld="$resolved_lld"
    else
        echo "Error: ARM64X_LLD is not executable: $arm64x_lld" >&2
        echo "Pass --arm64x-lld <path> or export ARM64X_LLD (see mtld3d docs/BUILDING.md)." >&2
        exit 1
    fi
fi

if [[ -n "$wine_sdk" ]]; then
    if [[ ! -d "$wine_sdk" ]]; then
        echo "Error: WINE_SDK directory does not exist: $wine_sdk" >&2
        echo "Omit --wine-sdk / WINE_SDK to let mtld3d auto-fetch pinned Mach9 v0.8.0, or see mtld3d docs/BUILDING.md." >&2
        exit 1
    fi
    wine_sdk=$(cd "$wine_sdk" && pwd -P)
fi

case "$patch_arg" in
    default)
        patch_mode="default"
        patch_file="$default_patch"
        ;;
    none)
        patch_mode="none"
        patch_file=""
        ;;
    *)
        patch_mode="custom"
        patch_file="$patch_arg"
        ;;
esac

if [[ -n "$patch_file" ]]; then
    if [[ ! -f "$patch_file" ]]; then
        echo "Error: patch file not found: $patch_file" >&2
        exit 1
    fi
    patch_file="$(cd "$(dirname "$patch_file")" && pwd -P)/$(basename "$patch_file")"
fi

if [[ -d "$source_repo" ]]; then
    source_repo=$(cd "$source_repo" && pwd -P)
fi

mkdir -p "$root/.cache" "$out"
out=$(cd "$out" && pwd -P)

work=""
cleanup() {
    if [[ -n "$work" && -d "$work" ]]; then
        if [[ "$keep_work" == "1" ]]; then
            echo "Keeping temporary workspace: $work" >&2
        else
            rm -rf "$work"
        fi
    fi
}
trap cleanup EXIT

work=$(mktemp -d "$root/.cache/mtld3d-build.XXXXXXXX")
mkdir -p "$work/tmp"
export TMPDIR="$work/tmp/"

echo "Building mtld3d ($pin, patch=$patch_mode, rust=$rust_stable, perf=$perf) in $work"

git clone --no-checkout --no-hardlinks "$source_repo" "$work/mtld3d"
cd "$work/mtld3d"
git fetch --tags origin
if ! git cat-file -e "${pin}^{commit}" 2>/dev/null; then
    git fetch origin "$pin"
fi
git checkout --detach "$pin"

actual_head=$(git rev-parse HEAD)
if [[ "$actual_head" != "$pin" ]]; then
    echo "Error: checked out HEAD ($actual_head) does not match pinned commit ($pin)." >&2
    exit 1
fi

if [[ -n "$patch_file" ]]; then
    echo "Applying patch: $patch_file"
    git apply --check --whitespace=error-all "$patch_file"
    git apply --whitespace=error-all "$patch_file"
    if [[ -f "windows/tests/tests/e2e/present_latest.rs" ]]; then
        git add -N "windows/tests/tests/e2e/present_latest.rs"
    fi
else
    echo "Skipping patch application (--patch none)"
fi

build_id=$(git describe --tags --always --match 'v[0-9]*' 2>/dev/null || echo "$pin")

make_args=(
    "PROD=1"
    "RUST_STABLE=$rust_stable"
    "LLVM_MINGW=$llvm_mingw"
    "ARM64X_LLD=$arm64x_lld"
)
if [[ -n "$wine_sdk" ]]; then
    make_args+=("WINE_SDK=$wine_sdk")
fi
if [[ "$perf" == "1" ]]; then
    make_args+=("PERF=1")
fi

echo "Running: make ${make_args[*]} bundle"
make "${make_args[@]}" bundle

main_archive="$work/mtld3d/windows/target/mtld3d.tar.xz"
debug_archive="$work/mtld3d/windows/target/mtld3d-debug.tar.xz"

if [[ ! -f "$main_archive" ]]; then
    echo "Error: expected release archive not found: $main_archive" >&2
    exit 1
fi
if [[ ! -f "$debug_archive" ]]; then
    echo "Error: expected debug archive not found: $debug_archive" >&2
    exit 1
fi

cp "$main_archive" "$out/mtld3d.tar.xz"
cp "$debug_archive" "$out/mtld3d-debug.tar.xz"

python3 - \
    "$out/build_info.json" \
    "$source_repo" \
    "$pin" \
    "$build_id" \
    "$patch_mode" \
    "$patch_file" \
    "$rust_stable" \
    "$perf" \
    "$out/mtld3d.tar.xz" \
    "$out/mtld3d-debug.tar.xz" <<'PYEOF'
import datetime
import hashlib
import json
import os
import sys

(
    out_json,
    upstream_repo,
    upstream_pin,
    build_id,
    patch_mode,
    patch_file,
    rust_stable,
    perf_flag,
    main_archive,
    debug_archive,
) = sys.argv[1:11]


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def archive_meta(path):
    return {
        "sha256": sha256_file(path),
        "size": os.path.getsize(path),
    }


info = {
    "upstream_repo": upstream_repo,
    "upstream_pin": upstream_pin,
    "build_id": build_id,
    "patch_mode": patch_mode,
    "patch_sha256": sha256_file(patch_file) if patch_file else None,
    "rust_stable": rust_stable,
    "perf": perf_flag == "1",
    "built_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "archives": {
        "mtld3d.tar.xz": archive_meta(main_archive),
        "mtld3d-debug.tar.xz": archive_meta(debug_archive),
    },
}

with open(out_json, "w", encoding="utf-8") as fh:
    json.dump(info, fh, indent=2)
    fh.write("\n")
PYEOF

printf 'MTLD3D_ARCHIVE=%s\n' "$out/mtld3d.tar.xz"
printf 'MTLD3D_DEBUG_ARCHIVE=%s\n' "$out/mtld3d-debug.tar.xz"
printf 'BUILD_INFO=%s\n' "$out/build_info.json"
