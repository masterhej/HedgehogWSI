# HedgehogWSI Upstream Contribution Roadmap

HedgehogWSI follows an **upstream-first hybrid strategy** so unmodified, direct-linked, hardened, and App-Sandboxed macOS applications all benefit when their bundled drivers and libraries update.

---

## 1. KhronosGroup / MoltenVK (`upstream/moltenvk/`)

Pinned base verified locally: `KhronosGroup/MoltenVK` `main` @ `5189f8d` (post-`v1.4.2`).

### Patch Series
1. **`0001-mvk-preserve-dropped-presentedTime-zero.patch`**
   - Aligns MoltenVK's `MTLDrawable.presentedTime` handler (`MVKImage.mm`) with Apple Metal documentation: when `presentedTime == 0.0`, records the presentation as dropped instead of substituting a synthetic CPU timestamp, preserving honest `VK_GOOGLE_display_timing` / `VK_EXT_present_timing` provenance while still advancing `present_id` progress cleanly so `vkWaitForPresentKHR` never stalls.
2. **`0002-mvk-add-decoupled-async-presenter-for-immediate-and-mailbox.patch`**
   - Ties directly into open upstream issue **KhronosGroup/MoltenVK #2815**.
   - Adds opt-in configuration parameter `decoupledPresentation` (`MVK_CONFIG_DECOUPLED_PRESENTATION=1`, default `false` so existing behavior is 100% preserved).
   - When enabled on `VK_PRESENT_MODE_IMMEDIATE_KHR` (and exposes `VK_PRESENT_MODE_MAILBOX_KHR` cleanly with `displaySyncEnabled = YES`):
     - Allocates private intermediate swapchain `MTLTexture`s (`MTLStorageModePrivate`, decoupled from the 2–3 `CAMetalLayer` drawables).
     - Runs a dedicated `QOS_CLASS_USER_INTERACTIVE` presenter worker with an independent `MTLCommandQueue`.
     - Calls `[CAMetalLayer nextDrawable]` *before* claiming the latest completed swapchain image, executes a `framebufferOnly = YES` fullscreen-triangle presentation pass (supporting BGRA8/sRGB/RGBA16F), and retires superseded frames immediately so `VK_EXT_swapchain_maintenance1` present fences and `VK_KHR_present_wait` never deadlock.
     - Leaves `VK_PRESENT_MODE_FIFO_KHR` byte-for-byte untouched.

---

## 2. libsdl-org / SDL3 (`upstream/sdl3/`)

Pinned base verified locally: `libsdl-org/SDL` `main` @ `9a8de4a` (SDL 3.6-dev, which already merged opt-in `SDL_HINT_MAC_USE_GCMOUSE` and worked around macOS GCMouse scroll-wheel drops in SDL #15286).

### Patch Series
1. **`0001-cocoa-add-capture-scoped-mouse-coalescing-control.patch`**
   - Adds `SDL_HINT_MAC_MOUSE_COALESCING` (default preserve OS behavior; `"0"` disables `[NSEvent setMouseCoalescingEnabled:NO]` *strictly while relative mouse mode is active*, saving and restoring the prior app state on exit/focus loss).
2. **`0002-cocoa-support-cgevent-unaccelerated-relative-deltas.patch`**
   - Adds opt-in `SDL_HINT_MAC_RELATIVE_MOUSE_CGEVENT_DELTAS` reading integer `kCGMouseEventDeltaX/Y` directly from SDL's owned `NSEvent` in `SDL_cocoamouse.m` (zero `CGEventTap`, zero Input Monitoring permission prompts).
3. **`0003-macos-add-opt-in-interactive-qos-hint.patch`**
   - Adds opt-in `SDL_HINT_MAC_THREAD_QOS_INTERACTIVE` so SDL-created high-priority threads request `QOS_CLASS_USER_INTERACTIVE` on Darwin without mutating arbitrary application threads.

---

## 3. Mesa 3D / KosmicKrisp (`upstream/kosmickrisp/`)

See [upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md](../upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md) for the concrete design targeting `src/vulkan/wsi/wsi_common_metal.c` (Mesa 27.0-devel Metal 4 driver), which already allocates intermediate swapchain textures and therefore only needs physical `nextDrawable` acquisition decoupled from logical image availability onto an independent Metal presentation queue.
