#!/usr/bin/env bash
# Phase 0 & Head-to-Head Apple M4 Attribution Sweep for HedgehogWSI.
# Runs hedgehogwsi-bench across stock MoltenVK, env confounders, HedgehogWSI-patched MoltenVK,
# and VK_LAYER_HEDGEHOG_macos_latency.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${HWSI_BUILD_DIR:-$ROOT/build/release}"
OUT_DIR="${HWSI_OUT_DIR:-$ROOT/out/m4-phase0}"
BENCH="$BUILD_DIR/bench/hedgehogwsi-bench"
SECONDS_RUN="${HWSI_BENCH_SECONDS:-6}"
WARMUP_RUN="${HWSI_BENCH_WARMUP:-2}"
PATCHED_MVK_ICD="${HWSI_PATCHED_MVK_ICD:-}"

mkdir -p "$OUT_DIR"

if [[ ! -x "$BENCH" ]]; then
  echo "ERROR: benchmark binary not found at $BENCH" >&2
  exit 1
fi

run_case() {
  local name="$1"
  shift
  echo "=== Running $name ==="
  "$@" --seconds "$SECONDS_RUN" --warmup "$WARMUP_RUN" --json "$OUT_DIR/${name}.json"
}

# 1. Offscreen Vulkan baseline ceiling
run_case "P0_offscreen_720p" "$BENCH" --mode offscreen --width 1280 --height 720
run_case "P0_offscreen_1050p" "$BENCH" --mode offscreen --width 1680 --height 1050

# 2. Stock MoltenVK windowed IMMEDIATE + confounders
run_case "P1_stock_windowed_transfer_dst" "$BENCH" --mode windowed --width 1280 --height 720 --transfer-dst 1
MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0 \
  run_case "P1_stock_windowed_async_submits" "$BENCH" --mode windowed --width 1280 --height 720 --transfer-dst 1
run_case "P1_stock_windowed_fb_only" "$BENCH" --mode windowed --width 1280 --height 720 --transfer-dst 0
run_case "P1_stock_windowed_equal_qos" "$BENCH" --mode windowed --width 1280 --height 720 --transfer-dst 0 --qos 1

# 3. Stock MoltenVK fullscreen
run_case "P2_stock_fullscreen" "$BENCH" --mode fullscreen --width 1680 --height 1050 --transfer-dst 0

# 4. 60 Hz FIFO VSync: input-first without vs with explicit pre-input JIT pacer
run_case "P3_vsync_input_first_stock" "$BENCH" --mode vsync-input-first --width 1280 --height 720 --pacer 0
run_case "P3_vsync_input_first_pacer" "$BENCH" --mode vsync-input-first --width 1280 --height 720 --pacer 1
run_case "P3_vsync_acquire_first_stock" "$BENCH" --mode vsync-acquire-first --width 1280 --height 720 --pacer 0

# 5. Explicit Vulkan pacing & telemetry layer
if [[ -f "$BUILD_DIR/VK_LAYER_HEDGEHOG_macos_latency.json" ]]; then
  VK_ADD_LAYER_PATH="$BUILD_DIR" \
  VK_LOADER_LAYERS_ENABLE=VK_LAYER_HEDGEHOG_macos_latency \
  HEDGEHOGWSI_LAYER_TELEMETRY="$OUT_DIR/P3_layer_telemetry.json" \
    run_case "P3_vsync_layer_telemetry" "$BENCH" --mode vsync-input-first --width 1280 --height 720 --pacer 0
fi

# 6. Heavy fill stress test (proves blit overhead on GPU-bound workloads)
run_case "P4_heavy_fill_stock" "$BENCH" --mode windowed --width 1680 --height 1050 --fill-scale 4 --transfer-dst 0

# 7. Patched HedgehogWSI MoltenVK (if built) — identical-binary OFF control vs ON
if [[ -n "$PATCHED_MVK_ICD" && -f "$PATCHED_MVK_ICD" ]]; then
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=0 \
    run_case "P1_hedgehog_mvk_control_off_windowed" "$BENCH" --mode windowed --width 1280 --height 720 --transfer-dst 0 --qos 1
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
    run_case "P1_hedgehog_mvk_windowed" "$BENCH" --mode windowed --width 1280 --height 720 --transfer-dst 0 --qos 1
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=0 \
    run_case "P2_hedgehog_mvk_control_off_fullscreen" "$BENCH" --mode fullscreen --width 1680 --height 1050 --transfer-dst 0 --qos 1
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
    run_case "P2_hedgehog_mvk_fullscreen" "$BENCH" --mode fullscreen --width 1680 --height 1050 --transfer-dst 0 --qos 1
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
    run_case "P3_hedgehog_mvk_fifo_untouched" "$BENCH" --mode vsync-input-first --width 1280 --height 720 --pacer 1
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=0 \
    run_case "P4_hedgehog_mvk_control_off_heavy_fill" "$BENCH" --mode windowed --width 1680 --height 1050 --fill-scale 4 --transfer-dst 0
  VK_DRIVER_FILES="$PATCHED_MVK_ICD" MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
    run_case "P4_hedgehog_mvk_heavy_fill" "$BENCH" --mode windowed --width 1680 --height 1050 --fill-scale 4 --transfer-dst 0
fi

echo "=== Sweep complete: $OUT_DIR ==="
