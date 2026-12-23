# MoltenVK presentation patches

These patches target [MoltenVK 5189f8d](https://github.com/KhronosGroup/MoltenVK/commit/5189f8de86ec365860f63bf1da736815cfaea5cd)
after v1.4.2. Apply them in numeric order. Neither patch depends on HedgehogWSI.

Upstream Draft PRs submitted to `KhronosGroup/MoltenVK`:
- Patch 1: [KhronosGroup/MoltenVK#2960](https://github.com/KhronosGroup/MoltenVK/pull/2960) (`0001-mvk-preserve-dropped-presentedTime-zero.patch`)
- Patch 2: [KhronosGroup/MoltenVK#2961](https://github.com/KhronosGroup/MoltenVK/pull/2961) (`0002-mvk-add-decoupled-async-presenter-for-immediate.patch`, stacked on `#2960`)

[MoltenVK issue #2815](https://github.com/KhronosGroup/MoltenVK/issues/2815)
describes how lazy drawable acquisition can move a Core Animation wait into
`vkQueueSubmit`. Patch 2 tests a macOS `VK_PRESENT_MODE_IMMEDIATE_KHR` solution
for applications that can discard older frames. It does not address the iOS case
in that report.

## Build and run

Use an ephemeral `macos-external-arm64` buildlab workspace with
`--compiler-cache off`, Xcode selected, Git and network access. From the
repository root, run

```sh
./upstream/moltenvk/build_moltenvk_macos.sh [--arch arm64|x86_64|universal] [--deployment-target 13.0]
```

The script clones upstream into a fresh directory under `.cache/`, checks out
the pin, applies both patches, and builds via full Xcode when active or Command
Line Tools CMake + Ninja otherwise. It supports thin `arm64`, thin `x86_64`, or
`universal` (`arm64 + x86_64`) builds, normalizes the install name to
`@rpath/libMoltenVK.dylib`, ad-hoc signs the dylib, verifies architectures and
metadata (`lipo`/`otool`/`vtool`/`codesign`), and writes
`out/moltenvk-build/build_info.json`. To clone from an existing full Git
checkout, set `MOLTENVK_SOURCE` to its path. The source checkout stays
unchanged. The build directory remains for inspection.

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

1. **Display feedback and UAF fix.** Metal's `presentedTime == 0.0` indicates a
   dropped drawable. Patch 1 fixes the `addPresentedHandler:` use-after-free
   window when swapchain images are torn down and skips the
   `VK_GOOGLE_display_timing` sample and frame interval when no display time
   exists. Present fences and `present_id` progress remain independent of
   display callbacks. A successful `vkWaitForPresentKHR` alone does not
   establish that a particular frame reached the screen.
2. **Asynchronous latest-completed-frame presenter.** Patch 2 appends
   `VkBool32 decoupledPresentation` to `MVKConfiguration` with default false,
   preserves all existing field offsets, documents the option in
   `Docs/MoltenVK_Configuration_Parameters.md`, bumps the private API version,
   and accounts for the extra tail padding in the size assertion. The standard
   member table supplies the environment and layer settings. Private API clients
   should continue using size negotiation.

| macOS windowed mode with the option enabled | Presentation path |
| --- | --- |
| Fixed `IMMEDIATE` | Private images, display sync disabled, async presenter |
| `FIFO` or a chain allowing `FIFO` transitions | Existing direct path (byte-for-byte untouched) |

Headless surfaces retain direct handling. The option is disabled outside native
macOS. `VK_PRESENT_MODE_MAILBOX_KHR` is not advertised (strictly `IMMEDIATE` and
`FIFO`, preserving default surface capability queries).

After the render queue's semaphore waits complete, a newer completed image
replaces any pending image. The superseded image becomes reusable and its
present fence and `present_id` / `present_id2` retire strictly in submission
order without a timing entry. A serial `QOS_CLASS_USER_INTERACTIVE` dispatch
queue associated with the `CAMetalLayer` calls `nextDrawable` outside the mutex
**before** claiming the freshest completion. A device-cached independent Metal
command queue and render pipeline draws a fullscreen triangle into a matching
`framebufferOnly` drawable (avoiding per-swapchain queue creation and pipeline
compilation on rapid resizes). Normalized nearest sampling lets Metal decode
sRGB on read and encode it on store. The queue uses the device's residency set
when available, and layer property mutations are wrapped in `CATransaction`.
MoltenVK also tracks the private textures for residency and live resource checks.

The copy's completion handler releases its source for reuse and schedules
another step if an image is ready. Shutdown closes the old presenter's queue to
new steps without joining a thread or waiting for Metal. A step that returns
from `nextDrawable` after shutdown discards its drawable. If the step already
passed its final stop check, it can finish committing before the serial queue
configures the replacement. Neither presentation nor commit holds the presenter
mutex.

Drawable timeouts stay enabled across consecutive decoupled owners. The
original setting is restored after the final step on destruction or return
to direct presentation. An outstanding copy retains its source and Metal
residency set across device teardown. A utility queue handles final presenter
destruction and residency removal outside Metal completion callbacks.

## Limits and verification

- The pin allows three swapchain images. The presenter allocates all three
  private offscreen images up front, sets `CAMetalLayer.maximumDrawableCount = 2`
  only while decoupled `IMMEDIATE` presentation is active (keeping stock FIFO
  and non-decoupled layer counts untouched), and permits one copy in flight. Memory allocation
  failures surface legal `VK_ERROR_OUT_OF_DEVICE_MEMORY` instead of silently
  falling back. Acquisition can still block when all images are busy. Finite
  acquisition timeouts are capped at `INT64_MAX / 2` nanoseconds while
  `UINT64_MAX` still means an infinite wait. The presenter allocates any
  required event command buffer before pairing `deferSignal()` with
  `encodeDeferredSignal()`. Emulated semaphores use a nil buffer. An allocation
  failure returns the image to the pool and leaves the semaphore and fence
  untouched.
- Replacing `oldSwapchain` retires frames still pending in its decoupled queue
  without displaying them. Present fences signal and `present_id` advances in
  order. Nil drawables and size or format mismatches also retire without timing
  samples. A step that passed its final stop check can still present. A stalled
  GPU can delay cleanup indefinitely.
- Switching back to direct presentation preserves FIFO acquisition and lazy
  drawable lookup. If the old presenter is still busy, each direct drawable
  lookup can wait up to one second for the queued configuration. A timeout follows
  MoltenVK's existing nil-drawable retry and error path. Shutdown and swapchain
  creation never wait for this handoff.
- **Verified on live Apple M4 hardware (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`):**
  - `tools/m4_wsi_torture.cpp`: 100% PASS with 0 Metal API/shader errors and 0
    `[mvk-warn]` / `[mvk-error]` messages across both `MTLEvent` (`style=1`) and
    `SingleQueue` (`style=0`, Rosetta 2 / CrossOver default) covering
    capability/mode queries, `VK_EXT_swapchain_maintenance1` compatibility,
    48-resize rapid swapchain recreation storm (192 frames), 6
    `IMMEDIATE <-> FIFO` mode switch cycles, 120-frame mutable `B8G8R8A8_SRGB` +
    finite `UINT64_MAX-1` acquire timeout + `present_id2`/`present_wait2` +
    present fences, 40-frame 10-bit `VK_FORMAT_A2B10G10R10_UNORM_PACK32`, and 6
    full swapchain teardown lifecycles.
  - `hedgehogwsi-bench` 720p windowed: `872.4 FPS` (`620.9` 1% low, `0.028 ms`
    submit) with `MVK_CONFIG_DECOUPLED_PRESENTATION=1` vs. `120.0 FPS`
    (`6.507 ms` submit) with `0`, and `120.0 FPS` (`6.490 ms` submit) in `FIFO`.
  - CodeWeavers CrossOver 26.3.0 (Rosetta 2, zero edits to `CrossOver.app`; see
    `tools/crossover/README.md`): Native Windows Vulkan jumped from `119.5 FPS`
    to `5,913.7 FPS` (`SingleQueue`) / `7,883.0 FPS` (`MTLEvent`), and D3D11 via
    `DXVK-macOS` jumped from `119.0 FPS` to `3,380.4 FPS` while `FIFO` stayed at
    `119.3–119.8 FPS`.
