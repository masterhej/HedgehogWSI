# HedgehogWSI Architecture

## Core Thesis

Three distinct mechanisms drive competitive macOS frame pacing and input responsiveness on Apple Silicon. Keeping them separated, and putting each in the right architectural layer, is the difference between a rock-solid developer ecosystem and a brittle driver hack:

| Mechanism | Where It Belongs | Why |
|---|---|---|
| **Asynchronous latest-completed-frame presentation** (decoupling `CAMetalLayer.nextDrawable` via private intermediate textures + dedicated `USER_INTERACTIVE` queue) | **Inside the Vulkan ICD** (`MoltenVK` / `Mesa KosmicKrisp`) and in **`libhedgehog` (`hwsi_presenter.h`)** for native Metal apps | Avoids Vulkan `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` proxy rewriting, binary semaphore host-signaling hacks, and Hardened Runtime / direct-linkage loader bypasses |
| **Closed-loop pre-input VSync JIT pacing** (shifting residual acquire/submit wait *before* input sampling) | **Explicit pre-input call** via `libhedgehog` (`hwsi_pacer.h`) or `VK_AMD_anti_lag` input markers in `VK_LAYER_HEDGEHOG_macos_latency` | Sleeping before polling allows fresher input. Sleeping inside `vkAcquireNextImageKHR` after polling ages the input sample. |
| **Capture-scoped mouse input and QoS** | **SDL3 upstream** + **`libhedgehog` (`hwsi_input.h`)** | The app or windowing layer owns input capture and focus, including when to restore coalescing and end `NSActivityLatencyCritical`. |

## Drawable depth and latency in v0.6.0

The native Metal presenter has two independent pools. `slot_count` defaults
to four private render textures. `max_drawable_count` defaults to **2** for
`CAMetalLayer.maximumDrawableCount` (zero selects the default, 3 is optional).
The [M4 light-load comparison](../benchmarks/displayed_scanout_and_copy_overhead_m4_2026-12-22.md)
showed a saving of one vblank (about 16.7 ms at 60.00 Hz) with two drawables.
For direct VSync, median `submit_to_display` fell from 48.86 to 32.21 ms.
For the VSync-aligned asynchronous latest-completed-frame presenter it fell
from 49.76 to 33.08 ms.

The worker owns `nextDrawable`, removing that post-input stall from the
producer and its event loop. It picks the freshest completed texture once
a drawable becomes available. The producer can still encounter backpressure
if all slots are busy or the receipt queue fills. Consume receipts regularly,
even when display telemetry is disabled.

This separation reduces the time input waits before submission. With light load
and two drawables, median `input_to_display` fell from 48.79 ms in
`direct-vsync` to 33.20 ms in `async-mailbox`. The corresponding
`submit_to_display` medians were 32.21 and 33.08 ms. After render commit,
Core Animation's drawable queue still governs how long committed frames wait.
GPU contention also lengthens the extra presentation pass. In `async-mailbox`
the copy rose from 0.099 ms under light load to 1.487 ms under heavy load.
Direct rendering with pre-input pacing avoids this copy and the private ring.

---

## Measured Attribution Breakdown (Apple M4 Reference Data)

Reference measurements on base Apple M4 Mac mini (10-core GPU, 16 GB Unified, macOS 27.2.1, 1680×1050 @ 60 Hz):

1. **Offscreen Throughput Gap (`A0: 784.9 FPS` vs `M0: 1,028.1 FPS`, Δ = `0.301 ms/frame`):**
   - Pure command-encoding / state-translation / render-pass difference. **Not recoverable** by a WSI/presentation layer alone.
2. **Windowed Uncapped Presentation Penalty (`A1: 516.8 FPS, 1.935 ms` vs `M1: 965.4 FPS, 1.036 ms`):**
   - MoltenVK adds `0.661 ms` over `A0`; Metal decoupled presenter adds `0.063 ms` over `M0`.
   - **`0.598 ms` (~66.5% of the frame-interval gap)** and **~5–6× higher 1% lows (`61.3 → ~300–355 FPS`)** come from eliminating `CAMetalLayer.nextDrawable` stalls on the render thread.
3. **60 Hz VSync Post-Input Blocking (`A6: 14.70 ms submit stall` vs `M6: 13.80 ms pre-input JIT + 2.49 ms acquire`):**
   - `12.21 ms` reduction in measured post-input blocking wait when pacing executes before input sampling.

---

## Non-Negotiable Invariants

### 1. Asynchronous Latest-Completed-Frame Ring (`RingState` / `hwsi_presenter`)
- **Single drawable owner:** Exactly one presenter thread calls `[CAMetalLayer nextDrawable]`.
- **Freshness ordering:** The presenter blocks in `nextDrawable()` **first**, and *only after obtaining a drawable* calls `claimFreshestReady()` so a frame picked before a drawable stall never ages unnecessarily.
- **No recycling while presenting.** A displayed slot follows `Free → Acquired → Submitted → ReadyLatest → Presenting → Free`. Reuse requires completion of the GPU presentation pass. The display timestamp arrives independently.
- **Honest retirement of superseded frames:** Whenever a newer completed frame replaces an unpresented `ReadyLatest` slot, the replaced slot immediately retires with `was_superseded = true` so `VK_KHR_present_wait` / `VK_EXT_swapchain_maintenance1` fences never deadlock.
- **Generation-tagged resize safety:** `resize()` increments `generation`, retires stale ready frames, and causes the presenter to discard size-mismatched frames.
- **Bounded teardown & occlusion resilience:** Every present step wraps an `@autoreleasepool`, handles `nil` drawables (`allowsNextDrawableTimeout = YES`), and enforces finite drain timeouts.
- **Synchronization.** A short mutex and condition variable support a non-blocking steady-state producer. Uncapped `IMMEDIATE` uses `displaySyncEnabled = NO`. The native VSync-aligned `async-mailbox` mode uses `YES`. The Vulkan `IMMEDIATE` patches do not advertise `MAILBOX`.
- **Display evidence.** `MTLDrawable.presentedTime == 0.0` records `was_dropped = true` and `presented_time_ns = 0`. Superseded work has its own flag and no display timestamp. Positive timestamps in windowed immediate mode can reflect compositor latches faster than physical refresh.

### 2. Closed-Loop Pre-Input Pacer (`hwsi_pacer`)
- Direct FIFO remains caller-owned. The asynchronous presenter leaves `VK_PRESENT_MODE_FIFO_KHR` untouched. Applications can explicitly opt into pacing before input via `hwsi_pacer_wait_before_input()` or a `VK_AMD_anti_lag` input marker without changing FIFO ordering.
- Feedback signal: `observed_block_ms = max(acquire_wait_ms, submit_block_ms)` (crucial on MoltenVK where lazy `nextDrawable()` surfaces inside `vkQueueSubmit`!).
- Default servo parameters: target `2.00 ms`, increase threshold `2.25 ms`, low guard `1.20 ms`, max step up `1.50 ms`, hard cap `15.00 ms`.
- Interruptible wait: uses cancellation-aware wait / precision `mach_wait_until()` (macOS) or `clock_nanosleep()` (Linux) and reports actual `last_wake_overshoot_ns`.
- Call `hwsi_pacer_reset()` on resize, mode change, focus regain, or a dropped-frame spike. Reset and successful reconfiguration interrupt active waits without letting them overwrite new timing state.
- The layer tracks feedback per swapchain. Device-wide input markers use one successful target from the latest present batch, preferring FIFO. Submit and pipeline timings follow the most recent successful acquire or the sole live swapchain.
- Acquire pacing requires both `HEDGEHOGWSI_LAYER_ACQUIRE_PACING=1` and enabled layer pacing. Only infinite-timeout acquires are eligible.

### 3. Capture-Scoped Mouse Input & QoS (`hwsi_input`)
- The first capture requesting coalescing suppression saves the process setting and calls `[NSEvent setMouseCoalescingEnabled:NO]`. The last such capture restores it on uncapture or destruction. Call `hwsi_input_set_capture(input, false)` on focus loss.
- `hwsi_input_read_cgevent_delta()` reads integer `CGEvent` deltas (`kCGMouseEventDeltaX/Y`) from the app's own `NSEvent` without applying the display backing scale. It needs no `CGEventTap`, Accessibility or Input Monitoring permissions. Disabling event coalescing does not guarantee a bypass of OS pointer acceleration.
- For hardware HID deltas that bypass OS pointer acceleration, opt into `HWSI_MOUSE_MODE_GCMOUSE`. `GCMouse` shares one serial dispatcher across inputs, checks each capture generation and guards against repeated scroll-wheel callback drops (SDL issue #15286).
- `NSActivityLatencyCritical` is exposed only as a focus-scoped token so App Nap functions normally when backgrounded.
