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
| `P3_vsync_input_first_pacer` | Same + `hwsi_pacer_wait_before_input()` | Measures how much wait moves before input and whether displayed cadence holds |
| `P3_vsync_layer` | Same + `VK_LAYER_HEDGEHOG_macos_latency` | Verifies explicit pacing + stall attribution layer overhead and accuracy |
| `P4_heavy_4k_fill` | High-resolution / heavy fragment fill workload (`3840×2160` or `fill_scale=4`) | Compares GPU-bound throughput with the presenter disabled and enabled |

## Displayed Scanout Timing, Dropped Frames & Copy Overhead

Report producer throughput and displayed cadence separately. Raw FPS in the
Phase 0 tables measures submission or Present throughput. A successful return
from Present only establishes that the application can continue. To measure
presentation, keep the window visible and the screen unlocked. Record display
refresh, window size, drawable count, workload, warmup and measurement time.
Run locked-screen controls separately.

### Native Metal

`hedgehogwsi-metal-bench` compares five paths. Hold the workload and layer
depth fixed when comparing modes, then change depth separately. The
[v0.6.0 M4 runs](../benchmarks/displayed_scanout_and_copy_overhead_m4_2026-12-22.md)
used a 1280×720 window, 0.5 s warmup, 3.0 s measurement, 4 or 64 render
passes and four slots for the asynchronous latest-completed-frame presenter.

| Mode | `displaySyncEnabled` | Where the wait occurs | Extra presentation pass |
| --- | --- | --- | --- |
| `direct-vsync` | YES | Producer acquires after input | None |
| `direct-vsync-paced` | YES | JIT sleep before input, residual acquire on producer | None |
| `async-mailbox` | YES | Worker acquires before selecting the freshest completed frame for VSync | Copy to drawable |
| `direct-immediate` | NO | Producer acquires after input | None |
| `async-immediate` | NO | Worker acquires before selecting the freshest completed frame for immediate presentation | Copy to drawable |

Match each result to its submission by generation and present ID. Read
`MTLDrawable.presentedTime` in the presented handler and keep timestamps in
the same clock domain as the benchmark markers. Use the receipt flags to
distinguish outcomes.

- **Displayed** requires a positive timestamp. Derive `displayed_fps` from
  intervals between strictly increasing display timestamps within a generation.
  Report interval percentiles separately from producer frame times.
- **Dropped** includes `presentedTime == 0.0` and failed presentations.
  Keep `presented_time_ns = 0`. Never substitute callback time, GPU completion
  or a host clock reading.
- **Superseded** includes completed frames displaced by newer work and work
  cancelled at shutdown. Count these separately. A zero receipt timestamp
  alone is ambiguous because telemetry can also be unavailable.

For each displayed frame, measure `input_to_display` from the input sample
and `submit_to_display` from render submission to the same reported display
time. The first includes post-input acquisition on direct paths. The second
isolates the time remaining after commit, including GPU and compositor queues.
Report pre-input JIT sleep, `nextDrawable` wait and `event_pump_max_gap_ms`
(longest interval between event pumps) alongside latency. A worker can wait
for a drawable while the application continues to poll input.

**Physical scanout remains bounded by panel refresh.** In windowed immediate
mode with two drawables, WindowServer reported compositor latches near 360 Hz
on a 60.00 Hz panel. These timestamps measure software presentation. Measuring
light from the panel requires an external sensor.

### GPU and memory costs

Report render GPU duration separately from the presentation pass. Use nonzero
`present_gpu_ns` samples for copy duration, including work that ran on the GPU
even if the frame was later dropped or superseded. Compute copy duty as
`100 × total copy GPU time / elapsed measurement time` over the same interval.
Use differences of cumulative counters across the measured run to exclude
warmup. A missing GPU sample on an async path is unavailable, while a direct
path has no extra copy.

`ring_vram_bytes` counts the current private texture payload
(`width × height × bytes per pixel × slot count`), excluding allocation
padding, previous generations and Core Animation drawables. The four-slot
1280×720 ring occupied 14.06 MB in the benchmark's units. Direct modes used
0.00 MB of ring memory. Varying drawable count alone leaves this payload unchanged.

### Vulkan

With patched MoltenVK, compare `MVK_CONFIG_DECOUPLED_PRESENTATION=0` and
`MVK_CONFIG_DECOUPLED_PRESENTATION=1` on the same windowed workload in
`hedgehogwsi-bench`. With `VK_GOOGLE_display_timing` enabled, read
`actualPresentTime` from `vkGetPastPresentationTimingGOOGLE`. Count valid
display samples separately from submissions and report
`unshown_or_dropped = frames - displayed_frames`. This aggregate cannot
identify individual compositor drops or supersessions. If timing is
unavailable, leave display metrics unavailable.

For `vsync-input-first`, compare FIFO with pre-input pacing off and on.
Report mean post-input submit blocking and pre-input sleep alongside
`submit_fps` and `displayed_fps`. A reduction in blocking alone cannot
establish a latency reduction or sustained refresh.

## Acceptance Targets (Apple M4 Mac mini, 60 Hz Display)

- **Reproducer Check:** Stock MoltenVK `P1_windowed_stock` reproduces near-refresh p99 stalls (`≥ 10 ms`) on `hedgehogwsi-bench` (confirming the issue is independent of any game engine).
- **Decoupled MoltenVK Target (`P1_hedgehog_mvk`):**
  - Average FPS `≥ 0.85 × P0_offscreen` on `hedgehogwsi-bench` and real Vulkan titles.
  - `p99 < 4.0 ms` (eliminating the `15–16 ms` compositor stall band).
  - `1% low ≥ 0.70 × P0_offscreen_1pct_low`.
- **FIFO Preservation:** Stock `FIFO` throughput stays locked to display refresh (`~59.9–60.0 FPS`) with zero spurious drops.
- **Pre-Input JIT Target (`P3_vsync_input_first_pacer`):** Post-input blocking (`max(acquire, submit)`) drops from `~14–16 ms` to `≤ 3.5 ms` while sustaining `≥ 59.5 FPS`.
- **Validation:** Zero Vulkan validation-layer errors and zero `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1` errors.
