#!/bin/bash
# Build HedgehogWSI's patched DXMT v0.72 native Windows PE DLLs (dxgi.dll,
# d3d11.dll, d3d10core.dll) for x86_64 and/or i386 (WoW64) on macOS without
# modifying /Applications/CrossOver.app or building Wine/LLVM-15.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)

pin=3d8d2aa15564401cbc978014950b14aa87c686c0
arch_mode=${HWSI_DXMT_ARCH:-both}
out="$root/out/dxmt-build"
crossover_app="/Applications/CrossOver.app"
winemetal_x64=""
winemetal_x32=""
metallib_source=""
source_repo=${DXMT_SOURCE:-https://github.com/3Shain/dxmt.git}
patch_path="$here/patches/v0.72/0001-dxmt-add-opt-in-async-latest-frame-presenter.patch"
llvm_mingw_dir="${LLVM_MINGW_DIR:-}"

llvm_mingw_release="20231017"
llvm_mingw_name="llvm-mingw-20231017-ucrt-macos-universal"
llvm_mingw_url="https://github.com/mstorsjo/llvm-mingw/releases/download/${llvm_mingw_release}/${llvm_mingw_name}.tar.xz"

work=""
cleanup() {
    if [[ -n "$work" && -d "$work" ]]; then
        rm -rf "$work"
    fi
}
trap cleanup EXIT

usage() {
    cat <<'EOF'
Usage: build_dxmt_macos.sh [OPTIONS]

Build patched DXMT v0.72 native Windows PE DLLs (dxgi.dll, d3d11.dll,
d3d10core.dll) for macOS CrossOver/Wine into out/dxmt-build/{x64,x32}/.

Options:
  --arch <x86_64|i386|both>   Target architecture(s) (default: both)
  --out <dir>                 Output directory (default: out/dxmt-build)
  --crossover-app <path>      Read-only CrossOver.app bundle path
                              (default: /Applications/CrossOver.app)
  --winemetal-x64 <path>      Override read-only x86_64 winemetal.dll path
  --winemetal-x32 <path>      Override read-only i386 winemetal.dll path
  --metallib-source <path>    Path to raw .metallib or unmodified v0.72 d3d11.dll
  --source <url|path>         DXMT Git repository URL or local path
                              (env: DXMT_SOURCE, default: upstream 3Shain/dxmt)
  --patch <path|none>         Patch file to apply, or 'none' for stock control
                              (default: patches/v0.72/0001-dxmt-add-opt-in-async-latest-frame-presenter.patch)
  --llvm-mingw <dir>          Path to llvm-mingw root or bin directory
  -h, --help                  Show this help message and exit

Environment:
  DXMT_SOURCE=<url|path>      Override upstream DXMT Git repository
  HWSI_DXMT_ARCH=<mode>       Override default --arch (x86_64, i386, or both)
  HWSI_DXMT_EXTRACT_METALLIB=1
                              Skip Xcode metal compiler and extract MTLB blob
  LLVM_MINGW_DIR=<dir>        Override default --llvm-mingw path
EOF
}

require_arg() {
    local opt=$1
    local count=$2
    if [[ "$count" -lt 2 ]]; then
        echo "Missing value for $opt" >&2
        usage >&2
        exit 2
    fi
}

resolve_abs_path() {
    local p=$1
    if [[ -z "$p" ]]; then
        return 0
    fi
    case "$p" in
        /*)
            printf '%s\n' "$p"
            ;;
        *)
            printf '%s/%s\n' "$PWD" "$p"
            ;;
    esac
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch)
            require_arg "$1" "$#"
            arch_mode=$2
            shift 2
            ;;
        --arch=*)
            arch_mode=${1#*=}
            shift
            ;;
        --out)
            require_arg "$1" "$#"
            out=$2
            shift 2
            ;;
        --out=*)
            out=${1#*=}
            shift
            ;;
        --crossover-app)
            require_arg "$1" "$#"
            crossover_app=$2
            shift 2
            ;;
        --crossover-app=*)
            crossover_app=${1#*=}
            shift
            ;;
        --winemetal-x64)
            require_arg "$1" "$#"
            winemetal_x64=$2
            shift 2
            ;;
        --winemetal-x64=*)
            winemetal_x64=${1#*=}
            shift
            ;;
        --winemetal-x32)
            require_arg "$1" "$#"
            winemetal_x32=$2
            shift 2
            ;;
        --winemetal-x32=*)
            winemetal_x32=${1#*=}
            shift
            ;;
        --metallib-source)
            require_arg "$1" "$#"
            metallib_source=$2
            shift 2
            ;;
        --metallib-source=*)
            metallib_source=${1#*=}
            shift
            ;;
        --source)
            require_arg "$1" "$#"
            source_repo=$2
            shift 2
            ;;
        --source=*)
            source_repo=${1#*=}
            shift
            ;;
        --patch)
            require_arg "$1" "$#"
            patch_path=$2
            shift 2
            ;;
        --patch=*)
            patch_path=${1#*=}
            shift
            ;;
        --llvm-mingw)
            require_arg "$1" "$#"
            llvm_mingw_dir=$2
            shift 2
            ;;
        --llvm-mingw=*)
            llvm_mingw_dir=${1#*=}
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "$arch_mode" in
    x86_64)
        archs=(x86_64)
        ;;
    i386)
        archs=(i386)
        ;;
    both)
        archs=(x86_64 i386)
        ;;
    *)
        echo "Unsupported --arch value: $arch_mode (expected x86_64, i386, or both)" >&2
        exit 2
        ;;
esac

if [[ $(uname -s) != Darwin ]]; then
    echo "This build requires macOS." >&2
    exit 1
fi

out=$(resolve_abs_path "$out")
crossover_app=$(resolve_abs_path "$crossover_app")
if [[ -n "$winemetal_x64" ]]; then
    winemetal_x64=$(resolve_abs_path "$winemetal_x64")
else
    winemetal_x64="$crossover_app/Contents/SharedSupport/CrossOver/lib/dxmt/x86_64-windows/winemetal.dll"
fi
if [[ -n "$winemetal_x32" ]]; then
    winemetal_x32=$(resolve_abs_path "$winemetal_x32")
else
    winemetal_x32="$crossover_app/Contents/SharedSupport/CrossOver/lib/dxmt/i386-windows/winemetal.dll"
fi
if [[ -n "$metallib_source" ]]; then
    metallib_source=$(resolve_abs_path "$metallib_source")
fi
if [[ "$patch_path" != "none" ]]; then
    patch_path=$(resolve_abs_path "$patch_path")
fi
if [[ -n "$llvm_mingw_dir" ]]; then
    llvm_mingw_dir=$(resolve_abs_path "$llvm_mingw_dir")
fi
if [[ -d "$source_repo" ]]; then
    source_repo=$(cd "$source_repo" && pwd -P)
fi

for req_cmd in git python3 shasum xxd; do
    if ! command -v "$req_cmd" >/dev/null 2>&1; then
        echo "Missing required tool: $req_cmd" >&2
        exit 1
    fi
done

for target_arch in "${archs[@]}"; do
    if [[ "$target_arch" == "x86_64" ]]; then
        wm_check="$winemetal_x64"
    else
        wm_check="$winemetal_x32"
    fi
    if [[ ! -r "$wm_check" ]]; then
        echo "Missing readable winemetal.dll for $target_arch: $wm_check" >&2
        exit 1
    fi
done

if [[ "$patch_path" != "none" && ! -r "$patch_path" ]]; then
    echo "Missing patch file: $patch_path" >&2
    exit 1
fi

mkdir -p "$root/.cache" "$out"
work=$(mktemp -d "$root/.cache/dxmt-build.XXXXXXXX")
mkdir -p "$work/tmp"
export TMPDIR="$work/tmp/"

MESON_BIN=""
resolve_meson() {
    local venv_dir="$root/.cache/dxmt-meson-venv"
    if command -v meson >/dev/null 2>&1 && command -v ninja >/dev/null 2>&1; then
        MESON_BIN=$(command -v meson)
        return 0
    fi
    if [[ ! -x "$venv_dir/bin/meson" || ! -x "$venv_dir/bin/ninja" ]]; then
        echo "Creating private Meson + Ninja venv in $venv_dir"
        python3 -m venv "$venv_dir"
        PIP_CACHE_DIR="$root/.cache/pip" "$venv_dir/bin/pip" install --quiet meson ninja
    fi
    export PATH="$venv_dir/bin:$PATH"
    MESON_BIN="$venv_dir/bin/meson"
}

check_mingw_tools() {
    local target_arch prefix tool
    for target_arch in "${archs[@]}"; do
        if [[ "$target_arch" == "x86_64" ]]; then
            prefix="x86_64-w64-mingw32"
        else
            prefix="i686-w64-mingw32"
        fi
        for tool in gcc g++ ar strip windres dlltool; do
            command -v "${prefix}-${tool}" >/dev/null 2>&1 || return 1
        done
    done
    return 0
}

resolve_llvm_mingw() {
    local candidate_bin=""
    if [[ -n "$llvm_mingw_dir" ]]; then
        if [[ -d "$llvm_mingw_dir/bin" ]]; then
            candidate_bin="$llvm_mingw_dir/bin"
        elif [[ -d "$llvm_mingw_dir" ]]; then
            candidate_bin="$llvm_mingw_dir"
        else
            echo "Invalid --llvm-mingw directory: $llvm_mingw_dir" >&2
            exit 1
        fi
        export PATH="$candidate_bin:$PATH"
        if ! check_mingw_tools; then
            echo "Required llvm-mingw compilers/dlltool not found in $candidate_bin" >&2
            exit 1
        fi
        return 0
    fi

    if check_mingw_tools; then
        return 0
    fi

    local cache_base="$root/.cache/llvm-mingw"
    local install_dir="$cache_base/$llvm_mingw_name"
    local archive_path="$cache_base/${llvm_mingw_name}.tar.xz"
    local part_path="${archive_path}.part"
    mkdir -p "$cache_base"

    if [[ ! -d "$install_dir/bin" ]]; then
        if [[ ! -f "$archive_path" ]]; then
            echo "Downloading $llvm_mingw_name into $cache_base"
            curl -fL --retry 3 "$llvm_mingw_url" -o "$part_path"
            mv "$part_path" "$archive_path"
        fi
        echo "Extracting $archive_path into $cache_base"
        tar -xJf "$archive_path" -C "$cache_base"
    fi

    export PATH="$install_dir/bin:$PATH"
    if ! check_mingw_tools; then
        echo "Required llvm-mingw compilers/dlltool not found after extracting $install_dir" >&2
        exit 1
    fi
}

resolve_meson
resolve_llvm_mingw

echo "Cloning DXMT v0.72 ($pin) into $work/dxmt"
git clone --no-checkout --no-hardlinks "$source_repo" "$work/dxmt"
cd "$work/dxmt"
git checkout --detach "$pin"
actual_head=$(git rev-parse HEAD)
if [[ "$actual_head" != "$pin" ]]; then
    echo "Pinned commit mismatch: expected $pin, got $actual_head" >&2
    exit 1
fi
git submodule update --init include/native/directx

if [[ "$patch_path" != "none" ]]; then
    patch_sha256=$(shasum -a 256 "$patch_path" | awk '{print $1}')
    echo "Applying patch: $patch_path"
    git apply --check --whitespace=error-all "$patch_path"
    git apply --whitespace=error-all "$patch_path"
else
    patch_sha256="none"
    echo "Skipping patch (--patch none: stock control build)"
fi

# Prepare dxmt_command.metallib and src/dxmt/dxmt_command.h
metallib_file="$work/dxmt_command.metallib"
metallib_mode=""

if [[ -z "$metallib_source" && "${HWSI_DXMT_EXTRACT_METALLIB:-0}" != "1" ]] \
    && xcrun -sdk macosx --find metal >/dev/null 2>&1 \
    && xcrun -sdk macosx --find metallib >/dev/null 2>&1; then
    echo "Compiling src/dxmt/dxmt_command.metal with Xcode metal (-std=metal3.1)"
    xcrun -sdk macosx metal -std=metal3.1 -c "$work/dxmt/src/dxmt/dxmt_command.metal" -o "$work/dxmt_command.air"
    xcrun -sdk macosx metallib "$work/dxmt_command.air" -o "$metallib_file"
    metallib_mode="xcode_metal"
else
    effective_metallib_src="$metallib_source"
    if [[ -z "$effective_metallib_src" ]]; then
        effective_metallib_src="$crossover_app/Contents/SharedSupport/CrossOver/lib/dxmt/x86_64-windows/d3d11.dll"
    fi
    if [[ ! -r "$effective_metallib_src" ]]; then
        echo "Missing readable metallib source: $effective_metallib_src" >&2
        exit 1
    fi
    echo "Extracting/validating dxmt_command.metallib from $effective_metallib_src"
    metallib_mode=$(python3 - "$effective_metallib_src" "$metallib_file" <<'PY'
import struct
import sys

src_path, dst_path = sys.argv[1], sys.argv[2]
MIN_SIZE = 4096
MAX_SIZE = 2 * 1024 * 1024
REQUIRED_SYMBOLS = (b"fs_present_quad", b"clear_texture_2d_float")

with open(src_path, "rb") as f:
    data = f.read()

def validate_blob(blob):
    if len(blob) < 24 or blob[:4] != b"MTLB":
        return False
    size = struct.unpack_from("<Q", blob, 16)[0]
    if not (MIN_SIZE <= size <= MAX_SIZE):
        return False
    if size > len(blob):
        return False
    payload = blob[:size]
    return all(sym in payload for sym in REQUIRED_SYMBOLS)

if data[:4] == b"MTLB":
    if not validate_blob(data):
        sys.stderr.write(f"Invalid raw .metallib file: {src_path}\n")
        sys.exit(1)
    size = struct.unpack_from("<Q", data, 16)[0]
    with open(dst_path, "wb") as f:
        f.write(data[:size])
    print("raw_metallib")
    sys.exit(0)

matches = []
pos = 0
while True:
    idx = data.find(b"MTLB", pos)
    if idx < 0:
        break
    pos = idx + 1
    if idx + 24 > len(data):
        continue
    size = struct.unpack_from("<Q", data, idx + 16)[0]
    if not (MIN_SIZE <= size <= MAX_SIZE):
        continue
    if idx + size > len(data):
        continue
    candidate = data[idx : idx + size]
    if all(sym in candidate for sym in REQUIRED_SYMBOLS):
        matches.append(candidate)

if not matches:
    sys.stderr.write(f"Failed to extract valid v0.72 MTLB blob from {src_path}\n")
    sys.exit(1)

unique = set(matches)
if len(unique) > 1:
    sys.stderr.write(f"Ambiguous MTLB blobs ({len(unique)} distinct candidates) in {src_path}\n")
    sys.exit(1)

with open(dst_path, "wb") as f:
    f.write(matches[0])
print("extracted_from_d3d11")
PY
)
fi

if xxd -n dxmt_command -i "$metallib_file" > "$work/dxmt_command.h.raw" 2>/dev/null; then
    :
else
    (cd "$work" && xxd -i "$(basename "$metallib_file")") > "$work/dxmt_command.h.raw"
fi

python3 - "$work/dxmt_command.h.raw" "$work/dxmt/src/dxmt/dxmt_command.h" <<'PY'
import re
import sys

raw_path, out_path = sys.argv[1], sys.argv[2]
with open(raw_path, "r", encoding="utf-8") as f:
    content = f.read()

content, n_arr = re.subn(
    r"(?m)^unsigned\s+char\s+[A-Za-z0-9_]+\[\]",
    "unsigned char dxmt_command[]",
    content,
    count=1,
)
content, n_len = re.subn(
    r"(?m)^unsigned\s+int\s+[A-Za-z0-9_]+_len\b",
    "unsigned int dxmt_command_len",
    content,
    count=1,
)

if n_arr != 1 or n_len != 1:
    sys.stderr.write("Failed to normalize xxd symbols in dxmt_command.h\n")
    sys.exit(1)

with open(out_path, "w", encoding="utf-8") as f:
    f.write(content)
PY

# Generate winemetal PE import libraries for each selected architecture
mkdir -p "$work/dxmt/toolchains"

generate_winemetal_import_lib() {
    local target_arch=$1
    local wm_dll=$2
    local dlltool_bin=$3
    local def_file="$work/dxmt/toolchains/winemetal-${target_arch}.def"
    local lib_file="$work/dxmt/toolchains/libwinemetal-${target_arch}.dll.a"

    python3 - "$wm_dll" "$def_file" <<'PY'
import struct
import sys

dll_path, def_path = sys.argv[1], sys.argv[2]
with open(dll_path, "rb") as f:
    data = f.read()

if len(data) < 0x40 or data[:2] != b"MZ":
    sys.stderr.write(f"Not a valid PE file (missing MZ): {dll_path}\n")
    sys.exit(1)

pe_off = struct.unpack_from("<I", data, 0x3C)[0]
if pe_off + 24 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
    sys.stderr.write(f"Not a valid PE file (missing PE signature): {dll_path}\n")
    sys.exit(1)

_, num_sections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
opt_off = pe_off + 24
magic = struct.unpack_from("<H", data, opt_off)[0]
if magic == 0x10B:
    data_dir_off = opt_off + 96
elif magic == 0x20B:
    data_dir_off = opt_off + 112
else:
    sys.stderr.write(f"Unsupported PE optional header magic 0x{magic:x} in {dll_path}\n")
    sys.exit(1)

sec_off = opt_off + opt_size
sections = []
for i in range(num_sections):
    off = sec_off + i * 40
    vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
    sections.append((vaddr, max(vsize, raw_size), raw_ptr))

def rva_to_off(rva):
    for vaddr, span, raw_ptr in sections:
        if vaddr <= rva < vaddr + span:
            file_off = raw_ptr + (rva - vaddr)
            if file_off < len(data):
                return file_off
    raise ValueError(f"RVA 0x{rva:x} not mapped in any section")

def read_cstr(off):
    end = data.index(b"\x00", off)
    return data[off:end].decode("ascii")

export_rva, _ = struct.unpack_from("<II", data, data_dir_off)
if export_rva == 0:
    sys.stderr.write(f"No export directory in {dll_path}\n")
    sys.exit(1)

exp_off = rva_to_off(export_rva)
num_names = struct.unpack_from("<I", data, exp_off + 24)[0]
names_rva = struct.unpack_from("<I", data, exp_off + 32)[0]
names_off = rva_to_off(names_rva)

exports = []
for i in range(num_names):
    name_rva = struct.unpack_from("<I", data, names_off + i * 4)[0]
    exports.append(read_cstr(rva_to_off(name_rva)))

if not exports:
    sys.stderr.write(f"Export table is empty in {dll_path}\n")
    sys.exit(1)

with open(def_path, "w", encoding="utf-8") as f:
    f.write("LIBRARY winemetal.dll\nEXPORTS\n")
    for sym in exports:
        f.write(sym + "\n")
PY

    "$dlltool_bin" -d "$def_file" -l "$lib_file" -D winemetal.dll
}

for target_arch in "${archs[@]}"; do
    if [[ "$target_arch" == "x86_64" ]]; then
        echo "Generating x86_64 winemetal import library from $winemetal_x64"
        generate_winemetal_import_lib "x86_64" "$winemetal_x64" "x86_64-w64-mingw32-dlltool"
    else
        echo "Generating i386 winemetal import library from $winemetal_x32"
        generate_winemetal_import_lib "i386" "$winemetal_x32" "i686-w64-mingw32-dlltool"
    fi
done

# Configure ephemeral Meson build files in $work/dxmt
cat > "$work/dxmt/src/winemetal/meson.build" <<'EOF'
if host_machine.cpu_family() == 'x86_64'
  winemetal_arch = 'x86_64'
elif host_machine.cpu_family() == 'x86'
  winemetal_arch = 'i386'
else
  error('Unsupported cpu_family for winemetal import library: ' + host_machine.cpu_family())
endif

winemetal_import_lib = meson.project_source_root() / 'toolchains' / ('libwinemetal-' + winemetal_arch + '.dll.a')

winemetal_dep = declare_dependency(
  include_directories : include_directories('.'),
  link_args           : [winemetal_import_lib],
)
EOF

# Remove the darwin subdir conditional block in src/airconv/meson.build
# (read entire file before writing)
python3 - "$work/dxmt/src/airconv/meson.build" <<'PY'
import re
import sys

path = sys.argv[1]
with open(path, "r", encoding="utf-8") as f:
    content = f.read()

pattern = re.compile(
    r"(?m)^[ \t]*if\b[^\n]*\n(?:[ \t]*(?:#[^\n]*)?\n)*[ \t]*subdir\(\s*['\"]darwin['\"]\s*\)[ \t]*(?:#[^\n]*)?\n(?:[ \t]*(?:#[^\n]*)?\n)*[ \t]*endif[ \t]*(?:#[^\n]*)?\n?"
)
new_content, count = pattern.subn("", content)
if count == 0:
    sys.stderr.write(f"Failed to locate if ... subdir('darwin') ... endif block in {path}\n")
    sys.exit(1)

with open(path, "w", encoding="utf-8") as f:
    f.write(new_content)
PY

# Skip metal shader codegen in src/dxmt/meson.build: remove dxmt_shaders_ir
# and dxmt_shaders_lib, and replace dxmt_shaders_header with []
python3 - "$work/dxmt/src/dxmt/meson.build" <<'PY'
import re
import sys

path = sys.argv[1]
with open(path, "r", encoding="utf-8") as f:
    text = f.read()

def replace_assignment(src, var_name, replacement):
    m = re.search(rf"(?m)^([ \t]*){re.escape(var_name)}\s*=", src)
    if not m:
        return src, False
    start = m.start()
    indent = m.group(1)
    pos = m.end()
    depth = 0
    in_str = False
    str_ch = ""
    n = len(src)

    while pos < n:
        ch = src[pos]
        if in_str:
            if ch == "\\" and pos + 1 < n:
                pos += 2
                continue
            if ch == str_ch:
                in_str = False
        else:
            if ch in ("'", '"'):
                in_str = True
                str_ch = ch
            elif ch == "#":
                nl = src.find("\n", pos)
                if nl < 0:
                    pos = n
                    break
                pos = nl
                continue
            elif ch in "([":
                depth += 1
            elif ch in ")]":
                depth = max(0, depth - 1)
            elif ch == "\n" and depth == 0:
                if replacement == "":
                    pos += 1
                break
        pos += 1

    if replacement == "":
        return src[:start] + src[pos:], True
    return src[:start] + f"{indent}{replacement}" + src[pos:], True

for var_name, replacement in (
    ("dxmt_shaders_ir", ""),
    ("dxmt_shaders_lib", ""),
    ("dxmt_shaders_header", "dxmt_shaders_header = []"),
):
    text, found = replace_assignment(text, var_name, replacement)
    if not found:
        sys.stderr.write(f"Failed to locate {var_name} in {path}\n")
        sys.exit(1)

with open(path, "w", encoding="utf-8") as f:
    f.write(text)
PY

find_built_dll() {
    local builddir=$1
    local dll_name=$2
    local found=""
    local count=0
    local candidate
    while IFS= read -r candidate; do
        if [[ -n "$candidate" ]]; then
            found=$candidate
            count=$((count + 1))
        fi
    done < <(find "$builddir/src" -name "$dll_name" -type f)
    if [[ "$count" -ne 1 ]]; then
        echo "Expected exactly 1 built $dll_name under $builddir/src, found $count" >&2
        exit 1
    fi
    printf '%s\n' "$found"
}

verify_output_dll() {
    local dll_path=$1
    local wm_dll=$2
    python3 - "$dll_path" "$wm_dll" <<'PY'
import struct
import sys

dll_path, wm_path = sys.argv[1], sys.argv[2]

def parse_pe_layout(data, path):
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise ValueError(f"Not a valid PE file (missing MZ): {path}")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_off + 24 > len(data) or data[pe_off : pe_off + 4] != b"PE\x00\x00":
        raise ValueError(f"Not a valid PE file (missing PE signature): {path}")
    _, num_sections, _, _, _, opt_size, _ = struct.unpack_from("<HHIIIHH", data, pe_off + 4)
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic == 0x10B:
        data_dir_off = opt_off + 96
        is_pe64 = False
    elif magic == 0x20B:
        data_dir_off = opt_off + 112
        is_pe64 = True
    else:
        raise ValueError(f"Unsupported PE optional header magic 0x{magic:x} in {path}")
    sec_off = opt_off + opt_size
    sections = []
    for i in range(num_sections):
        off = sec_off + i * 40
        vsize, vaddr, raw_size, raw_ptr = struct.unpack_from("<IIII", data, off + 8)
        sections.append((vaddr, max(vsize, raw_size), raw_ptr))
    return is_pe64, data_dir_off, sections

def rva_to_off(data, sections, rva):
    for vaddr, span, raw_ptr in sections:
        if vaddr <= rva < vaddr + span:
            file_off = raw_ptr + (rva - vaddr)
            if file_off < len(data):
                return file_off
    raise ValueError(f"RVA 0x{rva:x} not mapped in any section")

def read_cstr(data, off):
    end = data.index(b"\x00", off)
    return data[off:end].decode("ascii")

with open(wm_path, "rb") as f:
    wm_data = f.read()

_, wm_dd_off, wm_sections = parse_pe_layout(wm_data, wm_path)
exp_rva, _ = struct.unpack_from("<II", wm_data, wm_dd_off)
if exp_rva == 0:
    raise SystemExit(f"No export directory in {wm_path}")
exp_off = rva_to_off(wm_data, wm_sections, exp_rva)
num_names = struct.unpack_from("<I", wm_data, exp_off + 24)[0]
names_rva = struct.unpack_from("<I", wm_data, exp_off + 32)[0]
names_off = rva_to_off(wm_data, wm_sections, names_rva)
wm_exports = set()
for i in range(num_names):
    nrva = struct.unpack_from("<I", wm_data, names_off + i * 4)[0]
    wm_exports.add(read_cstr(wm_data, rva_to_off(wm_data, wm_sections, nrva)))

with open(dll_path, "rb") as f:
    dll_data = f.read()

if b"Wine builtin DLL" in dll_data:
    sys.stderr.write(f"FAIL: {dll_path} contains 'Wine builtin DLL' marker\n")
    sys.exit(1)

is_pe64, dll_dd_off, dll_sections = parse_pe_layout(dll_data, dll_path)
imp_rva, _ = struct.unpack_from("<II", dll_data, dll_dd_off + 8)
imported_wm = set()
if imp_rva != 0:
    desc_off = rva_to_off(dll_data, dll_sections, imp_rva)
    while True:
        orig_ft, ts, fwd, name_rva, first_thunk = struct.unpack_from("<IIIII", dll_data, desc_off)
        desc_off += 20
        if orig_ft == 0 and ts == 0 and fwd == 0 and name_rva == 0 and first_thunk == 0:
            break
        if name_rva == 0:
            continue
        mod_name = read_cstr(dll_data, rva_to_off(dll_data, dll_sections, name_rva))
        if mod_name.lower() != "winemetal.dll":
            continue
        thunk_rva = orig_ft if orig_ft != 0 else first_thunk
        thunk_off = rva_to_off(dll_data, dll_sections, thunk_rva)
        entry_fmt = "<Q" if is_pe64 else "<I"
        entry_size = 8 if is_pe64 else 4
        ord_mask = (1 << 63) if is_pe64 else (1 << 31)
        val_mask = ord_mask - 1
        while True:
            entry = struct.unpack_from(entry_fmt, dll_data, thunk_off)[0]
            thunk_off += entry_size
            if entry == 0:
                break
            if entry & ord_mask:
                sys.stderr.write(f"FAIL: {dll_path} imports winemetal.dll by ordinal (0x{entry:x})\n")
                sys.exit(1)
            hn_off = rva_to_off(dll_data, dll_sections, entry & val_mask)
            sym_name = read_cstr(dll_data, hn_off + 2)
            imported_wm.add(sym_name)

missing = sorted(imported_wm - wm_exports)
if missing:
    sys.stderr.write(
        f"FAIL: {dll_path} imports {len(missing)} symbol(s) missing from {wm_path}: "
        + ", ".join(missing)
        + "\n"
    )
    sys.exit(1)

print(f"Verified {dll_path}: {len(imported_wm)} winemetal.dll imports OK, native PE confirmed")
PY
}

write_cross_file() {
    local target_arch=$1
    local cross_path=$2
    local prefix cpu_family cpu
    if [[ "$target_arch" == "x86_64" ]]; then
        prefix="x86_64-w64-mingw32"
        cpu_family="x86_64"
        cpu="x86_64"
    else
        prefix="i686-w64-mingw32"
        cpu_family="x86"
        cpu="i686"
    fi

    local c_bin cpp_bin ar_bin strip_bin windres_bin
    c_bin=$(command -v "${prefix}-gcc")
    cpp_bin=$(command -v "${prefix}-g++")
    ar_bin=$(command -v "${prefix}-ar")
    strip_bin=$(command -v "${prefix}-strip")
    windres_bin=$(command -v "${prefix}-windres")

    cat > "$cross_path" <<EOF
[binaries]
c = '$c_bin'
cpp = '$cpp_bin'
ar = '$ar_bin'
strip = '$strip_bin'
windres = '$windres_bin'

[properties]
needs_exe_wrapper = true

[host_machine]
system = 'windows'
cpu_family = '$cpu_family'
cpu = '$cpu'
endian = 'little'
EOF
}

for target_arch in "${archs[@]}"; do
    if [[ "$target_arch" == "x86_64" ]]; then
        out_subdir="x64"
        cross_file="$work/cross-x86_64.txt"
        wm_dll="$winemetal_x64"
    else
        out_subdir="x32"
        cross_file="$work/cross-i386.txt"
        wm_dll="$winemetal_x32"
    fi

    write_cross_file "$target_arch" "$cross_file"

    builddir="$work/build-$out_subdir"
    echo "Building DXMT ($target_arch -> $out_subdir) with $cross_file"
    "$MESON_BIN" setup \
        --cross-file "$cross_file" \
        -Dwine_builtin_dll=false \
        "$builddir" \
        "$work/dxmt" \
        --buildtype release
    "$MESON_BIN" compile -C "$builddir"

    mkdir -p "$out/$out_subdir"
    for dll_name in dxgi.dll d3d11.dll d3d10core.dll; do
        built_dll=$(find_built_dll "$builddir" "$dll_name")
        cp "$built_dll" "$out/$out_subdir/$dll_name"
        verify_output_dll "$out/$out_subdir/$dll_name" "$wm_dll"
    done
done

python3 - "$out" "$pin" "$metallib_mode" "$patch_sha256" "${archs[@]}" <<'PY'
import hashlib
import json
import os
import sys

out_dir = sys.argv[1]
pin = sys.argv[2]
metallib_mode = sys.argv[3]
patch_sha256 = sys.argv[4]
archs = sys.argv[5:]

arch_to_subdir = {"x86_64": "x64", "i386": "x32"}
dll_names = ("dxgi.dll", "d3d11.dll", "d3d10core.dll")

dlls_info = {}
for arch in archs:
    subdir = arch_to_subdir[arch]
    arch_entries = {}
    for dll_name in dll_names:
        dll_path = os.path.join(out_dir, subdir, dll_name)
        with open(dll_path, "rb") as f:
            raw = f.read()
        arch_entries[dll_name] = {
            "sha256": hashlib.sha256(raw).hexdigest(),
            "size_bytes": len(raw),
        }
    dlls_info[subdir] = arch_entries

info = {
    "pin": pin,
    "archs": archs,
    "metallib_mode": metallib_mode,
    "patch_sha256": patch_sha256,
    "dlls": dlls_info,
}

info_path = os.path.join(out_dir, "build_info.json")
with open(info_path, "w", encoding="utf-8") as f:
    json.dump(info, f, indent=2)
    f.write("\n")
PY

printf 'DXMT_OUT=%s\n' "$out"
printf 'BUILD_INFO=%s\n' "$out/build_info.json"
