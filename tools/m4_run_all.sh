#!/usr/bin/env bash
# End-to-end Apple M4 build, unit tests, Metal GPU validation, MoltenVK fork build,
# and Phase 0 + head-to-head benchmark runner (designed for BuildLab macos-external-arm64).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${HWSI_OUT_DIR:-$ROOT/out/m4-verified}"
mkdir -p "$OUT_DIR"

echo "=== System Info ==="
{
  uname -a
  sw_vers || true
  system_profiler SPDisplaysDataType || true
  clang++ --version
  cmake --version
} | tee "$OUT_DIR/system_info.txt"

echo "=== Configure & Build HedgehogWSI (Release) ==="
SDL_FLAGS=()
if ! pkg-config --exists sdl3 2>/dev/null; then
  SDL_FLAGS=(-DHWSI_FETCH_SDL3=ON)
fi
cmake --preset release "${SDL_FLAGS[@]}"
cmake --build --preset release

echo "=== Run Unit & Integration Tests ==="
ctest --preset release --output-on-failure | tee "$OUT_DIR/ctest.log"

echo "=== Run Native Metal Presenter Test Under Metal GPU Validation ==="
MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1 \
  "$ROOT/build/release/test_metal_presenter_macos" | tee "$OUT_DIR/metal_validation.log"

echo "=== Verify Upstream Patches Apply Cleanly ==="
if [[ -d "$ROOT/.cache/upstream-moltenvk" ]]; then
  git -C "$ROOT/.cache/upstream-moltenvk" apply --check "$ROOT"/upstream/moltenvk/patches/*.patch
fi
if [[ -d "$ROOT/.cache/upstream-sdl3" ]]; then
  git -C "$ROOT/.cache/upstream-sdl3" apply --check "$ROOT"/upstream/sdl3/patches/*.patch
fi

if [[ "${HWSI_BUILD_MOLTENVK:-1}" == "1" && -x "$ROOT/upstream/moltenvk/build_moltenvk_macos.sh" ]]; then
  echo "=== Build HedgehogWSI-Patched Drop-In libMoltenVK.dylib ==="
  "$ROOT/upstream/moltenvk/build_moltenvk_macos.sh" | tee "$OUT_DIR/moltenvk_build.log"
  export HWSI_PATCHED_MVK_ICD="$ROOT/out/moltenvk-build/HedgehogMoltenVK_icd.json"
fi

echo "=== Run Phase 0 + Head-to-Head M4 Benchmark Sweep ==="
HWSI_OUT_DIR="$OUT_DIR/bench" "$ROOT/tools/m4_phase0_sweep.sh" | tee "$OUT_DIR/bench_sweep.log"

echo "=== All Apple M4 checks complete ==="
