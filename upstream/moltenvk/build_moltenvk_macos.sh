#!/bin/bash
# Build a private arm64 MoltenVK ICD without editing an existing checkout or installing it.
# Uses Xcode (xcodebuild) when full Xcode is active, or falls back to MoltenVK's
# CMake + Ninja build under Apple Command Line Tools.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
out="$root/out/moltenvk-build"
pin=5189f8de86ec365860f63bf1da736815cfaea5cd
source_repo=${MOLTENVK_SOURCE:-https://github.com/KhronosGroup/MoltenVK.git}

if [[ $(uname -s) != Darwin ]]; then
    echo "This build requires macOS." >&2
    exit 1
fi

mkdir -p "$root/.cache" "$out"
work=$(mktemp -d "$root/.cache/moltenvk-build.XXXXXXXX")
mkdir -p "$work/tmp" "$work/modules" "$work/cpm-cache"
export TMPDIR="$work/tmp/" CLANG_MODULE_CACHE_PATH="$work/modules" CPM_SOURCE_CACHE="$work/cpm-cache"
echo "Building in $work"
git clone --no-checkout --no-hardlinks "$source_repo" "$work/MoltenVK"
cd "$work/MoltenVK"
git checkout --detach "$pin"
[[ $(git rev-parse HEAD) == "$pin" ]]

for patch in \
    "$here/patches/0001-mvk-preserve-dropped-presentedTime-zero.patch" \
    "$here/patches/0002-mvk-add-decoupled-async-presenter-for-immediate-and-mailbox.patch"
do
    git apply --check --whitespace=error-all "$patch"
    git apply --whitespace=error-all "$patch"
done

use_xcode=0
if [[ "${HWSI_MOLTENVK_USE_CMAKE:-0}" != "1" ]] && xcodebuild -version >/dev/null 2>&1; then
    use_xcode=1
fi

if [[ "$use_xcode" == "1" ]]; then
    echo "Using full Xcode build path"
    ./fetchDependencies --macos
    xcodebuild build -project MoltenVKPackaging.xcodeproj \
        -scheme 'MoltenVK Package (macOS only)' -configuration Release \
        -destination 'generic/platform=macOS' -derivedDataPath "$work/DerivedData" \
        ARCHS=arm64 ONLY_ACTIVE_ARCH=NO COMPILATION_CACHE_ENABLE_CACHING=NO
    dylib=Package/Latest/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib
else
    echo "Using Command Line Tools CMake + Ninja build path"
    cmake -S "$work/MoltenVK" -B "$work/build" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_OSX_ARCHITECTURES=arm64 \
        -DCMAKE_INSTALL_PREFIX="$work/install" \
        -DMOLTEN_VK_WITH_CCACHE=OFF \
        -DMVK_EXCLUDE_SPIRV_TOOLS=ON \
        -DCPM_SOURCE_CACHE="$work/cpm-cache"
    cmake --build "$work/build" --target MoltenVK
    cmake --install "$work/build" --prefix "$work/install"
    dylib="$work/install/lib/libMoltenVK.dylib"
fi

xcrun lipo "$dylib" -verify_arch arm64
cp "$dylib" "$out/libMoltenVK.dylib"
# The pinned manifest uses ./libMoltenVK.dylib relative to its own directory.
cp MoltenVK/icd/MoltenVK_icd.json "$out/HedgehogMoltenVK_icd.json"
printf 'VK_DRIVER_FILES=%s\n' "$out/HedgehogMoltenVK_icd.json"
