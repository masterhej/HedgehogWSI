#!/bin/bash
# Build a private MoltenVK ICD without editing an existing checkout or installing it.
# Uses Xcode (xcodebuild) when full Xcode is active, or falls back to MoltenVK's
# CMake + Ninja build under Apple Command Line Tools.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
out="$root/out/moltenvk-build"
pin=5189f8de86ec365860f63bf1da736815cfaea5cd
source_repo=${MOLTENVK_SOURCE:-https://github.com/KhronosGroup/MoltenVK.git}
arch_mode=${HWSI_MOLTENVK_ARCH:-arm64}
deployment_target=${MACOSX_DEPLOYMENT_TARGET:-13.0}

usage() {
    cat <<'EOF'
Usage: build_moltenvk_macos.sh [OPTIONS]

Build patched MoltenVK for macOS into out/moltenvk-build/.

Options:
  --arch <arm64|x86_64|universal>  Target architecture slice(s)
                                   (env: HWSI_MOLTENVK_ARCH, default: arm64)
  --deployment-target <ver>        Minimum macOS deployment target
                                   (env: MACOSX_DEPLOYMENT_TARGET, default: 13.0)
  -h, --help                       Show this help message and exit

Environment:
  HWSI_MOLTENVK_USE_CMAKE=1        Force Command Line Tools CMake + Ninja build
  MOLTENVK_SOURCE=<url|path>       Override upstream MoltenVK Git repository
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --arch)
            if [[ $# -lt 2 ]]; then
                echo "Missing value for --arch" >&2
                usage >&2
                exit 2
            fi
            arch_mode=$2
            shift 2
            ;;
        --arch=*)
            arch_mode=${1#*=}
            shift
            ;;
        --deployment-target)
            if [[ $# -lt 2 ]]; then
                echo "Missing value for --deployment-target" >&2
                usage >&2
                exit 2
            fi
            deployment_target=$2
            shift 2
            ;;
        --deployment-target=*)
            deployment_target=${1#*=}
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
    arm64)
        archs=(arm64)
        ;;
    x86_64)
        archs=(x86_64)
        ;;
    universal)
        archs=(arm64 x86_64)
        ;;
    *)
        echo "Unsupported --arch value: $arch_mode (expected arm64, x86_64, or universal)" >&2
        exit 2
        ;;
esac

if [[ ! "$deployment_target" =~ ^[0-9]+(\.[0-9]+)*$ ]]; then
    echo "Invalid --deployment-target value: $deployment_target" >&2
    exit 2
fi

if [[ $(uname -s) != Darwin ]]; then
    echo "This build requires macOS." >&2
    exit 1
fi

mkdir -p "$root/.cache" "$out"
work=$(mktemp -d "$root/.cache/moltenvk-build.XXXXXXXX")
mkdir -p "$work/tmp" "$work/modules" "$work/cpm-cache" "$work/slices"
export TMPDIR="$work/tmp/"
export CLANG_MODULE_CACHE_PATH="$work/modules"
export CPM_SOURCE_CACHE="$work/cpm-cache"
export MACOSX_DEPLOYMENT_TARGET="$deployment_target"

echo "Building MoltenVK ($arch_mode, macOS $deployment_target) in $work"
git clone --no-checkout --no-hardlinks "$source_repo" "$work/MoltenVK"
cd "$work/MoltenVK"
git checkout --detach "$pin"
[[ $(git rev-parse HEAD) == "$pin" ]]

for patch in \
    "$here/patches/0001-mvk-preserve-dropped-presentedTime-zero.patch" \
    "$here/patches/0002-mvk-add-decoupled-async-presenter-for-immediate.patch"
do
    git apply --check --whitespace=error-all "$patch"
    git apply --whitespace=error-all "$patch"
done

use_xcode=0
if [[ "${HWSI_MOLTENVK_USE_CMAKE:-0}" != "1" ]] && xcodebuild -version >/dev/null 2>&1; then
    use_xcode=1
fi

slice_dylibs=()
if [[ "$use_xcode" == "1" ]]; then
    build_system="xcode"
    echo "Using full Xcode build path"
    ./fetchDependencies --macos
    for slice_arch in "${archs[@]}"; do
        echo "Building Xcode slice: $slice_arch (macOS $deployment_target)"
        rm -rf Package/Latest
        xcodebuild build -project MoltenVKPackaging.xcodeproj \
            -scheme 'MoltenVK Package (macOS only)' -configuration Release \
            -destination 'generic/platform=macOS' \
            -derivedDataPath "$work/DerivedData-$slice_arch" \
            ARCHS="$slice_arch" ONLY_ACTIVE_ARCH=NO \
            MACOSX_DEPLOYMENT_TARGET="$deployment_target" \
            COMPILATION_CACHE_ENABLE_CACHING=NO
        slice_out="$work/slices/$slice_arch/libMoltenVK.dylib"
        mkdir -p "$work/slices/$slice_arch"
        cp Package/Latest/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib "$slice_out"
        xcrun lipo "$slice_out" -verify_arch "$slice_arch"
        slice_dylibs+=("$slice_out")
    done
else
    build_system="cmake"
    echo "Using Command Line Tools CMake + Ninja build path"
    for slice_arch in "${archs[@]}"; do
        echo "Building CMake + Ninja slice: $slice_arch (macOS $deployment_target)"
        cmake -S "$work/MoltenVK" -B "$work/build-$slice_arch" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_OSX_ARCHITECTURES="$slice_arch" \
            -DCMAKE_OSX_DEPLOYMENT_TARGET="$deployment_target" \
            -DCMAKE_INSTALL_PREFIX="$work/install-$slice_arch" \
            -DMOLTEN_VK_WITH_CCACHE=OFF \
            -DMVK_EXCLUDE_SPIRV_TOOLS=ON \
            -DCPM_SOURCE_CACHE="$work/cpm-cache"
        cmake --build "$work/build-$slice_arch" --target MoltenVK
        cmake --install "$work/build-$slice_arch" --prefix "$work/install-$slice_arch"
        slice_out="$work/install-$slice_arch/lib/libMoltenVK.dylib"
        xcrun lipo "$slice_out" -verify_arch "$slice_arch"
        slice_dylibs+=("$slice_out")
    done
fi

if [[ "${#slice_dylibs[@]}" -gt 1 ]]; then
    mkdir -p "$work/universal"
    dylib="$work/universal/libMoltenVK.dylib"
    xcrun lipo -create "${slice_dylibs[@]}" -output "$dylib"
else
    dylib="${slice_dylibs[0]}"
fi

final_dylib="$out/libMoltenVK.dylib"
cp "$dylib" "$final_dylib"
chmod 755 "$final_dylib"
install_name_tool -id "@rpath/libMoltenVK.dylib" "$final_dylib"
codesign --force --sign - "$final_dylib"

for slice_arch in "${archs[@]}"; do
    xcrun lipo "$final_dylib" -verify_arch "$slice_arch"
done
echo "=== MoltenVK dylib verification ==="
xcrun lipo -info "$final_dylib"
otool -D "$final_dylib"
vtool -show-build "$final_dylib"
codesign --verify --verbose=1 "$final_dylib"

# The pinned manifest uses ./libMoltenVK.dylib relative to its own directory.
cp MoltenVK/icd/MoltenVK_icd.json "$out/HedgehogMoltenVK_icd.json"

dylib_sha256=$(shasum -a 256 "$final_dylib" | awk '{print $1}')
archs_json=""
for slice_arch in "${archs[@]}"; do
    if [[ -n "$archs_json" ]]; then
        archs_json+=", "
    fi
    archs_json+="\"$slice_arch\""
done

cat > "$out/build_info.json" <<EOF
{
  "pin": "$pin",
  "archs": [$archs_json],
  "deployment_target": "$deployment_target",
  "build_system": "$build_system",
  "install_name": "@rpath/libMoltenVK.dylib",
  "dylib": "out/moltenvk-build/libMoltenVK.dylib",
  "sha256": "$dylib_sha256"
}
EOF

printf 'VK_DRIVER_FILES=%s\n' "$out/HedgehogMoltenVK_icd.json"
printf 'BUILD_INFO=%s\n' "$out/build_info.json"
