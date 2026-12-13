# HedgehogWSI Architecture

## Core Thesis

Three distinct mechanisms drive competitive macOS frame pacing and input responsiveness on Apple Silicon. Keeping them separated — and putting each in the right architectural layer — is the difference between a rock-solid developer ecosystem and a brittle driver hack:

| Mechanism | Where It Belongs | Why |
|---|---|---|
| **Asynchronous latest-completed-frame presentation** (decoupling `CAMetalLayer.nextDrawable` via private intermediate textures + dedicated `USER_INTERACTIVE` queue) | **Inside the Vulkan ICD** (`MoltenVK` / `Mesa KosmicKrisp`) and in **`libhedgehog` (`hwsi_presenter.h`)** for native Metal apps | Avoids Vulkan `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` proxy rewriting, binary semaphore host-signaling hacks, and Hardened Runtime / direct-linkage loader bypasses |
| **Closed-loop pre-input VSync JIT pacing** (shifting residual acquire/submit wait *before* input sampling) | **Explicit pre-input call** via `libhedgehog` (`hwsi_pacer.h`) or `VK_AMD_anti_lag` / `VK_NV_low_latency2` markers in `VK_LAYER_HEDGEHOG_macos_latency` | Only reduces click-to-photon when sleep runs *before* input polling; sleeping blindly inside `vkAcquireNextImageKHR` worsens latency for input-first games |
| **Raw unaccelerated mouse deltas & scoped real-time QoS** | **SDL3 upstream** + **`libhedgehog` (`hwsi_input.h`)** | Vulkan has no input API; `setMouseCoalescingEnabled` and `NSActivityLatencyCritical` must be capture/focus-scoped by the app or windowing layer |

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
- **No recycling while presenting:** A slot transitions `Free → Acquired → Submitted → ReadyLatest → Presenting → Free` and is never returned to `acquireSlot()` until its presentation blit finishes.
- **Honest retirement of superseded frames:** Whenever a newer completed frame replaces an unpresented `ReadyLatest` slot, the replaced slot immediately retires with `was_superseded = true` so `VK_KHR_present_wait` / `VK_EXT_swapchain_maintenance1` fences never deadlock.
- **Generation-tagged resize safety:** `resize()` increments `generation`, retires stale ready frames, and causes the presenter to discard size-mismatched frames.
- **Bounded teardown & occlusion resilience:** Every present step wraps an `@autoreleasepool`, handles `nil` drawables (`allowsNextDrawableTimeout = YES`), and enforces finite drain timeouts.
- **Exact terminology:** Uses a short mutex + condition variable (non-blocking steady-state producer, not formally wait-free). Uncapped `displaySyncEnabled = NO` is explicitly distinguished from VSync-aligned Vulkan `MAILBOX` (`displaySyncEnabled = YES`).
- **Accurate display timestamps:** When `MTLDrawable.presentedTime == 0.0`, the frame is recorded as `was_dropped = true` (`presented_time_ns = 0`) rather than fabricating a fake steady-clock timestamp.

### 2. Closed-Loop Pre-Input Pacer (`hwsi_pacer`)
- Feedback signal: `observed_block_ms = max(acquire_wait_ms, submit_block_ms)` (crucial on MoltenVK where lazy `nextDrawable()` surfaces inside `vkQueueSubmit`!).
- Default servo parameters: target `2.00 ms`, increase threshold `2.25 ms`, low guard `1.20 ms`, max step up `1.50 ms`, hard cap `15.00 ms`.
- Interruptible wait: uses cancellation-aware wait / precision `mach_wait_until()` (macOS) or `clock_nanosleep()` (Linux) and reports actual `last_wake_overshoot_ns`.
- Resets immediately on resize, mode change, focus regain, or dropped-frame spike.

### 3. Capture-Scoped Raw Input & Scoped QoS (`hwsi_input`)
- `[NSEvent setMouseCoalescingEnabled:NO]` is applied **only** while captured; the prior value is saved and restored on uncapture, focus loss, or `hwsi_input_destroy()`.
- `CGEvent` integer deltas (`kCGMouseEventDeltaX/Y`) are read from the app's own `NSEvent` without any `CGEventTap` (zero Accessibility / Input Monitoring permission prompts).
- Opt-in `GCMouse` uses a coherent capture-generation gate and guards against macOS repeated scroll-wheel callback drops (SDL issue #15286).
- `NSActivityLatencyCritical` is exposed only as a focus-scoped token so App Nap functions normally when backgrounded.
