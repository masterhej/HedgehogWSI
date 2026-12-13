# MoltenVK presentation patches

These patches target [MoltenVK 5189f8d](https://github.com/KhronosGroup/MoltenVK/commit/5189f8de86ec365860f63bf1da736815cfaea5cd)
after v1.4.2. Apply them in numeric order. Neither patch depends on HedgehogWSI.

[MoltenVK issue #2815](https://github.com/KhronosGroup/MoltenVK/issues/2815)
describes how lazy drawable acquisition can move a Core Animation wait into
`vkQueueSubmit`. Patch 2 tests a macOS solution for applications that can
discard older frames. It does not address the iOS case in that report.

## Build and run

Use an ephemeral `macos-external-arm64` buildlab workspace with
`--compiler-cache off`, Xcode selected, Git and network access. From the
repository root, run

```sh
./upstream/moltenvk/build_moltenvk_macos.sh
```

The script clones upstream into a fresh directory under `.cache/`, checks out
the pin, applies both patches and runs `./fetchDependencies --macos`. It builds
the Release macOS package for arm64 and verifies the dylib architecture.
To clone from an existing full Git checkout, set `MOLTENVK_SOURCE` to its path.
The source checkout stays unchanged. The build directory remains for inspection.

Keep `out/moltenvk-build/HedgehogMoltenVK_icd.json` beside
`out/moltenvk-build/libMoltenVK.dylib`. The upstream manifest resolves
`./libMoltenVK.dylib` relative to itself. Launch a Vulkan loader client with

```sh
VK_DRIVER_FILES="$PWD/out/moltenvk-build/HedgehogMoltenVK_icd.json" \
MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
./your-vulkan-app
```

The client must enable portability enumeration and select its present mode.
A client linked directly to MoltenVK must load the patched library itself.
Omit the configuration variable or set it to `0` for the direct path.

## What changes

1. **Display feedback.** Metal's `presentedTime == 0.0` indicates a dropped
   drawable. Patch 1 balances completion bookkeeping and skips the
   `VK_GOOGLE_display_timing` sample and frame interval when no display time
   exists. Present fences and `present_id` progress remain independent of
   display callbacks. A successful `vkWaitForPresentKHR` alone does not
   establish that a particular frame reached the screen.
2. **Asynchronous latest-completed-frame presenter.** Patch 2 appends
   `VkBool32 decoupledPresentation` to `MVKConfiguration` with default false.
   It preserves all existing field offsets, bumps the private API version
   and accounts for the extra tail padding in the size assertion. The
   standard member table supplies the environment and layer settings.
   Private API clients should continue using size negotiation.

| macOS windowed mode with the option enabled | Presentation path |
| --- | --- |
| Fixed `IMMEDIATE` | Private images, display sync disabled |
| Fixed `MAILBOX` | Newly advertised, private images, display sync enabled |
| `FIFO` or a chain allowing FIFO transitions | Existing direct path |

Headless surfaces retain direct handling. The option is disabled outside
native macOS. MAILBOX is compatible only with itself.

After the render queue's semaphore waits complete, a newer completed image
replaces any pending image. The superseded image becomes reusable and its
present fence and ID retire without a timing entry. A serial
`QOS_CLASS_USER_INTERACTIVE` dispatch queue associated with the
`CAMetalLayer` calls `nextDrawable` outside the mutex
**before** claiming the freshest completion. An independent Metal command
queue draws a fullscreen triangle into a matching `framebufferOnly` drawable.
Normalized nearest sampling lets Metal decode sRGB on read and encode it on
store. The queue uses the device's residency set when available. MoltenVK
also tracks the private textures for residency and live resource checks.

The copy's completion handler releases its source for reuse and schedules
another step if an image is ready. Shutdown closes the old presenter's
queue to new steps without joining a thread or waiting for Metal. A step
that returns from `nextDrawable` after shutdown discards its drawable.
If the step already passed its final stop check, it can finish committing
before the serial queue configures the replacement. Neither presentation
nor commit holds the presenter mutex.

Drawable timeouts stay enabled across consecutive decoupled owners. The
original setting is restored after the final step on destruction or return
to direct presentation. An outstanding copy retains its source and Metal
residency set across device teardown. A utility queue handles final presenter
destruction and residency removal outside Metal completion callbacks.

## Limits and verification

- The pin allows three swapchain images. The presenter requests all three,
  allocates them up front and permits one copy in flight. This costs memory,
  a render pass and pipeline compilation at creation. Acquisition can still
  block when all images are busy. Finite acquisition timeouts are capped at
  `INT64_MAX / 2` nanoseconds. `UINT64_MAX` still means an infinite wait.
  The presenter allocates any required event command buffer before pairing
  `deferSignal()` with `encodeDeferredSignal()`. Emulated semaphores use a
  nil buffer. An allocation failure returns the image to the pool and leaves
  the semaphore and fence untouched.
  No throughput or latency gain is guaranteed.
- Replacing `oldSwapchain` retires frames still pending in its decoupled
  queue without displaying them. Present fences signal and `present_id`
  advances. Nil drawables and size or format mismatches also retire without
  timing samples. A step that passed its final stop check can still present.
  A stalled GPU can delay cleanup indefinitely.
- Switching back to direct presentation preserves FIFO acquisition and
  lazy drawable lookup. If the old presenter is still busy, each direct
  drawable lookup can wait up to one second for the queued configuration.
  A timeout follows MoltenVK's existing nil-drawable retry and error path.
  Shutdown and swapchain creation never wait for this handoff.
- On macOS, compare the default and opt-in mode lists and exercise FIFO,
  IMMEDIATE and MAILBOX under Metal validation. Check BGRA8, sRGB and RGBA16F,
  including an asymmetric sRGB gradient to check orientation and gamma.
  Exercise rapid resize, occlusion and same-size replacement with the
  original drawable timeout disabled. Check main-thread shutdown both
  during drawable acquisition and with a copy in flight and residency sets
  enabled. Alternate between MAILBOX, IMMEDIATE and FIFO on the same
  layer and check the original timeout after teardown. Exercise event,
  emulated and single-queue semaphores, including event buffer allocation
  failure. Saturate the producer and verify acquire timeouts, present
  fences, ID progress and the absence of fabricated display timestamps.
  Patch application and shell syntax checks alone do not verify Metal
  behavior or Vulkan conformance.
