# HedgehogWSI Benchmark & Phase 0 Attribution Methodology

Before claiming any driver-level win on arbitrary Vulkan applications, HedgehogWSI runs a controlled Phase 0 attribution matrix via `hedgehogwsi-bench` (zero game-engine code) on live Apple Silicon hardware.

## Phase 0 Confounder Sweep (`tools/m4_phase0_sweep.sh`)

| Case | Configuration | What It Isolates |
|---|---|---|
| `P0_offscreen` | Offscreen Vulkan rendering (`1280×720`, no swapchain) | Pure driver command-encoding + GPU ceiling (`A0` equivalent) |
| `P1_windowed_stock` | Stock MoltenVK windowed `IMMEDIATE` 3-img (`TRANSFER_DST_BIT` on) | Baseline MoltenVK stall signature (`p99 ≈ 15–16 ms`) |
| `P1_async_submit` | Same + `MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS=0` | Tests whether async queue submits alone move or eliminate the stall |
| `P1_fb_only` | Stock MoltenVK windowed `IMMEDIATE` 3-img, **color-attachment-only** (no `TRANSFER_DST_BIT`) | Isolates `CAMetalLayer.framebufferOnly = YES` loss compression penalty |
| `P1_equal_qos` | Same + `USER_INTERACTIVE` QoS + focus-scoped `LatencyCritical` on Vulkan render thread | Removes thread-QoS confounder from offscreen/windowed 1% lows |
| `P1_hedgehog_mvk` | **HedgehogWSI-patched MoltenVK** with `MVK_CONFIG_DECOUPLED_PRESENTATION=1` | Direct proof of the decoupled presenter inside MoltenVK |
| `P2_fullscreen_stock` / `P2_fullscreen_offscreen` | Matched fullscreen resolution (`1680×1050`) offscreen + fullscreen | Fixes the missing `A7` fullscreen control |
| `P3_vsync_input_first_stock` | 60 Hz `FIFO` depth-1 (`poll → sim → acquire → submit → present`) | Baseline post-input submit stall (~14–16 ms) |
| `P3_vsync_input_first_pacer` | Same + `hwsi_pacer_wait_before_input()` | Proves pre-input VSync JIT shifts stall before input without dropping refresh |
| `P3_vsync_layer` | Same + `VK_LAYER_HEDGEHOG_macos_latency` | Verifies explicit pacing + stall attribution layer overhead and accuracy |
| `P4_heavy_4k_fill` | High-resolution / heavy fragment fill workload (`3840×2160` or `fill_scale=4`) | Proves opt-in decoupled presenter does not regress GPU-bound scenes when off, and quantifies exact blit cost when on |

## Acceptance Targets (Apple M4 Mac mini, 60 Hz Display)

- **Reproducer Check:** Stock MoltenVK `P1_windowed_stock` reproduces near-refresh p99 stalls (`≥ 10 ms`) on `hedgehogwsi-bench` (confirming the issue is independent of any game engine).
- **Decoupled MoltenVK Target (`P1_hedgehog_mvk`):**
  - Average FPS `≥ 0.85 × P0_offscreen` on `hedgehogwsi-bench` and real Vulkan titles.
  - `p99 < 4.0 ms` (eliminating the `15–16 ms` compositor stall band).
  - `1% low ≥ 0.70 × P0_offscreen_1pct_low`.
- **FIFO Preservation:** Stock `FIFO` throughput stays locked to display refresh (`~59.9–60.0 FPS`) with zero spurious drops.
- **Pre-Input JIT Target (`P3_vsync_input_first_pacer`):** Post-input blocking (`max(acquire, submit)`) drops from `~14–16 ms` to `≤ 3.5 ms` while sustaining `≥ 59.5 FPS`.
- **Validation:** Zero Vulkan validation-layer errors and zero `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1` errors.
