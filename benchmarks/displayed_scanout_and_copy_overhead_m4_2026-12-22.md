# Displayed scanout and copy overhead on Apple M4 (v0.6.0)

**2026-12-22** · Apple M4 (10-core GPU) · macOS 27.3.1 (build 26C91) · 1920×1080 main display at 60.00 Hz · 1280×720 window · 0.5 s warmup · 3.0 s measurement

**Faster submission did not increase physical refresh.** In the unlocked window,
patched MoltenVK went from 60.01 to 1088.67 submissions/s with decoupling enabled.
Both runs returned 181 displayed frames at 60.00 Hz. In native Metal, moving
drawable acquisition off the producer kept the event loop responsive.
Under heavy GPU load the copy took longer, and direct rendering had lower
median input latency in both the paced VSync and immediate comparisons.

## Native Metal timing and frame outcomes

`hedgehogwsi-metal-bench` ran with the screen unlocked. The layer's
`maximumDrawableCount` is **d**. The v0.6.0 presenter defaults to **d=2**.
The light workload used 4 passes and the heavy workload used 64. Both async
modes used four private texture slots, independent of d. The **d=3** comparison
covers the three VSync modes only. The d=3 measurements omit `direct-immediate`,
`async-immediate` and render GPU durations.

- `submit_fps` counts producer submissions per second. `displayed_fps` measures
  cadence from positive `MTLDrawable.presentedTime` timestamps.
- **Input** measures `input_to_display` from the benchmark's input sample.
  **Submit** measures `submit_to_display` from render submission. Both end at
  the same frame's positive presentation timestamp. All latencies are in ms.
  These are software measurements and cannot establish physical click-to-photon latency.
- **Dropped** counts failed presentations or Metal reporting `presentedTime == 0.0`.
  **Superseded** counts retired work such as an older completed frame replaced
  before presentation. Neither outcome supplies a display sample.

| d | Passes | Mode | `submit_fps` | `displayed_fps` (Hz) | Dropped | Superseded | Input p50 | Input p99 | Submit p50 |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 4 | `direct-vsync` | 60.4 | 60.00 | 0 | 0 | 48.79 | 48.98 | 32.21 |
| 2 | 4 | `direct-vsync-paced` | 60.3 | 60.00 | 0 | 0 | 33.91 | 44.84 | 32.20 |
| 2 | 4 | `async-mailbox` | 7139.4 | 60.00 | 0 | 21237 | 33.20 | 33.48 | 33.08 |
| 2 | 4 | `direct-immediate` | 360.7 | 359.99* | 0 | 0 | 10.21 | 10.87 | 7.51 |
| 2 | 4 | `async-immediate` | 6655.2 | 360.12* | 0 | 18886 | 8.44 | 8.97 | 8.31 |
| 2 | 64 | `direct-vsync` | 60.3 | 60.00 | 0 | 0 | 48.76 | 48.80 | 32.19 |
| 2 | 64 | `direct-vsync-paced` | 59.0 | 58.99 | 0 | 0 | 34.23 | 45.15 | 32.17 |
| 2 | 64 | `async-mailbox` | 523.1 | 60.00 | 0 | 1388 | 40.60 | 42.01 | 38.70 |
| 2 | 64 | `direct-immediate` | 313.5 | 313.09* | 0 | 0 | 10.15 | 14.27 | 7.37 |
| 2 | 64 | `async-immediate` | 515.2 | 355.43* | 0 | 476 | 15.18 | 18.09 | 13.67 |
| 3 | 4 | `direct-vsync` | 60.7 | 60.00 | 0 | 0 | 65.44 | 65.48 | 48.86 |
| 3 | 4 | `direct-vsync-paced` | 60.3 | 60.00 | 0 | 0 | 50.49 | 61.70 | 48.70 |
| 3 | 4 | `async-mailbox` | 7143.3 | 60.00 | 0 | 21247 | 49.88 | 50.16 | 49.76 |

\* In windowed immediate mode at d=2, the timestamps track **WindowServer
compositor latches**. Even at roughly 360 Hz the physical panel still scans
out at **60.00 Hz**. A positive timestamp cannot establish that a complete
frame was visible for a refresh.

### What queue depth changes

With light `direct-vsync`, reducing d from 3 to 2 cut median input-to-display
from **65.44 to 48.79 ms** and submit-to-display from **48.86 to 32.21 ms**.
Both savings were **16.65 ms**, one vblank at this refresh rate. The
`async-mailbox` submit median also fell from 49.76 to 33.08 ms. Selecting the
freshest completed frame before the copy cannot bypass drawables already
committed to Core Animation.

## Native Metal waits, copy overhead and event handling

All times are in ms. JIT sleep precedes input sampling. The direct path waits
in `nextDrawable` on the producer, while the asynchronous latest-completed-frame
presenter waits on its worker. **Max pump gap** is `event_pump_max_gap_ms`,
the longest interval between event pumps. **Copy duty** is the accumulated
presentation-pass GPU duration as a percentage of elapsed measurement time.
**Ring VRAM** counts only the current private texture payload. Direct modes
need zero extra copies and zero private ring memory. `n/a` indicates an
unreported measurement.

| d | Passes | Mode | JIT sleep | `nextDrawable` wait | Render GPU | Copy GPU | Copy duty | Ring VRAM (MB) | Max pump gap |
| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 4 | `direct-vsync` | 0.00 | 16.41 | 0.287 | 0.000 | 0.00% | 0.00 | 17.17 |
| 2 | 4 | `direct-vsync-paced` | 13.53 | 2.88 | 0.287 | 0.000 | 0.00% | 0.00 | 35.63 |
| 2 | 4 | `async-mailbox` | 0.00 | 16.42 | 0.243 | 0.099 | 0.60% | 14.06 | 1.08 |
| 2 | 4 | `direct-immediate` | 0.00 | 2.66 | 0.292 | 0.000 | 0.00% | 0.00 | 3.52 |
| 2 | 4 | `async-immediate` | 0.00 | 2.69 | 0.226 | 0.105 | 3.77% | 14.06 | 1.05 |
| 2 | 64 | `direct-vsync` | 0.00 | 16.39 | 3.850 | 0.000 | 0.00% | 0.00 | 17.01 |
| 2 | 64 | `direct-vsync-paced` | 12.79 | 3.97 | 3.866 | 0.000 | 0.00% | 0.00 | 45.76 |
| 2 | 64 | `async-mailbox` | 0.00 | 15.12 | 5.002 | 1.487 | 9.01% | 14.06 | 4.00 |
| 2 | 64 | `direct-immediate` | 0.00 | 3.05 | 3.212 | 0.000 | 0.00% | 0.00 | 7.75 |
| 2 | 64 | `async-immediate` | 0.00 | 0.74 | 5.206 | 1.561 | 55.65% | 14.06 | 5.02 |
| 3 | 4 | `direct-vsync` | 0.00 | 16.29 | n/a | 0.000 | 0.00% | 0.00 | 17.04 |
| 3 | 4 | `direct-vsync-paced` | 13.06 | 3.29 | n/a | 0.000 | 0.00% | 0.00 | 41.15 |
| 3 | 4 | `async-mailbox` | 0.00 | 16.33 | n/a | 0.096 | 0.59% | 14.06 | 1.21 |

At d=2 with light load, `async-mailbox` waited 16.42 ms for a drawable while
the maximum event-pump gap was just 1.08 ms. Under heavy load the copy grew
from 0.099 to 1.487 ms. In `async-immediate` it grew from 0.105 to 1.561 ms
and ran at a much higher cadence than the VSync copy, reaching **55.65% duty**.
Duty describes time spent on the pass. It does not measure total GPU utilization
or predict an equivalent percentage loss in application throughput.

## Which Mode Should You Use?

These choices compare d=2 at the same workload and sync setting.

| Priority | Mode | Evidence and trade-off |
| --- | --- | --- |
| Simple VSync baseline | `direct-vsync` | 60.00 Hz at both loads with no copy or private ring. Waiting after input raised the light input median to 48.79 ms. |
| Lower median input latency under heavy load with VSync | `direct-vsync-paced` | 34.23 ms vs 40.60 ms for `async-mailbox`, with zero copies and 0.00 MB of ring VRAM. Cadence fell to 58.99 Hz and the maximum pump gap reached 45.76 ms. |
| Frequent event handling with VSync | `async-mailbox` | Held 60.00 Hz under heavy load with a 4.00 ms maximum pump gap and 42.01 ms input p99 vs 45.15 ms paced. The copy cost 9.01% duty plus a 14.06 MB ring. |
| Lower immediate-mode latency under heavy load | `direct-immediate` | Input p50/p99 of 10.15/14.27 ms beat 15.18/18.09 ms for `async-immediate`, with no copy or ring. Maximum pump gap was 7.75 ms vs 5.02 ms. |
| Lowest light-load input median with VSync off | `async-immediate` | 8.44 ms vs 10.21 ms direct and a 1.05 ms maximum pump gap. Recheck under contention given the heavy run's 55.65% copy duty. |

## Vulkan display timing on patched MoltenVK

`hedgehogwsi-bench` used `VK_GOOGLE_display_timing` with the v0.6.0 patched
universal MoltenVK build in the unlocked window. The first two rows vary
`MVK_CONFIG_DECOUPLED_PRESENTATION`. The last two compare explicit pre-input
pacing in `vsync-input-first` with unchanged FIFO semantics.

| Case | Frames | `submit_fps` | `displayed_frames` | `unshown_or_dropped` | `displayed_fps` (Hz) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Windowed control (0) | 181 | 60.01 | 181 | 0 | 60.00 |
| Windowed decoupled (1) | 3266 | 1088.67 | 181 | 3085 | 60.00 |
| FIFO `pacer=0` | 181 | 60.01 | 181 | 0 | 60.00 |
| FIFO `pacer=1` | 179 | 59.32 | 179 | 0 | 59.33 |

Both windowed runs had displayed intervals of **16.667 ms at p50 and p99**.
The decoupled producer recorded a 1% low of 585.21 FPS and frame intervals
of 0.931 ms p50 and 1.537 ms p99. The 3085 submissions without a reported
display sample are an aggregate. Vulkan timing alone cannot split them into
superseded frames and compositor drops.

| FIFO case | Mean post-input submit stall (ms) | Pre-input JIT sleep (ms) |
| --- | ---: | ---: |
| `pacer=0` | 14.643 | 0.000 |
| `pacer=1` | 3.370 | 13.227 |

Pacing reduced the mean post-input submit stall by **77.0%**. The paced
run displayed all 179 submissions but its 59.32 submit FPS fell below the
[Phase 0 target](../docs/BENCHMARK_METHODOLOGY.md) of 59.5 FPS.

## Locked-screen check

With `CGSSessionScreenIsLocked=True`, `hedgehogwsi-metal-bench` using
`libhedgehog` reported **0 displayed frames and 359–360 dropped frames**.
Metal returned `presentedTime == 0.0`. The unpatched system MoltenVK build
substituted `mvkGetRuntimeNanoseconds()` for zero and reported **340 displayed
frames** on the locked screen. Those synthetic timestamps provide no display
evidence. The patched presentation path preserves the drop and omits the sample.

## Recorded v0.6.0 validation

- Linux CTest passed 7/7 in Release and 7/7 with ASan+UBSan. The complexity
  check reported zero warnings across 701 first-party functions.
- Apple M4 macOS Release CTest passed 15/15. With
  `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`, both `test_metal_presenter_macos`
  and `hedgehogwsi-metal-bench` passed with zero warnings or errors. The separate
  `async-mailbox` validation run recorded 60.00 Hz, zero drops, a 0.021 ms
  GPU copy and 0.13% duty.
