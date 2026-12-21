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

---

## 4. dttdrv / Mullion (`upstream/mullion/`)

Pinned base verified locally: `dttdrv/mullion` `main` @ `4d35122a43558b886f0f1cd1afcaf8e724bad662` (Direct3D 10/11/12 on Apple Silicon Metal 3 & Metal 4). See [upstream/mullion/README.md](../upstream/mullion/README.md).

> **License & Upstream Policy:** Mullion is LGPL-2.1-or-later while HedgehogWSI is MIT. No LGPL Mullion source code, patches, or DLLs are bundled in HedgehogWSI; the 5-PR stack is maintained cleanly inside a separate Mullion checkout for human RFC discussion and upstream PR submission per Mullion's `CONTRIBUTING.md`. The archived `upstream/dxmt/patches/head/` patch is superseded by this Mullion stack, while `upstream/dxmt/patches/v0.72/` remains frozen for CrossOver 26.3 compatibility.

### 5-PR Stacked Series (Zero `winemetal` or Metal Shader Changes)
1. **PR 1: Presenter target extraction & D3D12 drawable profiling** (`Presenter::encodeCommandsToTarget<CommandBuffer>()` + `diag::profile` `"drawable"` spans + `d3d12_drawable_profile` test + break patch).
2. **PR 2: Shared `AsyncPresentRing` & `AsyncPresenter` + D3D10/11 wiring** (opt-in `dxgi.asyncPresent = False` / `MULLION_ASYNC_PRESENT=1`, strictly `SyncInterval == 0`, verified `119.64 -> 6,327.96 FPS` / **52.9x** on Apple M4 with `632/632` verified pixel serials + `100,901` host checks + break patch).
3. **PR 3: D3D12 Metal 3 & Metal 4 async presentation** (Metal 4 global residency registration, ordered `MTL4CommandQueue::signalEvent` under `mutex_commit_`, `ResizeBuffers1` multi-queue, MetalFX scaling, preserved `kPresentLatency = 3` semaphore release; verified on Apple M4: `win_d3d12_bench` Metal 4 `118.96 -> 2,608.42 FPS` **21.9x** / waitable `2,698.57 FPS`, Metal 3 `119.73 -> 2,580.09 FPS` **21.6x**; `d3d12_perf_probe present` Metal 4 `8.321 -> 0.257 ms` **32.4x** & Metal 3 `8.361 -> 0.252 ms` **33.2x**).
4. **PR 4: NVIDIA Reflex 64-frame latency telemetry** (pure C++20 `ReflexState` core + plain POD/COM `IMTLReflexDevice` cross-DLL bridge with zero `libmullion` link in `nvapi64.dll`, real Metal 3/4 & D3D11 GPU completion timestamps via ordered feedback settlement, Frame Generation out-of-band queue isolation, host + Wine D3D11/D3D12 tests + break patch).
5. **PR 5: Opt-in NVIDIA Reflex pre-input sleep pacing** (`dxgi.reflexPacing = False` / `MULLION_REFLEX_PACING=1`, 4-regime control law + wait-credit deduction + Frame Generation bypass + `CreateWaitableTimerExW(HIGH_RESOLUTION)` coarse wait + QPC spin tail strictly outside all locks; verified on Apple M4 at `8.333 ms` median with `0-1 us` median error across D3D11, D3D12 Metal 4, and D3D12 Metal 3).
