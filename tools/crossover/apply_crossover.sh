#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Non-destructive macOS CrossOver bottle helper for HedgehogWSI patched MoltenVK.
# Configures bottle-local drive_c/hedgehogwsi/libMoltenVK.dylib and cxbottle.conf
# [EnvironmentVariables] (CX_GRAPHICS_BACKEND=wined3d, CX_LIBVULKAN, and
# MVK_CONFIG_DECOUPLED_PRESENTATION). Never modifies CrossOver.app in place.

set -euo pipefail

ACTION=""
BOTTLE_ARG=""
DYLIB_PATH=""
CROSSOVER_APP="/Applications/CrossOver.app"
DECOUPLED_VAL="1"

usage() {
    cat <<'EOF'
Usage:
  apply_crossover.sh --apply  --bottle <name|dir> --dylib <path> [--crossover-app <path>] [--decoupled 0|1]
  apply_crossover.sh --revert --bottle <name|dir> [--crossover-app <path>]
  apply_crossover.sh --status --bottle <name|dir> [--dylib <path>] [--crossover-app <path>]

Options:
  --apply                 Verify prerequisites, copy dylib into bottle, and update cxbottle.conf
  --revert                Remove HedgehogWSI entries from cxbottle.conf and delete bottle-local dylib
  --status                Inspect bottle, CrossOver CX_LIBVULKAN support, and dylib status (read-only)
  --bottle <name|dir>     CrossOver bottle name or direct path to bottle directory
  --dylib <path>          Path to HedgehogWSI libMoltenVK.dylib (must contain an x86_64 slice)
  --crossover-app <path>  Path to CrossOver.app (default: /Applications/CrossOver.app; read-only)
  --decoupled 0|1         Value for MVK_CONFIG_DECOUPLED_PRESENTATION on --apply (default: 1)
  -h, --help              Show this help message
EOF
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

set_action() {
    if [[ -n "$ACTION" ]]; then
        die "Specify only one of --apply, --revert, or --status."
    fi
    ACTION="$1"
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
            --bottle)
                [[ $# -ge 2 ]] || die "Missing value for --bottle"
                BOTTLE_ARG="$2"
                shift 2
                ;;
            --dylib)
                [[ $# -ge 2 ]] || die "Missing value for --dylib"
                DYLIB_PATH="$2"
                shift 2
                ;;
            --crossover-app)
                [[ $# -ge 2 ]] || die "Missing value for --crossover-app"
                CROSSOVER_APP="$2"
                shift 2
                ;;
            --decoupled)
                [[ $# -ge 2 ]] || die "Missing value for --decoupled"
                DECOUPLED_VAL="$2"
                shift 2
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
    if [[ "$ACTION" == "apply" && -z "$DYLIB_PATH" ]]; then
        die "--dylib <path> is required for --apply."
    fi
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
    local mode="$2"
    local dylib_target="$3"
    local decoupled_val="$4"
    local restore_backend="${5:-}"
    local tmp="${conf}.hedgehogwsi.tmp"

    awk -v mode="$mode" -v dylib_path="$dylib_target" -v decoupled_val="$decoupled_val" -v restore_backend="$restore_backend" '
        BEGIN {
            in_env = 0
            seen_env = 0
            wrote_entries = 0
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
                if (mode == "apply" && !wrote_entries) {
                    print "\"CX_GRAPHICS_BACKEND\" = \"wined3d\""
                    print "\"CX_LIBVULKAN\" = \"" dylib_path "\""
                    print "\"MVK_CONFIG_DECOUPLED_PRESENTATION\" = \"" decoupled_val "\""
                    wrote_entries = 1
                } else if (mode == "revert" && restore_backend != "" && !wrote_entries) {
                    print "\"CX_GRAPHICS_BACKEND\" = " restore_backend
                    wrote_entries = 1
                }
                next
            }
            in_env = 0
            print $0
            next
        }
        in_env && clean ~ /^[[:space:]]*"?(CX_GRAPHICS_BACKEND|CX_LIBVULKAN|MVK_CONFIG_DECOUPLED_PRESENTATION)"?[[:space:]]*=/ {
            next
        }
        {
            print $0
        }
        END {
            if (mode == "apply" && !seen_env) {
                print ""
                print "[EnvironmentVariables]"
                print "\"CX_GRAPHICS_BACKEND\" = \"wined3d\""
                print "\"CX_LIBVULKAN\" = \"" dylib_path "\""
                print "\"MVK_CONFIG_DECOUPLED_PRESENTATION\" = \"" decoupled_val "\""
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

do_apply() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local win32u
    win32u="$(find_win32u_so "$CROSSOVER_APP" || true)"
    [[ -n "$win32u" ]] || die "Could not locate win32u.so inside $CROSSOVER_APP"
    check_win32u_cx_libvulkan "$win32u" || \
        die "CrossOver win32u.so ($win32u) does not advertise CX_LIBVULKAN support. Upgrade to CrossOver 26+ before applying."

    local archs
    archs="$(verify_dylib_x86_64 "$DYLIB_PATH")"

    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local target_dylib="$target_dir/libMoltenVK.dylib"
    local prev_backend_file="$target_dir/prev_graphics_backend"
    mkdir -p "$target_dir"
    cp -f "$DYLIB_PATH" "$target_dylib"

    if [[ ! -f "$prev_backend_file" ]]; then
        local current_backend
        current_backend="$(read_env_var_from_conf "$conf" "CX_GRAPHICS_BACKEND")"
        if [[ "$current_backend" == "<unset>" ]]; then
            printf '' > "$prev_backend_file"
        else
            printf '%s\n' "$current_backend" > "$prev_backend_file"
        fi
    fi

    local bak
    bak="$(backup_cxbottle_conf "$conf")"
    rewrite_cxbottle_conf "$conf" "apply" "$target_dylib" "$DECOUPLED_VAL" ""

    printf 'Applied HedgehogWSI MoltenVK to CrossOver bottle (CrossOver.app untouched).\n'
    printf '  Bottle:       %s\n' "$bottle_dir"
    printf '  win32u.so:    %s (CX_LIBVULKAN supported)\n' "$win32u"
    printf '  Dylib archs:  %s\n' "$archs"
    printf '  Installed:    %s\n' "$target_dylib"
    printf '  Backend:      CX_GRAPHICS_BACKEND=wined3d (required by CrossOver 26+ win32u.so to honor CX_LIBVULKAN)\n'
    printf '  Decoupled:    MVK_CONFIG_DECOUPLED_PRESENTATION=%s\n' "$DECOUPLED_VAL"
    printf '  Backup saved: %s\n' "$bak"
}

do_revert() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local target_dir="$bottle_dir/drive_c/hedgehogwsi"
    local target_dylib="$target_dir/libMoltenVK.dylib"
    local prev_backend_file="$target_dir/prev_graphics_backend"
    local restore_backend=""

    if [[ -f "$prev_backend_file" ]]; then
        restore_backend="$(head -n 1 "$prev_backend_file" || true)"
    fi

    local bak
    bak="$(backup_cxbottle_conf "$conf")"
    rewrite_cxbottle_conf "$conf" "revert" "" "" "$restore_backend"

    rm -f "$target_dylib" "$prev_backend_file"
    if [[ -d "$target_dir" ]]; then
        rmdir "$target_dir" 2>/dev/null || true
    fi

    printf 'Reverted HedgehogWSI overrides in CrossOver bottle (CrossOver.app untouched).\n'
    printf '  Bottle:       %s\n' "$bottle_dir"
    printf '  Removed keys: CX_LIBVULKAN, MVK_CONFIG_DECOUPLED_PRESENTATION\n'
    if [[ -n "$restore_backend" ]]; then
        printf '  Restored:     CX_GRAPHICS_BACKEND=%s\n' "$restore_backend"
    else
        printf '  Removed key:  CX_GRAPHICS_BACKEND\n'
    fi
    printf '  Removed file: %s\n' "$target_dylib"
    printf '  Backup saved: %s\n' "$bak"
}

do_status() {
    local bottle_dir="$1"
    local conf="$bottle_dir/cxbottle.conf"
    local target_dylib="$bottle_dir/drive_c/hedgehogwsi/libMoltenVK.dylib"
    local win32u
    win32u="$(find_win32u_so "$CROSSOVER_APP" || true)"

    printf 'Bottle:         %s\n' "$bottle_dir"
    printf 'CrossOver.app:  %s\n' "$CROSSOVER_APP"
    if [[ -n "$win32u" ]] && check_win32u_cx_libvulkan "$win32u"; then
        printf 'win32u.so:      %s (CX_LIBVULKAN: YES)\n' "$win32u"
    elif [[ -n "$win32u" ]]; then
        printf 'win32u.so:      %s (CX_LIBVULKAN: NO)\n' "$win32u"
    else
        printf 'win32u.so:      <not found>\n'
    fi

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

    printf 'CX_BACKEND:     %s\n' "$(read_env_var_from_conf "$conf" "CX_GRAPHICS_BACKEND")"
    printf 'CX_LIBVULKAN:   %s\n' "$(read_env_var_from_conf "$conf" "CX_LIBVULKAN")"
    printf 'MVK_DECOUPLED:  %s\n' "$(read_env_var_from_conf "$conf" "MVK_CONFIG_DECOUPLED_PRESENTATION")"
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
