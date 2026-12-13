# HedgehogWSI Upstream Contribution Roadmap

HedgehogWSI follows an **upstream-first hybrid strategy** so unmodified, direct-linked, hardened, and App-Sandboxed macOS applications all benefit when their bundled drivers and libraries update.

---

## 1. KhronosGroup / MoltenVK (`upstream/moltenvk/`)

Pinned base verified locally: `KhronosGroup/MoltenVK` `main` @ `5189f8d` (post-`v1.4.2`).

### Upstream Draft PRs
1. **[KhronosGroup/MoltenVK#2960](https://github.com/KhronosGroup/MoltenVK/pull/2960)** (`0001-mvk-preserve-dropped-presentedTime-zero.patch`)
   - Fixes the `addPresentedHandler:` use-after-free window during swapchain image detachment, balances `endPresentation()` on nil drawables, and guards `MTLDrawable.presentedTime == 0.0` so dropped frames skip synthetic `VK_GOOGLE_display_timing` samples while preserving `mvkGetRuntimeNanoseconds()` fallback for headless swapchains and iOS Simulator.
2. **[KhronosGroup/MoltenVK#2961](https://github.com/KhronosGroup/MoltenVK/pull/2961)** (`0002-mvk-add-decoupled-async-presenter-for-immediate.patch`, stacked on `#2960`)
   - Ties directly into open upstream issue **KhronosGroup/MoltenVK #2815**.
   - Adds opt-in configuration parameter `decoupledPresentation` (`MVK_CONFIG_DECOUPLED_PRESENTATION=1`, default `false`, documented in `Docs/MoltenVK_Configuration_Parameters.md`).
   - Strictly scoped to fixed on-screen native macOS `VK_PRESENT_MODE_IMMEDIATE_KHR` swapchains (`VK_PRESENT_MODE_FIFO_KHR`, headless, mixed-mode, non-macOS, and single-queue semaphore swapchains remain untouched; `MAILBOX` is not advertised):
     - Allocates private intermediate swapchain `MTLTexture`s (`MTLStorageModePrivate`, decoupled from the 2-3 `CAMetalLayer` drawables) with legal `VK_ERROR_OUT_OF_DEVICE_MEMORY` on failure.
     - Uses a device-cached shared `MTLCommandQueue`, `MTLLibrary`, and per-format `MTLRenderPipelineState` with teardown drain in `~MVKDevice()`.
     - Calls `[CAMetalLayer nextDrawable]` *before* claiming the latest completed swapchain image on a serial `QOS_CLASS_USER_INTERACTIVE` GCD queue, wraps background layer mutations in `CATransaction`, renders a normalized-UV fullscreen triangle into `framebufferOnly = YES` drawables (BGRA8/sRGB/RGBA16F), and retires present fences and `present_id` / `present_id2` strictly in submission order.
   - Passed multi-model adversarial audit, live Apple M4 torture (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`, 0 errors), and Khronos CI builds (`Xcode - macos`, `Xcode - ios`, `Xcode - macos-privateapi`, `Cmake - Debug`, `Cmake - Release`).

---

## 2. Mesa 3D / KosmicKrisp (`upstream/kosmickrisp/`)

Pinned base verified locally: `mesa/mesa` `main` @ `cad5ef5553` (`Mesa 27.0.0-devel`). See [upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md](../upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md) and [upstream/kosmickrisp/README.md](../upstream/kosmickrisp/README.md).

### 3-Commit Bisectable Patch Series (Ready for `gitlab.freedesktop.org` MR)
1. **`0001-vulkan-wsi-add-optional-present-ready-timeline-and-metal-hooks.patch`**
   - Minimal `wsi_common` extension adding optional Metal object callbacks, `finish_create` hook, and ordered `present_ready_timeline` signaling (`VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`, `p_atomic_inc_return`, duplicate timeline dedup). Zero behavioral change when unset.
2. **`0002-wsi-metal-add-opt-in-decoupled-async-presenter-for-immediate.patch`**
   - Opt-in `MESA_VK_WSI_METAL_DECOUPLED=true` (`DEBUG_GET_ONCE_BOOL_OPTION`, default `false`, documented in `docs/envvars.rst`) asynchronous latest-completed-frame Metal 3 presenter for `VK_PRESENT_MODE_IMMEDIATE_KHR`. Keeps legacy `maxImageCount = 3` FIFO parity while advertising up to 8 images via `VK_KHR_surface_maintenance1` for `IMMEDIATE`, with strict in-order `present_wait`/`present_wait2`, reversible `oldSwapchain` pause/resume/retire, and full callback drain on destroy.
3. **`0003-kk-wsi-wire-metal-object-hooks-for-decoupled-presentation.patch`**
   - Wires KosmicKrisp's `id<MTLDevice>`, `id<MTLTexture>`, and `id<MTLSharedEvent>` callbacks into `wsi_device`.

All three commits carry `Signed-off-by:` and literal `Generated-by: LLM` trailers per Mesa's `docs/submittingpatches.rst`, passed multi-model audit and live Apple M4 torture + benchmark verification (`1,317.8 FPS` / `863.8` 1% low vs. `120.0 FPS` / `105.0` 1% low), and are ready for human-authored MR submission on `gitlab.freedesktop.org` once authenticated there.

---

## 3. libsdl-org / SDL3 (`upstream/sdl3/`)

Pinned base verified locally: `libsdl-org/SDL` `main` @ `9a8de4a` (SDL 3.6-dev, which already merged opt-in `SDL_HINT_MAC_USE_GCMOUSE` and worked around macOS GCMouse scroll-wheel drops in SDL #15286).

> **Upstream policy status:** `libsdl-org/SDL` explicitly prohibits LLM-generated pull requests (`PULL_REQUEST_TEMPLATE.md`). In compliance with SDL's policy, these patches are not submitted upstream and are maintained here as DCO-signed patches for local or custom SDL3 builds.

### Patch Series
1. **`0001-cocoa-add-capture-scoped-mouse-coalescing-control.patch`**
   - Adds `SDL_HINT_MAC_MOUSE_COALESCING` (default preserve OS behavior; `"0"` disables `[NSEvent setMouseCoalescingEnabled:NO]` *strictly while relative mouse mode is active*, saving and restoring the prior app state on exit/focus loss).
2. **`0002-cocoa-support-cgevent-unaccelerated-relative-deltas.patch`**
   - Adds opt-in `SDL_HINT_MAC_RELATIVE_MOUSE_CGEVENT_DELTAS` reading integer `kCGMouseEventDeltaX/Y` directly from SDL's owned `NSEvent` in `SDL_cocoamouse.m` (zero `CGEventTap`, zero Input Monitoring permission prompts).
3. **`0003-macos-add-opt-in-interactive-qos-hint.patch`**
   - Adds opt-in `SDL_HINT_MAC_THREAD_QOS_INTERACTIVE` so SDL-created high-priority threads request `QOS_CLASS_USER_INTERACTIVE` on Darwin without mutating arbitrary application threads.
