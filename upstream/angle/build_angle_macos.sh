#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Reproducible standalone macOS builder for HedgehogWSI's patched Google ANGLE
# Metal backend (libEGL.dylib + libGLESv2.dylib + macos_gles_bench).
# Parses ANGLE's own .gni source lists into a clean CMake/Ninja build using
# Apple Clang and macOS system zlib (-lz), requiring zero Chromium depot_tools.

set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

ANGLE_REPO="${HWSI_ANGLE_REPO:-https://chromium.googlesource.com/angle/angle}"
ANGLE_COMMIT="${HWSI_ANGLE_COMMIT:-dd43f14fc4a2c80a01bf622e8d41a5bdb0e09342}"
PATCH_DIR="$SCRIPT_DIR/patches"

ANGLE_SOURCE=""
BUILD_DIR="$REPO_ROOT/build/angle-metal"
OUT_DIR="$REPO_ROOT/out/angle-build"
ARCH="arm64"
CLEAN="0"
JOBS="${HWSI_JOBS:-}"

usage() {
    cat <<'EOF'
Usage: build_angle_macos.sh [options]

Options:
  --arch arm64|x86_64|universal  Target macOS architecture (default: arm64)
  --angle-dir <dir>              Read the pinned commit from a local ANGLE checkout
  --out-dir <dir>                Output directory (default: out/angle-build)
  --clean                        Clean build directory before configuring
  --jobs N                       Parallel ninja jobs (default: sysctl hw.ncpu)
  -h, --help                     Show this help message
EOF
}

die() {
    printf 'ERROR: %s\n' "$*" >&2
    exit 1
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch) ARCH="$2"; shift 2 ;;
        --angle-dir) ANGLE_SOURCE="$2"; shift 2 ;;
        --out-dir) OUT_DIR="$2"; shift 2 ;;
        --clean) CLEAN="1"; shift ;;
        --jobs) JOBS="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) die "Unknown option: $1" ;;
    esac
done

case "$ARCH" in
    arm64|x86_64|universal) ;;
    *) die "Invalid --arch '$ARCH' (expected arm64, x86_64, or universal)" ;;
esac

if [[ -z "$JOBS" ]]; then
    JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"
fi

ensure_angle_source() {
    # A supplied checkout is only a fetch source. Never patch, reset or clean it.
    unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR GIT_OBJECT_DIRECTORY
    local source="$ANGLE_REPO"
    if [[ -n "$ANGLE_SOURCE" ]]; then
        source="$(cd -- "$ANGLE_SOURCE" && pwd -P)" || die "Invalid ANGLE checkout"
        git -C "$source" cat-file -e "${ANGLE_COMMIT}^{commit}" || die "Missing pinned ANGLE commit"
    fi
    mkdir -p "$REPO_ROOT/.cache"
    ANGLE_DIR="$(mktemp -d "$REPO_ROOT/.cache/angle-metal-src.XXXXXXXX")"
    trap 'rm -rf -- "$ANGLE_DIR"' EXIT
    git -C "$ANGLE_DIR" init -q
    if [[ -n "$ANGLE_SOURCE" ]]; then
        git -C "$ANGLE_DIR" fetch --depth 1 \
            --upload-pack="git -c uploadpack.allowAnySHA1InWant=true upload-pack" -- "$source" "$ANGLE_COMMIT"
    else
        git -C "$ANGLE_DIR" fetch --depth 1 -- "$source" "$ANGLE_COMMIT"
    fi
    git -C "$ANGLE_DIR" checkout --detach FETCH_HEAD

    local patch
    shopt -s nullglob
    for patch in "$PATCH_DIR"/*.patch; do
        printf 'Applying %s...\n' "$(basename "$patch")"
        git -C "$ANGLE_DIR" apply --check --whitespace=error-all "$patch"
        git -C "$ANGLE_DIR" apply "$patch"
    done
    shopt -u nullglob
}

generate_cmake_project() {
    local src_dir="$1"
    local gen_dir="$2"
    mkdir -p "$gen_dir/angle" "$gen_dir/zlib_shim"

    # Generate angle_commit.h via ANGLE's own script (falls back cleanly if shallow).
    python3 "$src_dir/src/commit_id.py" gen "$gen_dir/angle/angle_commit.h" "$gen_dir/angle/angle_commit.h.d" || true
    if [[ ! -f "$gen_dir/angle/angle_commit.h" ]]; then
        cat > "$gen_dir/angle/angle_commit.h" <<EOF
#define ANGLE_COMMIT_HASH "${ANGLE_COMMIT:0:12}"
#define ANGLE_COMMIT_HASH_SIZE 12
#define ANGLE_COMMIT_DATE "unknown date"
#define ANGLE_COMMIT_POSITION 0
EOF
    fi

    # Generate ANGLEShaderProgramVersion.h cleanly.
    python3 - "$src_dir" "$gen_dir/angle/ANGLEShaderProgramVersion.h" "$ANGLE_COMMIT" <<'PYEOF'
import hashlib, pathlib, sys
src_dir, out_file, commit = sys.argv[1], sys.argv[2], sys.argv[3]
h = hashlib.sha256(commit.encode()).hexdigest()[:16]
pathlib.Path(out_file).write_text(
    f'#define ANGLE_PROGRAM_VERSION "{h}"\n'
    f'#define ANGLE_PROGRAM_VERSION_HASH_SIZE 16\n'
)
PYEOF

    # Minimal macOS system <zlib.h> wrapper for ANGLE's Program/BlobCache gzip helpers.
    cat > "$gen_dir/zlib_shim/compression_utils_portable.h" <<'EOF'
// SPDX-License-Identifier: MIT
// Minimal macOS system-zlib adapter for ANGLE's zlib_internal gzip helpers.
#ifndef HWSI_ANGLE_COMPRESSION_UTILS_PORTABLE_H_
#define HWSI_ANGLE_COMPRESSION_UTILS_PORTABLE_H_

#include <zlib.h>
#include <cstdint>
#include <cstring>

namespace zlib_internal {

enum WrapperType {
    ZLIB,
    GZIP,
    ZRAW,
};

inline uLong GzipExpectedCompressedSize(uLong input_size) {
    return compressBound(input_size) + 32;
}

inline int CompressHelper(WrapperType wrapper_type,
                          Bytef *dest,
                          uLongf *dest_len,
                          const Bytef *source,
                          uLong source_len,
                          int compression_level,
                          void *(*malloc_fn)(size_t),
                          void (*free_fn)(void *)) {
    (void)malloc_fn;
    (void)free_fn;
    z_stream stream;
    std::memset(&stream, 0, sizeof(stream));
    stream.next_in = const_cast<Bytef *>(source);
    stream.avail_in = static_cast<uInt>(source_len);
    stream.next_out = dest;
    stream.avail_out = static_cast<uInt>(*dest_len);

    int window_bits = MAX_WBITS;
    if (wrapper_type == GZIP) window_bits = MAX_WBITS + 16;
    else if (wrapper_type == ZRAW) window_bits = -MAX_WBITS;

    int err = deflateInit2(&stream, compression_level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY);
    if (err != Z_OK) return err;

    err = deflate(&stream, Z_FINISH);
    if (err != Z_STREAM_END) {
        deflateEnd(&stream);
        return err == Z_OK ? Z_BUF_ERROR : err;
    }
    *dest_len = stream.total_out;
    return deflateEnd(&stream);
}

inline int GzipCompressHelper(Bytef *dest,
                              uLongf *dest_len,
                              const Bytef *source,
                              uLong source_len,
                              void *(*malloc_fn)(size_t),
                              void (*free_fn)(void *)) {
    return CompressHelper(GZIP, dest, dest_len, source, source_len,
                          Z_DEFAULT_COMPRESSION, malloc_fn, free_fn);
}

inline uint32_t GetGzipUncompressedSize(const Bytef *compressed_buffer, size_t length) {
    if (!compressed_buffer || length < 18) return 0;
    const Bytef *tail = compressed_buffer + length - 4;
    return static_cast<uint32_t>(tail[0]) |
           (static_cast<uint32_t>(tail[1]) << 8) |
           (static_cast<uint32_t>(tail[2]) << 16) |
           (static_cast<uint32_t>(tail[3]) << 24);
}

inline int GzipUncompressHelper(Bytef *dest,
                                uLongf *dest_len,
                                const Bytef *source,
                                uLong source_len) {
    z_stream stream;
    std::memset(&stream, 0, sizeof(stream));
    stream.next_in = const_cast<Bytef *>(source);
    stream.avail_in = static_cast<uInt>(source_len);
    stream.next_out = dest;
    stream.avail_out = static_cast<uInt>(*dest_len);

    int err = inflateInit2(&stream, MAX_WBITS + 16);
    if (err != Z_OK) return err;

    err = inflate(&stream, Z_FINISH);
    if (err != Z_STREAM_END) {
        inflateEnd(&stream);
        return err == Z_OK ? Z_BUF_ERROR : err;
    }
    *dest_len = stream.total_out;
    return inflateEnd(&stream);
}

}  // namespace zlib_internal

#endif  // HWSI_ANGLE_COMPRESSION_UTILS_PORTABLE_H_
EOF

    # Parse ANGLE's .gni source lists and emit a clean CMakeLists.txt.
    python3 - "$src_dir" "$gen_dir" <<'PYEOF'
import pathlib, re, sys

src_dir = pathlib.Path(sys.argv[1]).resolve()
gen_dir = pathlib.Path(sys.argv[2]).resolve()

def parse_gni_lists(gni_path: pathlib.Path, prefix: str = "") -> dict[str, list[str]]:
    text = gni_path.read_text()
    # Strip comments
    text = re.sub(r'#.*', '', text)
    lists: dict[str, list[str]] = {}
    # Match simple top-level assignments: name = [ ... ] or name = other + [ ... ]
    pattern = re.compile(r'([A-Za-z0-9_]+)\s*(\+?=)\s*(?:([A-Za-z0-9_]+)\s*\+\s*)?\[([^\]]*)\]', re.DOTALL)
    for m in pattern.finditer(text):
        name, op, base, body = m.group(1), m.group(2), m.group(3), m.group(4)
        items = re.findall(r'"([^"]+)"', body)
        if prefix:
            items = [prefix + it for it in items]
        if op == '=':
            val = list(lists.get(base, [])) if base else []
            val.extend(items)
            lists[name] = val
        else:
            lists.setdefault(name, []).extend(items)
    return lists

def compile_sources(items: list[str]) -> list[str]:
    exts = ('.c', '.cc', '.cpp', '.m', '.mm')
    out = []
    seen = set()
    for it in items:
        if it.endswith(exts) and it not in seen:
            full = src_dir / it
            if full.exists():
                seen.add(it)
                out.append(str(full))
    return out

gles_gni = parse_gni_lists(src_dir / "src/libGLESv2.gni")
comp_gni = parse_gni_lists(src_dir / "src/compiler.gni")
mtl_gni = parse_gni_lists(src_dir / "src/libANGLE/renderer/metal/metal_backend.gni",
                          prefix="src/libANGLE/renderer/metal/")

common_srcs = (
    gles_gni["libangle_common_sources"]
    + gles_gni["libangle_common_shader_state_sources"]
    + gles_gni["xxhash_sources"]
    + [
        "src/common/angle_version_info.cpp",
        "src/common/backtrace_utils_noop.cpp",
        "src/common/apple_platform_utils.mm",
        "src/common/system_utils_apple.cpp",
        "src/common/system_utils_posix.cpp",
        "src/common/system_utils_mac.cpp",
        "src/common/gl/cgl/FunctionsCGL.cpp",
    ]
)
# Exclude non-Apple OS implementations that were appended inside if-blocks in gni
exclude_common = {
    "src/common/backtrace_utils_android.cpp",
    "src/common/system_utils_linux.cpp",
    "src/common/linux/window_system.cpp",
    "src/common/system_utils_ios.cpp",
    "src/common/system_utils_win.cpp",
    "src/common/system_utils_winuwp.cpp",
    "src/common/system_utils_win32.cpp",
}
common_srcs = [s for s in common_srcs if s not in exclude_common]

image_util_srcs = [
    s for s in gles_gni["libangle_image_util_sources"]
    if s != "src/image_util/AstcDecompressor.cpp"
] + ["src/image_util/AstcDecompressorNoOp.cpp"]

gpu_info_srcs = (
    gles_gni["libangle_gpu_info_util_sources"]
    + gles_gni["libangle_gpu_info_util_mac_sources"]
)

translator_srcs = (
    comp_gni["angle_preprocessor_sources"]
    + comp_gni["angle_translator_sources"]
    + comp_gni["angle_translator_essl_symbol_table_sources"]
    + comp_gni["angle_translator_lib_msl_sources"]
)

libangle_srcs = (
    gles_gni["libangle_sources"]
    + gles_gni["libangle_mac_sources"]
    + [
        "src/libANGLE/capture/FrameCapture_mock.cpp",
        "src/libANGLE/capture/serialize_mock.cpp",
    ]
    + mtl_gni["metal_backend_sources"]
)

libglesv2_srcs = (
    [s for s in gles_gni["libglesv2_entry_point_sources"]
     if "explicit_context" not in s]
    + gles_gni["libglesv2_sources"]
)

libegl_srcs = (
    gles_gni["libegl_sources"]
    + ["src/libEGL/egl_loader_autogen.cpp"]
)

def cmake_list(var: str, files: list[str]) -> str:
    body = "\n".join(f'  "{f}"' for f in compile_sources(files))
    return f"set({var}\n{body}\n)\n"

cmake = f'''cmake_minimum_required(VERSION 3.20)
project(angle_metal LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING "")

add_compile_definitions(
  NDEBUG
  ANGLE_ENABLE_METAL
  ANGLE_CAPTURE_ENABLED=0
  ANGLE_PLATFORM_EXPORT=
  ANGLE_IS_64_BIT_CPU
  GL_SILENCE_DEPRECATION
  EGL_EGL_PROTOTYPES=1
  GL_GLES_PROTOTYPES=1
  GL_GLEXT_PROTOTYPES
  EGL_EGLEXT_PROTOTYPES
)

add_compile_options(
  -O2
  -fvisibility=hidden
  -Wno-deprecated-declarations
  -Wno-nullability-completeness
  -Wno-unguarded-availability
  -Wno-unused-function
  -Wno-unused-variable
  -Wno-switch
  -Wno-sign-compare
  -Wno-reorder
  -Wno-missing-field-initializers
  -Wno-c++20-extensions
  -Wno-unsafe-buffer-usage
  -Wno-unused-command-line-argument
)

set(ANGLE_INCLUDE_DIRS
  "{src_dir}/include"
  "{src_dir}/src"
  "{src_dir}/src/common/base"
  "{src_dir}/src/common/third_party/xxhash/src"
  "{gen_dir}"
  "{gen_dir}/angle"
  "{gen_dir}/zlib_shim"
)

{cmake_list("ANGLE_COMMON_SRCS", common_srcs)}
{cmake_list("ANGLE_IMAGE_UTIL_SRCS", image_util_srcs)}
{cmake_list("ANGLE_GPU_INFO_SRCS", gpu_info_srcs)}
{cmake_list("ANGLE_TRANSLATOR_SRCS", translator_srcs)}
{cmake_list("ANGLE_LIBANGLE_SRCS", libangle_srcs)}
{cmake_list("ANGLE_LIBGLESV2_SRCS", libglesv2_srcs)}
{cmake_list("ANGLE_LIBEGL_SRCS", libegl_srcs)}

# Compile Metal renderer .mm files strictly without ARC (-fno-objc-arc), matching upstream BUILD.gn.
foreach(f ${{ANGLE_LIBANGLE_SRCS}})
  if(f MATCHES "\\\\.mm$")
    set_source_files_properties("${{f}}" PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
  endif()
endforeach()
foreach(f ${{ANGLE_COMMON_SRCS}} ${{ANGLE_GPU_INFO_SRCS}})
  if(f MATCHES "\\\\.mm$")
    set_source_files_properties("${{f}}" PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
  endif()
endforeach()

add_library(angle_common STATIC ${{ANGLE_COMMON_SRCS}})
target_include_directories(angle_common PUBLIC ${{ANGLE_INCLUDE_DIRS}})
target_compile_definitions(angle_common PRIVATE LIBANGLE_IMPLEMENTATION)

add_library(angle_support STATIC ${{ANGLE_IMAGE_UTIL_SRCS}} ${{ANGLE_GPU_INFO_SRCS}} ${{ANGLE_TRANSLATOR_SRCS}})
target_include_directories(angle_support PUBLIC ${{ANGLE_INCLUDE_DIRS}})
target_compile_definitions(angle_support PRIVATE LIBANGLE_IMPLEMENTATION)

add_library(GLESv2 SHARED ${{ANGLE_LIBANGLE_SRCS}} ${{ANGLE_LIBGLESV2_SRCS}})
target_include_directories(GLESv2 PRIVATE ${{ANGLE_INCLUDE_DIRS}})
target_compile_definitions(GLESv2 PRIVATE
  LIBANGLE_IMPLEMENTATION
  LIBGLESV2_IMPLEMENTATION
  "GL_APICALL=__attribute__((visibility(\\\"default\\\")))"
  "GL_API=__attribute__((visibility(\\\"default\\\")))"
  "EGLAPI=__attribute__((visibility(\\\"default\\\")))"
)
target_link_libraries(GLESv2 PRIVATE
  angle_support
  angle_common
  z
  "-framework Metal"
  "-framework QuartzCore"
  "-framework Cocoa"
  "-framework CoreGraphics"
  "-framework CoreFoundation"
  "-framework IOKit"
  "-framework IOSurface"
  "-framework Foundation"
)
set_target_properties(GLESv2 PROPERTIES
  OUTPUT_NAME "GLESv2"
  INSTALL_NAME_DIR "@rpath"
  BUILD_RPATH "@loader_path"
  INSTALL_RPATH "@loader_path"
)

add_library(EGL SHARED ${{ANGLE_LIBEGL_SRCS}})
target_include_directories(EGL PRIVATE ${{ANGLE_INCLUDE_DIRS}})
target_compile_definitions(EGL PRIVATE
  LIBEGL_IMPLEMENTATION
  ANGLE_USE_EGL_LOADER
  "ANGLE_DISPATCH_LIBRARY=\\\"libGLESv2\\\""
  "EGLAPI=__attribute__((visibility(\\\"default\\\")))"
)
target_link_libraries(EGL PRIVATE
  angle_common
  "-framework Foundation"
  "-framework CoreFoundation"
  "-framework CoreGraphics"
  "-framework IOKit"
)
set_target_properties(EGL PROPERTIES
  OUTPUT_NAME "EGL"
  INSTALL_NAME_DIR "@rpath"
  BUILD_RPATH "@loader_path"
  INSTALL_RPATH "@loader_path"
)
'''
(gen_dir / "CMakeLists.txt").write_text(cmake)
print(f"Generated CMakeLists.txt ({len(compile_sources(libangle_srcs))} libANGLE/Metal sources, {len(compile_sources(translator_srcs))} translator sources)")
PYEOF
}

build_one_arch() {
    local target_arch="$1"
    local bdir="$BUILD_DIR/$target_arch"
    local gen_dir="$BUILD_DIR/gen"

    if [[ "$CLEAN" == "1" ]]; then
        rm -rf "$bdir"
    fi
    cmake -S "$gen_dir" -B "$bdir" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES="$target_arch"
    ninja -C "$bdir" -j "$JOBS" GLESv2 EGL
}

main() {
    ensure_angle_source
    generate_cmake_project "$ANGLE_DIR" "$BUILD_DIR/gen"

    mkdir -p "$OUT_DIR"
    if [[ "$ARCH" == "universal" ]]; then
        build_one_arch "arm64"
        build_one_arch "x86_64"
        lipo -create "$BUILD_DIR/arm64/libGLESv2.dylib" "$BUILD_DIR/x86_64/libGLESv2.dylib" \
            -output "$OUT_DIR/libGLESv2.dylib"
        lipo -create "$BUILD_DIR/arm64/libEGL.dylib" "$BUILD_DIR/x86_64/libEGL.dylib" \
            -output "$OUT_DIR/libEGL.dylib"
    else
        build_one_arch "$ARCH"
        cp "$BUILD_DIR/$ARCH/libGLESv2.dylib" "$OUT_DIR/libGLESv2.dylib"
        cp "$BUILD_DIR/$ARCH/libEGL.dylib" "$OUT_DIR/libEGL.dylib"
    fi

    install_name_tool -id "@rpath/libGLESv2.dylib" "$OUT_DIR/libGLESv2.dylib" || true
    install_name_tool -id "@rpath/libEGL.dylib" "$OUT_DIR/libEGL.dylib" || true

    # Build standalone macOS OpenGL ES 3.0 benchmark
    local bench_arch="$ARCH"
    if [[ "$ARCH" == "universal" ]]; then
        bench_arch="arm64"
    fi
    clang++ -O2 -std=c++17 -fobjc-arc -arch "$bench_arch" \
        "$REPO_ROOT/tools/macos_gles_bench.mm" \
        -o "$OUT_DIR/macos_gles_bench" \
        -framework Cocoa -framework QuartzCore

    cat > "$OUT_DIR/build_info.json" <<EOF
{
  "component": "angle-metal",
  "angle_commit": "$ANGLE_COMMIT",
  "arch": "$ARCH",
  "patches": [
    "0001-angle-metal-add-opt-in-asynchronous-latest-frame-pre.patch"
  ]
}
EOF
    ls -lh "$OUT_DIR/libEGL.dylib" "$OUT_DIR/libGLESv2.dylib" "$OUT_DIR/macos_gles_bench"
    printf 'libEGL.dylib archs:    %s\n' "$(lipo -archs "$OUT_DIR/libEGL.dylib")"
    printf 'libGLESv2.dylib archs: %s\n' "$(lipo -archs "$OUT_DIR/libGLESv2.dylib")"
    printf 'ANGLE Metal build complete in %s\n' "$OUT_DIR"
}

main
