#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Non-destructive macOS CrossOver 26+ bottle helper for HedgehogWSI.
# Supports three DirectX/Vulkan backends (--backend moltenvk|dxvk|dxmt-async)
# with a full reversible key-and-file manifest in
# <bottle>/drive_c/hedgehogwsi/manifest.env. Never modifies CrossOver.app.

set -euo pipefail

ACTION=""
BACKEND="moltenvk"
BOTTLE_ARG=""
DYLIB_PATH=""
DXVK_DIR=""
DXMT_DIR=""
GAME_DIR=""
CROSSOVER_APP="/Applications/CrossOver.app"
DECOUPLED_VAL="1"
DX9_MODE="0"
DXMT_ARCH="x64"
FORCE="0"
LAST_USER_REG_BAK=""

MANAGED_KEYS=(
    "CX_GRAPHICS_BACKEND"
    "CX_LIBVULKAN"
    "MVK_CONFIG_DECOUPLED_PRESENTATION"
    "DXMT_ASYNC_PRESENT"
    "WINE_D3D_CONFIG"
    "WINEDLLOVERRIDES"
)

MANAGED_REG_KEYS=(
    "d3d11"
    "d3d10core"
    "dxgi"
    "winemetal"
    "d3d9"
)

usage() {
    cat <<'EOF'
Usage:
  apply_crossover.sh --apply  --bottle <name|dir> [--backend moltenvk] --dylib <path> [--dx9] [--crossover-app <path>] [--decoupled 0|1] [--force]
  apply_crossover.sh --apply  --bottle <name|dir> --backend dxvk --dylib <path> --dxvk-dir <dir> --game-dir <dir> [--crossover-app <path>] [--decoupled 0|1] [--force]
  apply_crossover.sh --apply  --bottle <name|dir> --backend dxmt-async --dxmt-dir <dir> [--arch x64|x32] --game-dir <dir> [--crossover-app <path>] [--decoupled 0|1] [--force]
  apply_crossover.sh --revert --bottle <name|dir> [--crossover-app <path>] [--force]
  apply_crossover.sh --status --bottle <name|dir> [--dylib <path>] [--crossover-app <path>]

Options:
  --apply                      Verify prerequisites, install bottle/game files, and update cxbottle.conf / user.reg
  --revert                     Restore cxbottle.conf and user.reg overrides from manifest and delete HedgehogWSI-installed files
  --status                     Inspect bottle, active backend, env vars, user.reg overrides, manifest, and CrossOver support (read-only)
  --backend <mode>             Backend: moltenvk (default), dxvk, or dxmt-async
  --bottle <name|dir>          CrossOver bottle name or direct path to bottle directory
  --dylib <path>               Path to HedgehogWSI libMoltenVK.dylib (x86_64 slice required; moltenvk/dxvk)
  --dxvk-dir <dir>             Directory containing native PE DXVK DLLs (d3d11.dll, d3d10core.dll, optional d3d9.dll)
  --dxmt-dir <dir>             Directory containing native PE DXMT DLLs (dxgi.dll, d3d11.dll, d3d10core.dll; no winemetal.dll),
                               or root out/dxmt-build directory containing x64/ and/or x32/ subdirs
  --arch x64|x32               Architecture subdirectory to select inside --dxmt-dir when given a root build dir (default: x64)
  --dx9                        With --backend moltenvk: set WINE_D3D_CONFIG=renderer=vulkan and user.reg d3d9=builtin for DX9/9Ex
  --game-dir <dir>             Target application directory for native PE DLLs (dxvk/dxmt-async)
  --crossover-app <path>       Path to CrossOver.app (default: /Applications/CrossOver.app; read-only)
  --decoupled 0|1              Value for MVK_CONFIG_DECOUPLED_PRESENTATION or DXMT_ASYNC_PRESENT (default: 1)
  --async-present 0|1          Alias for --decoupled
  --force                      Allow overwriting untracked/modified DLLs on --apply or deleting modified files on --revert
  -h, --help                   Show this help message

Notes:
  DLL overrides are persisted in <bottle>/user.reg ([Software\\Wine\\DllOverrides])
  rather than cxbottle.conf WINEDLLOVERRIDES, because CrossOver 26.3's bin/wine
  launcher explicitly clears WINEDLLOVERRIDES from the environment unless --dll
  is passed. All modified cxbottle.conf keys and user.reg entries are recorded in
  <bottle>/drive_c/hedgehogwsi/manifest.env and restored on --revert.
EOF
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

warn() {
    printf 'WARNING: %s\n' "$*" >&2
}

set_action() {
    if [[ -n "$ACTION" ]]; then
        die "Specify only one of --apply, --revert, or --status."
    fi
    ACTION="$1"
}

redirect_runner() {
    die "This helper only supports CrossOver bottles. For NotProton runners use tools/notproton/install_notproton.sh (see tools/notproton/README.md)."
}

parse_args() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --apply)
                set_action "apply"
                shift
                ;;
            --revert)
                set_action "revert"
                shift
                ;;
            --status)
                set_action "status"
                shift
                ;;
            --backend)
                [[ $# -ge 2 ]] || die "Missing value for --backend"
                BACKEND="$2"
                shift 2
                ;;
            --runner|--runner=*) redirect_runner ;;
            --bottle)
                [[ $# -ge 2 ]] || die "Missing value for --bottle"
                BOTTLE_ARG="$2"
                if [[ "/$BOTTLE_ARG/" == */notproton/runners/* ||
                      ( -d "$BOTTLE_ARG/lib/wine" && ! -f "$BOTTLE_ARG/cxbottle.conf" ) ]]; then
                    redirect_runner
                fi
                shift 2
                ;;
            --dylib)
                [[ $# -ge 2 ]] || die "Missing value for --dylib"
                DYLIB_PATH="$2"
                shift 2
                ;;
            --dxvk-dir)
                [[ $# -ge 2 ]] || die "Missing value for --dxvk-dir"
                DXVK_DIR="$2"
                shift 2
                ;;
            --dxmt-dir)
                [[ $# -ge 2 ]] || die "Missing value for --dxmt-dir"
                DXMT_DIR="$2"
                shift 2
                ;;
            --game-dir)
                [[ $# -ge 2 ]] || die "Missing value for --game-dir"
                GAME_DIR="$2"
                shift 2
                ;;
            --crossover-app)
                [[ $# -ge 2 ]] || die "Missing value for --crossover-app"
                CROSSOVER_APP="$2"
                shift 2
                ;;
            --decoupled|--async-present)
                [[ $# -ge 2 ]] || die "Missing value for $1"
                DECOUPLED_VAL="$2"
                shift 2
                ;;
            --dx9)
                DX9_MODE="1"
                shift
                ;;
            --arch)
                [[ $# -ge 2 ]] || die "Missing value for --arch"
                DXMT_ARCH="$2"
                shift 2
                ;;
            --force)
                FORCE="1"
                shift
                ;;
            -h|--help)
                usage
                exit 0
                ;;
            *)
                die "Unknown argument: $1"
                ;;
        esac
    done

    [[ -n "$ACTION" ]] || { usage >&2; die "One of --apply, --revert, or --status is required."; }
    [[ -n "$BOTTLE_ARG" ]] || die "--bottle <name|dir> is required."
    if [[ "$DECOUPLED_VAL" != "0" && "$DECOUPLED_VAL" != "1" ]]; then
        die "--decoupled must be 0 or 1."
    fi
    if [[ "$DXMT_ARCH" != "x64" && "$DXMT_ARCH" != "x32" ]]; then
        die "--arch must be x64 or x32."
    fi

    case "$BACKEND" in
        moltenvk|dxvk|dxmt-async) ;;
        *) die "Invalid --backend '$BACKEND'. Expected moltenvk, dxvk, or dxmt-async." ;;
    esac

    if [[ "$ACTION" == "apply" ]]; then
        if [[ "$DX9_MODE" == "1" && "$BACKEND" != "moltenvk" ]]; then
            die "--dx9 is only supported with --backend moltenvk."
        fi
        case "$BACKEND" in
            moltenvk)
                [[ -n "$DYLIB_PATH" ]] || die "--dylib <path> is required for --apply --backend moltenvk."
                ;;
            dxvk)
                [[ -n "$DYLIB_PATH" ]] || die "--dylib <path> is required for --apply --backend dxvk."
                [[ -n "$DXVK_DIR" ]] || die "--dxvk-dir <dir> is required for --apply --backend dxvk."
                [[ -n "$GAME_DIR" ]] || die "--game-dir <dir> is required for --apply --backend dxvk."
                ;;
            dxmt-async)
                [[ -n "$DXMT_DIR" ]] || die "--dxmt-dir <dir> is required for --apply --backend dxmt-async."
                [[ -n "$GAME_DIR" ]] || die "--game-dir <dir> is required for --apply --backend dxmt-async."
                ;;
        esac
    fi
}

resolve_dir() {
    local label="$1"
    local path="$2"
    [[ -d "$path" ]] || die "$label directory not found: $path"
    (cd "$path" && pwd)
}

resolve_dxmt_dir() {
    local base_dir="$1"
    local arch="$2"
    local abs_dir
    abs_dir="$(resolve_dir "--dxmt-dir" "$base_dir")"
    if [[ -f "$abs_dir/dxgi.dll" || -f "$abs_dir/d3d11.dll" || -f "$abs_dir/d3d10core.dll" ]]; then
        printf '%s\n' "$abs_dir"
        return 0
    fi
    if [[ -d "$abs_dir/$arch" ]]; then
        (cd "$abs_dir/$arch" && pwd)
        return 0
    fi
    if [[ -d "$abs_dir/x64" || -d "$abs_dir/x32" ]]; then
        die "Requested --arch $arch directory not found inside --dxmt-dir: $abs_dir/$arch"
    fi
    printf '%s\n' "$abs_dir"
}

resolve_bottle_dir() {
    local arg="$1"
    if [[ -d "$arg" && -f "$arg/cxbottle.conf" ]]; then
        (cd "$arg" && pwd)
        return 0
    fi
    local base="${CX_BOTTLE_PATH:-$HOME/Library/Application Support/CrossOver/Bottles}"
    local candidate="$base/$arg"
    if [[ -d "$candidate" && -f "$candidate/cxbottle.conf" ]]; then
        (cd "$candidate" && pwd)
        return 0
    fi
    die "Bottle not found or missing cxbottle.conf: $arg (checked $candidate)"
}

file_sha256() {
    local path="$1"
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$path" | awk '{print $1}'
    elif command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$path" | awk '{print $1}'
    else
        die "Neither shasum nor sha256sum is available to compute SHA-256."
    fi
}

find_win32u_so() {
    local app="$1"
    local shared="$app/Contents/SharedSupport/CrossOver"
    local candidates=(
        "$shared/lib/wine/x86_64-unix/win32u.so"
        "$shared/lib64/wine/x86_64-unix/win32u.so"
        "$shared/lib/wine/win32u.so"
    )
    local c
    for c in "${candidates[@]}"; do
        if [[ -f "$c" ]]; then
            printf '%s\n' "$c"
            return 0
        fi
    done
    if [[ -d "$shared" ]]; then
        find "$shared" -name 'win32u.so' -type f 2>/dev/null | head -n 1
        return 0
    fi
    return 1
}

find_crossover_dxmt_winemetal() {
    local app="$1"
    local shared="$app/Contents/SharedSupport/CrossOver"
    local candidates=(
        "$shared/lib/dxmt/x86_64-windows/winemetal.dll"
        "$shared/lib64/dxmt/x86_64-windows/winemetal.dll"
        "$shared/lib/dxmt/winemetal.dll"
        "$shared/lib64/dxmt/winemetal.dll"
    )
    local c
    for c in "${candidates[@]}"; do
        if [[ -f "$c" ]]; then
            printf '%s\n' "$c"
            return 0
        fi
    done
    if [[ -d "$shared/lib/dxmt" ]]; then
        find "$shared/lib/dxmt" -name 'winemetal.dll' -type f 2>/dev/null | head -n 1
        return 0
    fi
    if [[ -d "$shared/lib64/dxmt" ]]; then
        find "$shared/lib64/dxmt" -name 'winemetal.dll' -type f 2>/dev/null | head -n 1
        return 0
    fi
    return 1
}

check_win32u_cx_libvulkan() {
    local win32u="$1"
    if [[ -z "$win32u" || ! -f "$win32u" ]]; then
        return 1
    fi
    if LC_ALL=C grep -aFq "CX_LIBVULKAN" "$win32u" 2>/dev/null; then
        return 0
    fi
    if command -v strings >/dev/null 2>&1; then
        if strings "$win32u" 2>/dev/null | grep -Fq "CX_LIBVULKAN"; then
            return 0
        fi
    fi
    return 1
}

dylib_archs() {
    local path="$1"
    if command -v lipo >/dev/null 2>&1; then
        lipo -archs "$path" 2>/dev/null || true
        return 0
    fi
    if command -v file >/dev/null 2>&1; then
        file -b "$path" 2>/dev/null || true
        return 0
    fi
    printf 'unknown\n'
}

verify_dylib_x86_64() {
    local path="$1"
    [[ -f "$path" ]] || die "Dylib not found: $path"
    local archs
    archs="$(dylib_archs "$path")"
    if [[ "$archs" != *x86_64* ]]; then
        die "Dylib does not contain an x86_64 slice ($path; detected: ${archs:-none}). CrossOver runs x86_64 Wine under Rosetta 2 and requires an x86_64 or universal libMoltenVK.dylib."
    fi
    printf '%s\n' "$archs"
}

verify_native_pe_dll() {
    local dll_path="$1"
    [[ -f "$dll_path" ]] || die "Required native PE DLL not found: $dll_path"
    if LC_ALL=C grep -aFq "Wine builtin DLL" "$dll_path" 2>/dev/null; then
        die "Refusing to install Wine builtin DLL ($dll_path contains 'Wine builtin DLL' marker). Provide a native Windows PE DLL instead."
    fi
}

verify_no_winemetal_in_dir() {
    local dir="$1"
    local found
    found="$(find "$dir" -maxdepth 1 -iname 'winemetal.dll' -type f 2>/dev/null | head -n 1 || true)"
    if [[ -n "$found" ]]; then
        die "Refusing to proceed: found $found in --dxmt-dir. CrossOver's builtin winemetal.dll + winemetal.so pair must be preserved; remove winemetal.dll from --dxmt-dir."
    fi
}

read_env_var_from_conf() {
    local conf="$1"
    local key="$2"
    awk -v k="$key" '
        {
            clean = $0
            sub(/\r$/, "", clean)
        }
        clean ~ /^[[:space:]]*\[[^]]+\][[:space:]]*$/ {
            in_env = (clean ~ /^[[:space:]]*\[EnvironmentVariables\][[:space:]]*$/)
            next
        }
        in_env {
            if (clean ~ "^[[:space:]]*\"?" k "\"?[[:space:]]*=") {
                val = clean
                sub(/^[[:space:]]*[^=]+=[[:space:]]*/, "", val)
                print val
                found = 1
                exit
            }
        }
        END {
            if (!found) print "<unset>"
        }
    ' "$conf"
}

rewrite_cxbottle_conf() {
    local conf="$1"
    local val_backend="$2"
    local val_libvulkan="$3"
    local val_mvk="$4"
    local val_dxmt="$5"
    local val_wine_d3d="$6"
    local val_overrides="$7"
    local tmp="${conf}.hedgehogwsi.tmp"

    HWSI_SET_CX_GRAPHICS_BACKEND="$val_backend" \
    HWSI_SET_CX_LIBVULKAN="$val_libvulkan" \
    HWSI_SET_MVK_CONFIG_DECOUPLED_PRESENTATION="$val_mvk" \
    HWSI_SET_DXMT_ASYNC_PRESENT="$val_dxmt" \
    HWSI_SET_WINE_D3D_CONFIG="$val_wine_d3d" \
    HWSI_SET_WINEDLLOVERRIDES="$val_overrides" \
    awk '
        function write_managed_keys(    i, k, v) {
            for (i = 1; i <= nkeys; i++) {
                k = keys[i]
                v = ENVIRON["HWSI_SET_" k]
                if (v != "" && v != "<unset>") {
                    print "\"" k "\" = " v
                }
            }
        }
        function has_any_managed_key(    i, k, v) {
            for (i = 1; i <= nkeys; i++) {
                k = keys[i]
                v = ENVIRON["HWSI_SET_" k]
                if (v != "" && v != "<unset>") {
                    return 1
                }
            }
            return 0
        }
        BEGIN {
            in_env = 0
            seen_env = 0
            wrote_entries = 0
            keys[1] = "CX_GRAPHICS_BACKEND"
            keys[2] = "CX_LIBVULKAN"
            keys[3] = "MVK_CONFIG_DECOUPLED_PRESENTATION"
            keys[4] = "DXMT_ASYNC_PRESENT"
            keys[5] = "WINE_D3D_CONFIG"
            keys[6] = "WINEDLLOVERRIDES"
            nkeys = 6
        }
        {
            clean = $0
            sub(/\r$/, "", clean)
        }
        clean ~ /^[[:space:]]*\[[^]]+\][[:space:]]*$/ {
            if (clean ~ /^[[:space:]]*\[EnvironmentVariables\][[:space:]]*$/) {
                in_env = 1
                seen_env = 1
                print $0
                if (!wrote_entries) {
                    write_managed_keys()
                    wrote_entries = 1
                }
                next
            }
            in_env = 0
            print $0
            next
        }
        in_env && clean ~ /^[[:space:]]*"?(CX_GRAPHICS_BACKEND|CX_LIBVULKAN|MVK_CONFIG_DECOUPLED_PRESENTATION|DXMT_ASYNC_PRESENT|WINE_D3D_CONFIG|WINEDLLOVERRIDES)"?[[:space:]]*=/ {
            next
        }
        {
            print $0
        }
        END {
            if (!seen_env && has_any_managed_key()) {
                print ""
                print "[EnvironmentVariables]"
                write_managed_keys()
            }
        }
    ' "$conf" > "$tmp"

    mv -f "$tmp" "$conf"
}

backup_cxbottle_conf() {
    local conf="$1"
    local orig="${conf}.hedgehogwsi.orig"
    local ts
    ts="$(date -u +%Y%m%dT%H%M%SZ)"
    local bak="${conf}.hedgehogwsi.bak.${ts}"

    if [[ ! -f "$orig" ]]; then
        cp -p "$conf" "$orig"
    fi
    cp -p "$conf" "$bak"
    printf '%s\n' "$bak"
}

require_python3() {
    command -v python3 >/dev/null 2>&1 || die "python3 is required to read/update user.reg."
}

backup_user_reg() {
    local reg_file="$1"
    if [[ ! -f "$reg_file" ]]; then
        return 0
    fi
    local orig="${reg_file}.hedgehogwsi.orig"
    local ts
    ts="$(date -u +%Y%m%dT%H%M%SZ)"
    local bak="${reg_file}.hedgehogwsi.bak.${ts}"

    if [[ ! -f "$orig" ]]; then
        cp -p "$reg_file" "$orig"
    fi
    cp -p "$reg_file" "$bak"
    printf '%s\n' "$bak"
}

read_reg_override() {
    local reg_file="$1"
    local key="$2"
    if [[ ! -f "$reg_file" ]]; then
        printf '__UNSET__\n'
        return 0
    fi
    require_python3
    python3 - "$reg_file" "$key" <<'PYEOF'
import re
import sys

reg_path, target_key = sys.argv[1], sys.argv[2].lower()
sec_hdr = re.compile(r'^[ \t]*\[([^\]]+)\](?:[ \t]+\d+)?[ \t]*$')
target_sec = re.compile(r'^Software\\\\Wine\\\\DllOverrides$', re.IGNORECASE)
kv_re = re.compile(r'^[ \t]*"([^"]+)"[ \t]*=[ \t]*"([^"]*)"[ \t]*$')

in_section = False
found = None
with open(reg_path, "r", encoding="utf-8", errors="surrogateescape") as f:
    for raw_line in f:
        line = raw_line.rstrip("\r\n")
        m_sec = sec_hdr.match(line)
        if m_sec:
            in_section = bool(target_sec.match(m_sec.group(1)))
            continue
        if in_section:
            m_kv = kv_re.match(line)
            if m_kv and m_kv.group(1).lower() == target_key:
                found = m_kv.group(2)
                break

print("__UNSET__" if found is None else found)
PYEOF
}

apply_user_reg_overrides() {
    local reg_file="$1"
    local val_d3d11="$2"
    local val_d3d10core="$3"
    local val_dxgi="$4"
    local val_winemetal="$5"
    local val_d3d9="$6"
    local tmp="${reg_file}.hedgehogwsi.tmp"
    local status

    LAST_USER_REG_BAK=""
    require_python3

    status="$(python3 - "$reg_file" "$tmp" \
        "$val_d3d11" "$val_d3d10core" "$val_dxgi" "$val_winemetal" "$val_d3d9" <<'PYEOF'
import os
import re
import sys

reg_path = sys.argv[1]
tmp_path = sys.argv[2]
desired_pairs = [
    ("d3d11", sys.argv[3]),
    ("d3d10core", sys.argv[4]),
    ("dxgi", sys.argv[5]),
    ("winemetal", sys.argv[6]),
    ("d3d9", sys.argv[7]),
]
desired = {k.lower(): (k, v) for k, v in desired_pairs}

sec_hdr = re.compile(r'^[ \t]*\[([^\]]+)\](?:[ \t]+\d+)?[ \t]*$')
target_sec = re.compile(r'^Software\\\\Wine\\\\DllOverrides$', re.IGNORECASE)
kv_re = re.compile(r'^[ \t]*"([^"]+)"[ \t]*=[ \t]*"([^"]*)"[ \t]*$')

exists = os.path.exists(reg_path)
if exists:
    with open(reg_path, "r", encoding="utf-8", errors="surrogateescape") as f:
        old_content = f.read()
else:
    old_content = ""

eol = "\r\n" if "\r\n" in old_content else "\n"
lines = old_content.splitlines(keepends=True)

sec_start = None
sec_end = len(lines)
for idx, raw_line in enumerate(lines):
    m_sec = sec_hdr.match(raw_line.rstrip("\r\n"))
    if m_sec:
        if sec_start is None:
            if target_sec.match(m_sec.group(1)):
                sec_start = idx
        else:
            sec_end = idx
            break

if sec_start is not None:
    before = lines[:sec_start + 1]
    body = lines[sec_start + 1:sec_end]
    after = lines[sec_end:]

    new_body = []
    handled = set()
    for raw_line in body:
        stripped = raw_line.rstrip("\r\n")
        m_kv = kv_re.match(stripped)
        if m_kv and m_kv.group(1).lower() in desired:
            lk = m_kv.group(1).lower()
            canon_k, val = desired[lk]
            if val == "__KEEP__":
                new_body.append(raw_line)
                handled.add(lk)
            elif val == "__UNSET__":
                handled.add(lk)
                continue
            else:
                if lk in handled:
                    continue
                handled.add(lk)
                new_body.append(f'"{canon_k}"="{val}"{eol}')
        else:
            new_body.append(raw_line)

    to_insert = []
    for canon_k, val in desired_pairs:
        lk = canon_k.lower()
        if lk not in handled and val not in ("__KEEP__", "__UNSET__"):
            to_insert.append(f'"{canon_k}"="{val}"{eol}')

    if to_insert:
        insert_at = 0
        for i in range(len(new_body) - 1, -1, -1):
            if new_body[i].strip() != "":
                insert_at = i + 1
                break
        if insert_at > 0 and not new_body[insert_at - 1].endswith(("\n", "\r")):
            new_body[insert_at - 1] += eol
        elif insert_at == 0 and not before[-1].endswith(("\n", "\r")):
            before[-1] += eol
        new_body = new_body[:insert_at] + to_insert + new_body[insert_at:]

    new_content = "".join(before + new_body + after)
else:
    to_add = [
        f'"{canon_k}"="{val}"{eol}'
        for canon_k, val in desired_pairs
        if val not in ("__KEEP__", "__UNSET__")
    ]
    if not to_add:
        new_content = old_content
    elif not exists or old_content == "":
        new_content = (
            f"WINE REGISTRY Version 2{eol}"
            f"{eol}"
            f"[Software\\\\Wine\\\\DllOverrides]{eol}"
            + "".join(to_add)
        )
    else:
        prefix = old_content
        if not prefix.endswith(("\n", "\r")):
            prefix += eol
        if not prefix.endswith((eol + eol, "\n\n")):
            prefix += eol
        new_content = (
            prefix
            + f"[Software\\\\Wine\\\\DllOverrides]{eol}"
            + "".join(to_add)
        )

if new_content == old_content:
    print("UNCHANGED")
else:
    with open(tmp_path, "w", encoding="utf-8", errors="surrogateescape") as f:
        f.write(new_content)
    print("CHANGED")
PYEOF
    )"

    if [[ "$status" == "CHANGED" ]]; then
        if [[ -f "$reg_file" ]]; then
            LAST_USER_REG_BAK="$(backup_user_reg "$reg_file")"
        fi
        mv -f "$tmp" "$reg_file"
    else
        rm -f "$tmp"
    fi
}

manifest_get_field() {
    local manifest="$1"
    local key="$2"
    if [[ ! -f "$manifest" ]]; then
        printf '<unset>\n'
        return 0
    fi
    HWSI_FIELD_PREFIX="${key}=" awk '
        BEGIN { prefix = ENVIRON["HWSI_FIELD_PREFIX"] }
        index($0, prefix) == 1 {
            print substr($0, length(prefix) + 1)
            found = 1
            exit
        }
        END {
            if (!found) print "<unset>"
        }
    ' "$manifest"
}

manifest_get_file_sha() {
    local manifest="$1"
    local target_path="$2"
    if [[ ! -f "$manifest" ]]; then
        return 0
    fi
    HWSI_TARGET_PATH="$target_path" awk '
        BEGIN { target = ENVIRON["HWSI_TARGET_PATH"] }
        index($0, "FILE=") == 1 {
            rest = substr($0, 6)
            sp = index(rest, " ")
            if (sp > 1) {
                sha = substr(rest, 1, sp - 1)
                fpath = substr(rest, sp + 1)
                if (fpath == target) {
                    print sha
                    exit
                }
            }
        }
    ' "$manifest"
}

manifest_ensure_prev_fields() {
    local conf="$1"
    local user_reg="$2"
    local manifest="$3"
    local k val rk rval
    for k in "${MANAGED_KEYS[@]}"; do
        if ! grep -q "^PREV_${k}=" "$manifest" 2>/dev/null; then
            val="$(read_env_var_from_conf "$conf" "$k")"
            printf 'PREV_%s=%s\n' "$k" "$val" >> "$manifest"
        fi
    done
    for rk in "${MANAGED_REG_KEYS[@]}"; do
        if ! grep -q "^PREV_REG_${rk}=" "$manifest" 2>/dev/null; then
            rval="$(read_reg_override "$user_reg" "$rk")"
            printf 'PREV_REG_%s=%s\n' "$rk" "$rval" >> "$manifest"
        fi
    done
}

manifest_init_if_missing() {
    local conf="$1"
    local user_reg="$2"
    local manifest="$3"
    local backend="$4"

    if [[ -f "$manifest" ]]; then
        manifest_ensure_prev_fields "$conf" "$user_reg" "$manifest"
        return 0
    fi

    local tmp="${manifest}.tmp"
    {
        printf '# HedgehogWSI CrossOver state manifest v1\n'
        printf 'BACKEND=%s\n' "$backend"
        local k val
        for k in "${MANAGED_KEYS[@]}"; do
            val="$(read_env_var_from_conf "$conf" "$k")"
            printf 'PREV_%s=%s\n' "$k" "$val"
        done
        local rk rval
        for rk in "${MANAGED_REG_KEYS[@]}"; do
            rval="$(read_reg_override "$user_reg" "$rk")"
            printf 'PREV_REG_%s=%s\n' "$rk" "$rval"
        done
    } > "$tmp"
    mv -f "$tmp" "$manifest"
}

manifest_get_reg_prev() {
    local manifest="$1"
    local key="$2"
    local val
    val="$(manifest_get_field "$manifest" "PREV_REG_${key}")"
    if [[ "$val" == "<unset>" ]]; then
        printf '__KEEP__\n'
    else
        printf '%s\n' "$val"
    fi
}

manifest_set_backend() {
    local manifest="$1"
    local backend="$2"
    local tmp="${manifest}.tmp"

    HWSI_NEW_BACKEND="$backend" awk '
        BEGIN { updated = 0; backend = ENVIRON["HWSI_NEW_BACKEND"] }
        index($0, "BACKEND=") == 1 {
            print "BACKEND=" backend
            updated = 1
            next
        }
        { print }
        END {
            if (!updated) print "BACKEND=" backend
        }
    ' "$manifest" > "$tmp"
    mv -f "$tmp" "$manifest"
}

manifest_record_file() {
    local manifest="$1"
    local file_path="$2"
    local file_sha="$3"
    local tmp="${manifest}.tmp"

    HWSI_REC_PATH="$file_path" HWSI_REC_SHA="$file_sha" awk '
        BEGIN {
            target = ENVIRON["HWSI_REC_PATH"]
            new_sha = ENVIRON["HWSI_REC_SHA"]
            updated = 0
        }
        index($0, "FILE=") == 1 {
            rest = substr($0, 6)
            sp = index(rest, " ")
            if (sp > 1) {
                fpath = substr(rest, sp + 1)
                if (fpath == target) {
                    print "FILE=" new_sha " " target
                    updated = 1
                    next
                }
            }
        }
        { print }
        END {
            if (!updated) {
                print "FILE=" new_sha " " target
            }
        }
    ' "$manifest" > "$tmp"
    mv -f "$tmp" "$manifest"
}

check_target_dll_safe() {
    local manifest="$1"
    local dst="$2"
    if [[ ! -e "$dst" ]]; then
        return 0
    fi
    if [[ "$FORCE" == "1" ]]; then
        return 0
    fi
    local tracked_sha
    tracked_sha="$(manifest_get_file_sha "$manifest" "$dst")"
    if [[ -z "$tracked_sha" ]]; then
        die "Refusing to overwrite pre-existing untracked DLL: $dst (re-run with --force to override)."
    fi
    local current_sha
    current_sha="$(file_sha256 "$dst")"
    if [[ "$current_sha" != "$tracked_sha" ]]; then
        die "Refusing to overwrite user-modified DLL: $dst (SHA-256 differs from manifest; re-run with --force to override)."
    fi
}

install_tracked_file() {
    local src="$1"
    local dst="$2"
    local manifest="$3"

    # Unlink before copy so macOS/Rosetta allocates a fresh vnode and does not
    # trip over stale AOT code-signature cache entries on overwritten Mach-Os.
    rm -f "$dst"
    cp "$src" "$dst"
    local sha
    sha="$(file_sha256 "$dst")"
    manifest_record_file "$manifest" "$dst" "$sha"
}

do_apply_moltenvk() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local user_reg="$bottle_dir/user.reg"
    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local target_dylib="$target_dir/libMoltenVK.dylib"
    local manifest="$target_dir/manifest.env"

    local win32u
    win32u="$(find_win32u_so "$CROSSOVER_APP" || true)"
    [[ -n "$win32u" ]] || die "Could not locate win32u.so inside $CROSSOVER_APP"
    check_win32u_cx_libvulkan "$win32u" || \
        die "CrossOver win32u.so ($win32u) does not advertise CX_LIBVULKAN support. Upgrade to CrossOver 26+ before applying."

    local archs
    archs="$(verify_dylib_x86_64 "$DYLIB_PATH")"

    mkdir -p "$target_dir"
    manifest_init_if_missing "$conf" "$user_reg" "$manifest" "moltenvk"
    manifest_set_backend "$manifest" "moltenvk"
    install_tracked_file "$DYLIB_PATH" "$target_dylib" "$manifest"

    local prev_dxmt prev_wine_d3d prev_overrides
    prev_dxmt="$(manifest_get_field "$manifest" "PREV_DXMT_ASYNC_PRESENT")"
    prev_wine_d3d="$(manifest_get_field "$manifest" "PREV_WINE_D3D_CONFIG")"
    prev_overrides="$(manifest_get_field "$manifest" "PREV_WINEDLLOVERRIDES")"

    local prev_reg_d3d11 prev_reg_d3d10core prev_reg_dxgi prev_reg_winemetal prev_reg_d3d9
    prev_reg_d3d11="$(manifest_get_reg_prev "$manifest" "d3d11")"
    prev_reg_d3d10core="$(manifest_get_reg_prev "$manifest" "d3d10core")"
    prev_reg_dxgi="$(manifest_get_reg_prev "$manifest" "dxgi")"
    prev_reg_winemetal="$(manifest_get_reg_prev "$manifest" "winemetal")"
    prev_reg_d3d9="$(manifest_get_reg_prev "$manifest" "d3d9")"

    local wine_d3d_val="$prev_wine_d3d"
    local reg_d3d9_val="$prev_reg_d3d9"
    if [[ "$DX9_MODE" == "1" ]]; then
        wine_d3d_val="\"renderer=vulkan\""
        reg_d3d9_val="builtin"
    fi

    local bak
    bak="$(backup_cxbottle_conf "$conf")"
    rewrite_cxbottle_conf "$conf" \
        "\"wined3d\"" \
        "\"$target_dylib\"" \
        "\"$DECOUPLED_VAL\"" \
        "$prev_dxmt" \
        "$wine_d3d_val" \
        "$prev_overrides"

    apply_user_reg_overrides "$user_reg" \
        "$prev_reg_d3d11" \
        "$prev_reg_d3d10core" \
        "$prev_reg_dxgi" \
        "$prev_reg_winemetal" \
        "$reg_d3d9_val"

    printf 'Applied HedgehogWSI MoltenVK to CrossOver bottle (CrossOver.app untouched).\n'
    printf '  Backend:      moltenvk\n'
    printf '  Bottle:       %s\n' "$bottle_dir"
    printf '  win32u.so:    %s (CX_LIBVULKAN supported)\n' "$win32u"
    printf '  Dylib archs:  %s\n' "$archs"
    printf '  Installed:    %s\n' "$target_dylib"
    printf '  CX_BACKEND:   CX_GRAPHICS_BACKEND=wined3d\n'
    printf '  Decoupled:    MVK_CONFIG_DECOUPLED_PRESENTATION=%s\n' "$DECOUPLED_VAL"
    if [[ "$DX9_MODE" == "1" ]]; then
        printf '  DX9 mode:     WINE_D3D_CONFIG=renderer=vulkan\n'
        printf '  user.reg:     d3d9=builtin\n'
    fi
    printf '  Manifest:     %s\n' "$manifest"
    printf '  Backup saved: %s\n' "$bak"
    if [[ -n "$LAST_USER_REG_BAK" ]]; then
        printf '  user.reg bak: %s\n' "$LAST_USER_REG_BAK"
    fi
}

do_apply_dxvk() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local user_reg="$bottle_dir/user.reg"
    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local target_dylib="$target_dir/libMoltenVK.dylib"
    local manifest="$target_dir/manifest.env"

    local dxvk_abs game_abs
    dxvk_abs="$(resolve_dir "--dxvk-dir" "$DXVK_DIR")"
    game_abs="$(resolve_dir "--game-dir" "$GAME_DIR")"

    local win32u
    win32u="$(find_win32u_so "$CROSSOVER_APP" || true)"
    [[ -n "$win32u" ]] || die "Could not locate win32u.so inside $CROSSOVER_APP"
    check_win32u_cx_libvulkan "$win32u" || \
        die "CrossOver win32u.so ($win32u) does not advertise CX_LIBVULKAN support. Upgrade to CrossOver 26+ before applying."

    local archs
    archs="$(verify_dylib_x86_64 "$DYLIB_PATH")"

    local dll_names=("d3d11.dll" "d3d10core.dll")
    local has_d3d9="0"
    if [[ -f "$dxvk_abs/d3d9.dll" ]]; then
        dll_names=("d3d11.dll" "d3d10core.dll" "d3d9.dll")
        has_d3d9="1"
    fi

    local dll
    for dll in "${dll_names[@]}"; do
        verify_native_pe_dll "$dxvk_abs/$dll"
        check_target_dll_safe "$manifest" "$game_abs/$dll"
    done

    mkdir -p "$target_dir"
    manifest_init_if_missing "$conf" "$user_reg" "$manifest" "dxvk"
    manifest_set_backend "$manifest" "dxvk"
    install_tracked_file "$DYLIB_PATH" "$target_dylib" "$manifest"

    for dll in "${dll_names[@]}"; do
        install_tracked_file "$dxvk_abs/$dll" "$game_abs/$dll" "$manifest"
    done

    local prev_dxmt prev_wine_d3d prev_overrides
    prev_dxmt="$(manifest_get_field "$manifest" "PREV_DXMT_ASYNC_PRESENT")"
    prev_wine_d3d="$(manifest_get_field "$manifest" "PREV_WINE_D3D_CONFIG")"
    prev_overrides="$(manifest_get_field "$manifest" "PREV_WINEDLLOVERRIDES")"

    local prev_reg_dxgi prev_reg_winemetal prev_reg_d3d9 reg_d3d9_val
    prev_reg_dxgi="$(manifest_get_reg_prev "$manifest" "dxgi")"
    prev_reg_winemetal="$(manifest_get_reg_prev "$manifest" "winemetal")"
    prev_reg_d3d9="$(manifest_get_reg_prev "$manifest" "d3d9")"
    reg_d3d9_val="$prev_reg_d3d9"
    if [[ "$has_d3d9" == "1" ]]; then
        reg_d3d9_val="native"
    fi

    local bak
    bak="$(backup_cxbottle_conf "$conf")"
    rewrite_cxbottle_conf "$conf" \
        "\"wined3d\"" \
        "\"$target_dylib\"" \
        "\"$DECOUPLED_VAL\"" \
        "$prev_dxmt" \
        "$prev_wine_d3d" \
        "$prev_overrides"

    apply_user_reg_overrides "$user_reg" \
        "native" \
        "native" \
        "$prev_reg_dxgi" \
        "$prev_reg_winemetal" \
        "$reg_d3d9_val"

    printf 'Applied HedgehogWSI DXVK + MoltenVK to CrossOver bottle (CrossOver.app untouched).\n'
    printf '  Backend:      dxvk\n'
    printf '  Bottle:       %s\n' "$bottle_dir"
    printf '  win32u.so:    %s (CX_LIBVULKAN supported)\n' "$win32u"
    printf '  Dylib archs:  %s\n' "$archs"
    printf '  Installed:    %s\n' "$target_dylib"
    for dll in "${dll_names[@]}"; do
        printf '  Installed:    %s\n' "$game_abs/$dll"
    done
    printf '  CX_BACKEND:   CX_GRAPHICS_BACKEND=wined3d\n'
    printf '  Decoupled:    MVK_CONFIG_DECOUPLED_PRESENTATION=%s\n' "$DECOUPLED_VAL"
    if [[ "$has_d3d9" == "1" ]]; then
        printf '  user.reg:     d3d11=native, d3d10core=native, d3d9=native\n'
    else
        printf '  user.reg:     d3d11=native, d3d10core=native\n'
    fi
    printf '  Manifest:     %s\n' "$manifest"
    printf '  Backup saved: %s\n' "$bak"
    if [[ -n "$LAST_USER_REG_BAK" ]]; then
        printf '  user.reg bak: %s\n' "$LAST_USER_REG_BAK"
    fi
}

do_apply_dxmt_async() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local user_reg="$bottle_dir/user.reg"
    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local manifest="$target_dir/manifest.env"

    local dxmt_abs game_abs
    dxmt_abs="$(resolve_dxmt_dir "$DXMT_DIR" "$DXMT_ARCH")"
    game_abs="$(resolve_dir "--game-dir" "$GAME_DIR")"

    verify_no_winemetal_in_dir "$dxmt_abs"

    local dll_names=("dxgi.dll" "d3d11.dll" "d3d10core.dll")
    local dll
    for dll in "${dll_names[@]}"; do
        verify_native_pe_dll "$dxmt_abs/$dll"
        check_target_dll_safe "$manifest" "$game_abs/$dll"
    done

    local cx_winemetal
    cx_winemetal="$(find_crossover_dxmt_winemetal "$CROSSOVER_APP" || true)"
    if [[ -z "$cx_winemetal" ]]; then
        warn "Could not locate CrossOver lib/dxmt winemetal.dll inside $CROSSOVER_APP; ensure CrossOver 26+ DXMT support is installed."
    fi

    mkdir -p "$target_dir"
    manifest_init_if_missing "$conf" "$user_reg" "$manifest" "dxmt-async"
    manifest_set_backend "$manifest" "dxmt-async"

    for dll in "${dll_names[@]}"; do
        install_tracked_file "$dxmt_abs/$dll" "$game_abs/$dll" "$manifest"
    done

    local prev_libvulkan prev_mvk prev_wine_d3d prev_overrides prev_reg_d3d9
    prev_libvulkan="$(manifest_get_field "$manifest" "PREV_CX_LIBVULKAN")"
    prev_mvk="$(manifest_get_field "$manifest" "PREV_MVK_CONFIG_DECOUPLED_PRESENTATION")"
    prev_wine_d3d="$(manifest_get_field "$manifest" "PREV_WINE_D3D_CONFIG")"
    prev_overrides="$(manifest_get_field "$manifest" "PREV_WINEDLLOVERRIDES")"
    prev_reg_d3d9="$(manifest_get_reg_prev "$manifest" "d3d9")"

    local bak
    bak="$(backup_cxbottle_conf "$conf")"
    rewrite_cxbottle_conf "$conf" \
        "\"dxmt\"" \
        "$prev_libvulkan" \
        "$prev_mvk" \
        "\"$DECOUPLED_VAL\"" \
        "$prev_wine_d3d" \
        "$prev_overrides"

    apply_user_reg_overrides "$user_reg" \
        "native" \
        "native" \
        "native" \
        "builtin" \
        "$prev_reg_d3d9"

    printf 'Applied HedgehogWSI DXMT async present to CrossOver bottle (CrossOver.app untouched).\n'
    printf '  Backend:      dxmt-async\n'
    printf '  Bottle:       %s\n' "$bottle_dir"
    printf '  DXMT source:  %s\n' "$dxmt_abs"
    if [[ -n "$cx_winemetal" ]]; then
        printf '  CrossOver:    %s (preserved)\n' "$cx_winemetal"
    fi
    for dll in "${dll_names[@]}"; do
        printf '  Installed:    %s\n' "$game_abs/$dll"
    done
    printf '  CX_BACKEND:   CX_GRAPHICS_BACKEND=dxmt\n'
    printf '  Async:        DXMT_ASYNC_PRESENT=%s\n' "$DECOUPLED_VAL"
    printf '  user.reg:     d3d11=native, d3d10core=native, dxgi=native, winemetal=builtin\n'
    printf '  Manifest:     %s\n' "$manifest"
    printf '  Backup saved: %s\n' "$bak"
    if [[ -n "$LAST_USER_REG_BAK" ]]; then
        printf '  user.reg bak: %s\n' "$LAST_USER_REG_BAK"
    fi
}

do_apply() {
    local bottle_dir="$1"
    case "$BACKEND" in
        moltenvk)   do_apply_moltenvk "$bottle_dir" ;;
        dxvk)       do_apply_dxvk "$bottle_dir" ;;
        dxmt-async) do_apply_dxmt_async "$bottle_dir" ;;
    esac
}

revert_manifest_files() {
    local manifest="$1"
    local tmp="${manifest}.tmp"
    local line rest sha fpath cur_sha
    local skipped=0

    : > "$tmp"
    while IFS= read -r line || [[ -n "$line" ]]; do
        case "$line" in
            FILE=*)
                rest="${line#FILE=}"
                sha="${rest%% *}"
                fpath="${rest#* }"
                if [[ ! -e "$fpath" ]]; then
                    printf '  Already absent: %s\n' "$fpath"
                    continue
                fi
                cur_sha="$(file_sha256 "$fpath")"
                if [[ "$cur_sha" == "$sha" || "$FORCE" == "1" ]]; then
                    rm -f "$fpath"
                    printf '  Removed file: %s\n' "$fpath"
                else
                    warn "Refusing to delete user-modified file (SHA-256 mismatch): $fpath (use --force to delete)."
                    printf '%s\n' "$line" >> "$tmp"
                    skipped=$((skipped + 1))
                fi
                ;;
            *)
                printf '%s\n' "$line" >> "$tmp"
                ;;
        esac
    done < "$manifest"

    if [[ "$skipped" -gt 0 ]]; then
        mv -f "$tmp" "$manifest"
        warn "Kept $manifest with $skipped unremoved file(s); re-run --revert --force to delete them."
    else
        rm -f "$tmp" "$manifest"
    fi
}

do_revert() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local user_reg="$bottle_dir/user.reg"
    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local target_dylib="$target_dir/libMoltenVK.dylib"
    local prev_backend_file="$target_dir/prev_graphics_backend"
    local manifest="$target_dir/manifest.env"

    if [[ ! -f "$manifest" && ! -f "$prev_backend_file" && ! -f "$target_dylib" ]]; then
        printf 'No HedgehogWSI overrides or manifest found in CrossOver bottle; nothing to revert.\n'
        printf '  Bottle:       %s\n' "$bottle_dir"
        return 0
    fi

    local val_backend="<unset>"
    local val_libvulkan="<unset>"
    local val_mvk="<unset>"
    local val_dxmt="<unset>"
    local val_wine_d3d="<unset>"
    local val_overrides="<unset>"
    local val_reg_d3d11="__KEEP__"
    local val_reg_d3d10core="__KEEP__"
    local val_reg_dxgi="__KEEP__"
    local val_reg_winemetal="__KEEP__"
    local val_reg_d3d9="__KEEP__"

    if [[ -f "$manifest" ]]; then
        val_backend="$(manifest_get_field "$manifest" "PREV_CX_GRAPHICS_BACKEND")"
        val_libvulkan="$(manifest_get_field "$manifest" "PREV_CX_LIBVULKAN")"
        val_mvk="$(manifest_get_field "$manifest" "PREV_MVK_CONFIG_DECOUPLED_PRESENTATION")"
        val_dxmt="$(manifest_get_field "$manifest" "PREV_DXMT_ASYNC_PRESENT")"
        if grep -q '^PREV_WINE_D3D_CONFIG=' "$manifest" 2>/dev/null; then
            val_wine_d3d="$(manifest_get_field "$manifest" "PREV_WINE_D3D_CONFIG")"
        else
            val_wine_d3d="$(read_env_var_from_conf "$conf" "WINE_D3D_CONFIG")"
        fi
        val_overrides="$(manifest_get_field "$manifest" "PREV_WINEDLLOVERRIDES")"
        val_reg_d3d11="$(manifest_get_reg_prev "$manifest" "d3d11")"
        val_reg_d3d10core="$(manifest_get_reg_prev "$manifest" "d3d10core")"
        val_reg_dxgi="$(manifest_get_reg_prev "$manifest" "dxgi")"
        val_reg_winemetal="$(manifest_get_reg_prev "$manifest" "winemetal")"
        val_reg_d3d9="$(manifest_get_reg_prev "$manifest" "d3d9")"
    elif [[ -f "$prev_backend_file" ]]; then
        local legacy_backend
        legacy_backend="$(head -n 1 "$prev_backend_file" || true)"
        if [[ -n "$legacy_backend" ]]; then
            val_backend="$legacy_backend"
        fi
        val_wine_d3d="$(read_env_var_from_conf "$conf" "WINE_D3D_CONFIG")"
    else
        val_wine_d3d="$(read_env_var_from_conf "$conf" "WINE_D3D_CONFIG")"
    fi

    local bak
    bak="$(backup_cxbottle_conf "$conf")"
    rewrite_cxbottle_conf "$conf" \
        "$val_backend" \
        "$val_libvulkan" \
        "$val_mvk" \
        "$val_dxmt" \
        "$val_wine_d3d" \
        "$val_overrides"

    apply_user_reg_overrides "$user_reg" \
        "$val_reg_d3d11" \
        "$val_reg_d3d10core" \
        "$val_reg_dxgi" \
        "$val_reg_winemetal" \
        "$val_reg_d3d9"

    printf 'Reverted HedgehogWSI overrides in CrossOver bottle (CrossOver.app untouched).\n'
    printf '  Bottle:       %s\n' "$bottle_dir"

    if [[ -f "$manifest" ]]; then
        revert_manifest_files "$manifest"
    else
        if [[ -f "$target_dylib" ]]; then
            rm -f "$target_dylib"
            printf '  Removed file: %s\n' "$target_dylib"
        fi
    fi

    rm -f "$prev_backend_file"
    if [[ -d "$target_dir" ]]; then
        rmdir "$target_dir" 2>/dev/null || true
    fi

    local k v
    for k in "${MANAGED_KEYS[@]}"; do
        v="$(read_env_var_from_conf "$conf" "$k")"
        if [[ "$v" == "<unset>" ]]; then
            printf '  Key removed:  %s\n' "$k"
        else
            printf '  Key restored: %s=%s\n' "$k" "$v"
        fi
    done

    if [[ -f "$user_reg" ]]; then
        local rk rv
        for rk in "${MANAGED_REG_KEYS[@]}"; do
            rv="$(read_reg_override "$user_reg" "$rk")"
            if [[ "$rv" == "__UNSET__" ]]; then
                printf '  Reg removed:  %s\n' "$rk"
            else
                printf '  Reg restored: %s=%s\n' "$rk" "$rv"
            fi
        done
    fi

    printf '  Backup saved: %s\n' "$bak"
    if [[ -n "$LAST_USER_REG_BAK" ]]; then
        printf '  user.reg bak: %s\n' "$LAST_USER_REG_BAK"
    fi
}

print_manifest_status() {
    local manifest="$1"
    if [[ ! -f "$manifest" ]]; then
        printf 'Manifest:       <not present>\n'
        return 0
    fi
    printf 'Manifest:       %s (present)\n' "$manifest"
    local line rest sha fpath cur_sha state count=0
    while IFS= read -r line; do
        case "$line" in
            FILE=*)
                count=$((count + 1))
                rest="${line#FILE=}"
                sha="${rest%% *}"
                fpath="${rest#* }"
                if [[ ! -e "$fpath" ]]; then
                    state="missing"
                else
                    cur_sha="$(file_sha256 "$fpath")"
                    if [[ "$cur_sha" == "$sha" ]]; then
                        state="ok"
                    else
                        state="MODIFIED"
                    fi
                fi
                printf '  Tracked file: %s [%s]\n' "$fpath" "$state"
                ;;
        esac
    done < "$manifest"
    if [[ "$count" -eq 0 ]]; then
        printf '  Tracked file: <none>\n'
    fi
}

do_status() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local target_dylib="$target_dir/libMoltenVK.dylib"
    local manifest="$target_dir/manifest.env"
    local win32u cx_winemetal active_backend

    win32u="$(find_win32u_so "$CROSSOVER_APP" || true)"
    cx_winemetal="$(find_crossover_dxmt_winemetal "$CROSSOVER_APP" || true)"
    active_backend="$(manifest_get_field "$manifest" "BACKEND")"
    if [[ "$active_backend" == "<unset>" ]]; then
        active_backend="<none>"
    fi

    printf 'Bottle:         %s\n' "$bottle_dir"
    printf 'CrossOver.app:  %s\n' "$CROSSOVER_APP"
    printf 'Active backend: %s\n' "$active_backend"

    if [[ -n "$win32u" ]] && check_win32u_cx_libvulkan "$win32u"; then
        printf 'win32u.so:      %s (CX_LIBVULKAN: YES)\n' "$win32u"
    elif [[ -n "$win32u" ]]; then
        printf 'win32u.so:      %s (CX_LIBVULKAN: NO)\n' "$win32u"
    else
        printf 'win32u.so:      <not found>\n'
    fi

    if [[ -n "$cx_winemetal" ]]; then
        printf 'DXMT winemetal: %s (present)\n' "$cx_winemetal"
    else
        printf 'DXMT winemetal: <not found>\n'
    fi

    print_manifest_status "$manifest"

    if [[ -f "$target_dylib" ]]; then
        printf 'Bottle dylib:   %s (archs: %s)\n' "$target_dylib" "$(dylib_archs "$target_dylib")"
    else
        printf 'Bottle dylib:   <not installed>\n'
    fi

    if [[ -n "$DYLIB_PATH" ]]; then
        if [[ -f "$DYLIB_PATH" ]]; then
            printf 'Source dylib:   %s (archs: %s)\n' "$DYLIB_PATH" "$(dylib_archs "$DYLIB_PATH")"
        else
            printf 'Source dylib:   %s (<not found>)\n' "$DYLIB_PATH"
        fi
    fi

    printf 'CX_GRAPHICS_BACKEND:               %s\n' "$(read_env_var_from_conf "$conf" "CX_GRAPHICS_BACKEND")"
    printf 'CX_LIBVULKAN:                      %s\n' "$(read_env_var_from_conf "$conf" "CX_LIBVULKAN")"
    printf 'MVK_CONFIG_DECOUPLED_PRESENTATION: %s\n' "$(read_env_var_from_conf "$conf" "MVK_CONFIG_DECOUPLED_PRESENTATION")"
    printf 'DXMT_ASYNC_PRESENT:                %s\n' "$(read_env_var_from_conf "$conf" "DXMT_ASYNC_PRESENT")"
    printf 'WINE_D3D_CONFIG:                   %s\n' "$(read_env_var_from_conf "$conf" "WINE_D3D_CONFIG")"
    printf 'WINEDLLOVERRIDES:                  %s\n' "$(read_env_var_from_conf "$conf" "WINEDLLOVERRIDES")"

    local user_reg="$bottle_dir/user.reg"
    if [[ -f "$user_reg" ]]; then
        printf 'user.reg:       %s (present)\n' "$user_reg"
    else
        printf 'user.reg:       %s (<not present>)\n' "$user_reg"
    fi
    printf 'user.reg [Software\\\\Wine\\\\DllOverrides]:\n'
    local rk rv
    for rk in "${MANAGED_REG_KEYS[@]}"; do
        rv="$(read_reg_override "$user_reg" "$rk")"
        if [[ "$rv" == "__UNSET__" ]]; then
            printf '  %-10s    <unset>\n' "${rk}:"
        else
            printf '  %-10s    %s\n' "${rk}:" "$rv"
        fi
    done
}

main() {
    parse_args "$@"
    local bottle_dir
    bottle_dir="$(resolve_bottle_dir "$BOTTLE_ARG")"
    case "$ACTION" in
        apply)  do_apply "$bottle_dir" ;;
        revert) do_revert "$bottle_dir" ;;
        status) do_status "$bottle_dir" ;;
    esac
}

main "$@"
