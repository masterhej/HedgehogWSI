#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Reproducible macOS cross-build script for HedgehogWSI's patched Mesa Zink WGL
# (Windows PE opengl32.dll for x64 and 32-bit x86 WoW64, plus win_gl_bench*.exe).
# Keeps all caches, clones, venvs, and build outputs inside the repository.

set -euo pipefail
export PATH="/opt/homebrew/opt/bison/bin:/usr/local/opt/bison/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

MESA_REPO="${HWSI_MESA_REPO:-https://gitlab.freedesktop.org/mesa/mesa.git}"
MESA_COMMIT="${HWSI_MESA_COMMIT:-cad5ef5553b83009f6e5c805011b653bd72a46db}"
PATCH_DIR="$SCRIPT_DIR/patches"

MESA_SOURCE=""
BUILD_ROOT="$REPO_ROOT/build/zink-wgl"
OUT_DIR="$REPO_ROOT/out/zink-build"
VENV_DIR="$REPO_ROOT/.cache/zink-meson-venv"
LLVM_MINGW_DIR="${HWSI_LLVM_MINGW_DIR:-}"
ARCH="both"
CLEAN="0"
JOBS="${HWSI_JOBS:-}"

usage() {
    cat <<'EOF'
Usage: build_zink_wgl_macos.sh [options]

Options:
  --arch x64|x32|both        Target PE architectures (default: both)
  --mesa-dir <dir>           Read the pinned commit from a local Mesa checkout
  --venv-dir <dir>           Python venv for meson/mako/pyyaml/packaging (default: .cache/zink-meson-venv)
  --llvm-mingw-dir <dir>     Path to llvm-mingw root (containing bin/x86_64-w64-mingw32-clang)
  --out-dir <dir>            Output directory (default: out/zink-build)
  --clean                    Clean build directories before configuring
  --jobs N                   Parallel ninja jobs (default: nproc / sysctl hw.ncpu)
  -h, --help                 Show this help message
EOF
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch) ARCH="$2"; shift 2 ;;
        --mesa-dir) MESA_SOURCE="$2"; shift 2 ;;
        --venv-dir) VENV_DIR="$2"; shift 2 ;;
        --llvm-mingw-dir) LLVM_MINGW_DIR="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --clean) CLEAN="1"; shift ;;
        --jobs) JOBS="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) die "Unknown option: $1" ;;
    esac
done

case "$ARCH" in
    x64|x32|both) ;;
    *) die "Invalid --arch '$ARCH' (expected x64, x32, or both)" ;;
esac

if [[ -z "$JOBS" ]]; then
    if command -v sysctl >/dev/null 2>&1; then
        JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
    else
        JOBS="$(nproc 2>/dev/null || echo 8)"
    fi
fi

find_llvm_mingw() {
    if [[ -n "$LLVM_MINGW_DIR" ]]; then
        [[ -x "$LLVM_MINGW_DIR/bin/x86_64-w64-mingw32-clang" ]] || \
            die "llvm-mingw clang not found in $LLVM_MINGW_DIR/bin"
        printf '%s\n' "$LLVM_MINGW_DIR"
        return 0
    fi
    if command -v x86_64-w64-mingw32-clang >/dev/null 2>&1; then
        dirname "$(dirname "$(command -v x86_64-w64-mingw32-clang)")"
        return 0
    fi
    local candidate
    for candidate in \
        "$REPO_ROOT/.cache"/llvm-mingw* \
        "$HOME/mtld3d-cache"/llvm-mingw* \
        "$HOME"/llvm-mingw* \
        /opt/llvm-mingw*; do
        if [[ -x "$candidate/bin/x86_64-w64-mingw32-clang" ]]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done
    die "llvm-mingw not found. Pass --llvm-mingw-dir <path> or install llvm-mingw."
}

ensure_meson_venv() {
    if [[ -x "$VENV_DIR/bin/meson" ]] && "$VENV_DIR/bin/python3" -c "import mako, yaml, packaging" >/dev/null 2>&1; then
        export PATH="$VENV_DIR/bin:$PATH"
        return 0
    fi
    mkdir -p "$(dirname "$VENV_DIR")"
    python3 -m venv "$VENV_DIR"
    "$VENV_DIR/bin/pip" install --quiet --upgrade pip meson mako pyyaml packaging
    export PATH="$VENV_DIR/bin:$PATH"
}

ensure_mesa_source() {
    # A supplied checkout is only a fetch source. Never patch, reset or clean it.
    unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_OBJECT_DIRECTORY
    local source="$MESA_REPO"
    if [[ -n "$MESA_SOURCE" ]]; then
        source="$(cd -- "$MESA_SOURCE" && pwd -P)" || die "Invalid Mesa checkout"
        git -C "$source" cat-file -e "${MESA_COMMIT}^{commit}" || die "Missing pinned Mesa commit"
    fi
    mkdir -p "$REPO_ROOT/.cache"
    MESA_DIR="$(mktemp -d "$REPO_ROOT/.cache/mesa-zink-wgl-src.XXXXXXXX")"
    trap 'rm -rf -- "$MESA_DIR"' EXIT
    git -C "$MESA_DIR" init -q
    if [[ -n "$MESA_SOURCE" ]]; then
        git -C "$MESA_DIR" fetch --depth 1 \
            --upload-pack="git -c uploadpack.allowAnySHA1InWant=true upload-pack" -- "$source" "$MESA_COMMIT"
    else
        git -C "$MESA_DIR" fetch --depth 1 -- "$source" "$MESA_COMMIT"
    fi
    git -C "$MESA_DIR" checkout --detach FETCH_HEAD

    local patch
    shopt -s nullglob
    for patch in "$PATCH_DIR"/*.patch; do
        printf 'Applying %s...\n' "$(basename "$patch")"
        git -C "$MESA_DIR" apply --check --whitespace=error-all "$patch"
        git -C "$MESA_DIR" apply "$patch"
    done
    shopt -u nullglob
}

write_cross_file() {
    local target_arch="$1"
    local cross_file="$2"
    local mingw_bin="$3"
    local prefix cpu_family cpu
    if [[ "$target_arch" == "x64" ]]; then
        prefix="x86_64-w64-mingw32"
        cpu_family="x86_64"
        cpu="x86_64"
    else
        prefix="i686-w64-mingw32"
        cpu_family="x86"
        cpu="i686"
    fi
    mkdir -p "$(dirname "$cross_file")"
    cat > "$cross_file" <<EOF
[binaries]
c = '$mingw_bin/${prefix}-clang'
cpp = '$mingw_bin/${prefix}-clang++'
ar = '$mingw_bin/${prefix}-ar'
strip = '$mingw_bin/${prefix}-strip'
windres = '$mingw_bin/${prefix}-windres'
dlltool = '$mingw_bin/${prefix}-dlltool'

[built-in options]
c_args = ['-Wno-unused-command-line-argument']
cpp_args = ['-Wno-unused-command-line-argument']
c_link_args = ['-static-libgcc', '-Wl,-Bstatic', '-lwinpthread', '-Wl,-Bdynamic']
cpp_link_args = ['-static-libgcc', '-static-libstdc++', '-Wl,-Bstatic', '-lc++', '-lunwind', '-lwinpthread', '-Wl,-Bdynamic']

[host_machine]
system = 'windows'
cpu_family = '$cpu_family'
cpu = '$cpu'
endian = 'little'
EOF
}

build_one_arch() {
    local target_arch="$1"
    local mingw_root="$2"
    local mingw_bin="$mingw_root/bin"
    local bdir="$BUILD_ROOT/$target_arch"
    local cross_file="$BUILD_ROOT/cross-${target_arch}.ini"

    if [[ "$CLEAN" == "1" ]]; then
        rm -rf "$bdir"
    fi
    write_cross_file "$target_arch" "$cross_file" "$mingw_bin"

    local meson_bin="$VENV_DIR/bin/meson"
    local native_file="$BUILD_ROOT/native-${target_arch}.ini"
    cat > "$native_file" <<EOF
[binaries]
python = '$VENV_DIR/bin/python3'
python3 = '$VENV_DIR/bin/python3'
EOF
    local setup_args=(
        --cross-file "$cross_file"
        --native-file "$native_file"
        --buildtype=release
        -Db_ndebug=true
        -Dplatforms=windows
        -Dgallium-drivers=zink
        -Dvulkan-drivers=
        -Dopengl=true
        -Dgles1=disabled
        -Dgles2=disabled
        -Dglx=disabled
        -Degl=disabled
        -Dllvm=disabled
        -Dxmlconfig=disabled
        -Dexpat=disabled
        -Dzlib=disabled
        -Dzstd=disabled
        -Dshader-cache=disabled
        -Dgallium-wgl-dll-name=libgallium_wgl
        -Dvideo-codecs=
    )

    # Meson caches the absolute source directory. Reconfigure against this
    # run's disposable tree even when a previous build directory exists.
    if [[ -d "$bdir/meson-private" ]]; then
        setup_args+=(--wipe)
    fi
    "$meson_bin" setup "$bdir" "$MESA_DIR" "${setup_args[@]}"

    ninja -C "$bdir" -j "$JOBS" \
        src/gallium/targets/wgl/libgallium_wgl.dll \
        src/gallium/targets/libgl-gdi/opengl32.dll

    mkdir -p "$OUT_DIR/$target_arch"
    cp "$bdir/src/gallium/targets/wgl/libgallium_wgl.dll" "$OUT_DIR/$target_arch/libgallium_wgl.dll"
    cp "$bdir/src/gallium/targets/libgl-gdi/opengl32.dll" "$OUT_DIR/$target_arch/opengl32.dll"
    "$mingw_bin/llvm-strip" --strip-unneeded "$OUT_DIR/$target_arch/libgallium_wgl.dll" || true
    "$mingw_bin/llvm-strip" --strip-unneeded "$OUT_DIR/$target_arch/opengl32.dll" || true

    printf 'Built %s (%s) + %s (%s)\n' \
        "$OUT_DIR/$target_arch/opengl32.dll" \
        "$(ls -lh "$OUT_DIR/$target_arch/opengl32.dll" | awk '{print $5}')" \
        "$OUT_DIR/$target_arch/libgallium_wgl.dll" \
        "$(ls -lh "$OUT_DIR/$target_arch/libgallium_wgl.dll" | awk '{print $5}')"
    "$mingw_bin/llvm-readobj" --coff-imports "$OUT_DIR/$target_arch/opengl32.dll" | grep -E "Name:" | head -n 20 || true
}

build_bench_binaries() {
    local mingw_bin="$1/bin"
    mkdir -p "$OUT_DIR"
    if [[ "$ARCH" == "x64" || "$ARCH" == "both" ]]; then
        "$mingw_bin/x86_64-w64-mingw32-clang++" -O2 -std=c++17 \
            -static-libgcc -static-libstdc++ -Wl,-Bstatic -lc++ -lunwind -lwinpthread -Wl,-Bdynamic \
            "$REPO_ROOT/tools/win_gl_bench.cpp" \
            -o "$OUT_DIR/win_gl_bench.exe" \
            -lopengl32 -lgdi32 -luser32
    fi
    if [[ "$ARCH" == "x32" || "$ARCH" == "both" ]]; then
        "$mingw_bin/i686-w64-mingw32-clang++" -O2 -std=c++17 \
            -static-libgcc -static-libstdc++ -Wl,-Bstatic -lc++ -lunwind -lwinpthread -Wl,-Bdynamic \
            "$REPO_ROOT/tools/win_gl_bench.cpp" \
            -o "$OUT_DIR/win_gl_bench_x86.exe" \
            -lopengl32 -lgdi32 -luser32
    fi
}

main() {
    local mingw_root
    mingw_root="$(find_llvm_mingw)"
    printf 'Using llvm-mingw: %s\n' "$mingw_root"
    ensure_meson_venv
    ensure_mesa_source

    if [[ "$ARCH" == "x64" || "$ARCH" == "both" ]]; then
        build_one_arch "x64" "$mingw_root"
    fi
    if [[ "$ARCH" == "x32" || "$ARCH" == "both" ]]; then
        build_one_arch "x32" "$mingw_root"
    fi
    build_bench_binaries "$mingw_root"

    cat > "$OUT_DIR/build_info.json" <<EOF
{
  "component": "mesa-zink-wgl",
  "mesa_commit": "$MESA_COMMIT",
  "arch": "$ARCH",
  "llvm_mingw": "$mingw_root",
  "patches": [
    "0001-zink-wgl-wire-swap-interval-to-kopper-present-mode.patch"
  ]
}
EOF
    printf 'Mesa Zink WGL build complete in %s\n' "$OUT_DIR"
}

main
