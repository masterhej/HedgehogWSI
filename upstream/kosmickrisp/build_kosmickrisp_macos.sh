#!/bin/bash
# Build a private arm64 Mesa KosmicKrisp ICD with HedgehogWSI's decoupled Metal WSI patch
# without modifying system Vulkan installations or global caches.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd -P)
root=$(cd "$here/../.." && pwd -P)
out="$root/out/kosmickrisp-build"
pin=cad5ef5553b83009f6e5c805011b653bd72a46db
source_repo=${MESA_SOURCE:-https://gitlab.freedesktop.org/mesa/mesa.git}

if [[ $(uname -s) != Darwin ]]; then
    echo "This build requires macOS 26+ (Metal 4 SDK) on Apple Silicon." >&2
    exit 1
fi

export PATH="/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/bin:/usr/local/bin:$PATH"
export PKG_CONFIG_PATH="/opt/homebrew/lib/pkgconfig:/opt/homebrew/share/pkgconfig:/opt/homebrew/opt/llvm/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export CMAKE_PREFIX_PATH="/opt/homebrew/opt/llvm:/opt/homebrew:${CMAKE_PREFIX_PATH:-}"

mkdir -p "$root/.cache" "$out"
work=$(mktemp -d "$root/.cache/kosmickrisp-build.XXXXXXXX")
mkdir -p "$work/tmp"
export TMPDIR="$work/tmp/"
echo "Building Mesa KosmicKrisp in $work"

python3 -m venv "$work/venv"
# shellcheck source=/dev/null
source "$work/venv/bin/activate"
pip install --quiet --upgrade meson mako packaging pyyaml

git clone --no-checkout --no-hardlinks --depth 1 --branch main "$source_repo" "$work/mesa"
cd "$work/mesa"
if [[ $(git rev-parse HEAD) != "$pin" ]]; then
    git fetch --depth 1 origin "$pin"
fi
git checkout --detach "$pin"
[[ $(git rev-parse HEAD) == "$pin" ]]

shopt -s nullglob
patches=("$here"/patches/*.patch)
if [[ ${#patches[@]} -eq 0 ]]; then
    echo "No KosmicKrisp patches found in $here/patches" >&2
    exit 1
fi
for patch in "${patches[@]}"; do
    git apply --check --whitespace=error-all "$patch"
    git apply --whitespace=error-all "$patch"
done

meson setup "$work/build" "$work/mesa" \
    --buildtype=release \
    --prefix="$work/install" \
    -Dplatforms=macos \
    -Dvulkan-drivers=kosmickrisp \
    -Dgallium-drivers= \
    -Dopengl=false \
    -Dzstd=disabled \
    --prefer-static

ninja -C "$work/build"
ninja -C "$work/build" install

dylib=$(find "$work/install" -name 'libvulkan_kosmickrisp*.dylib' | head -n 1)
if [[ -z "$dylib" || ! -f "$dylib" ]]; then
    echo "libvulkan_kosmickrisp.dylib not produced." >&2
    exit 1
fi

xcrun lipo "$dylib" -verify_arch arm64
cp "$dylib" "$out/libvulkan_kosmickrisp.dylib"
cat > "$out/HedgehogKosmicKrisp_icd.json" << 'ICDEOF'
{
    "file_format_version": "1.0.0",
    "ICD": {
        "library_path": "./libvulkan_kosmickrisp.dylib",
        "api_version": "1.4.0"
    }
}
ICDEOF
printf 'VK_DRIVER_FILES=%s\n' "$out/HedgehogKosmicKrisp_icd.json"
