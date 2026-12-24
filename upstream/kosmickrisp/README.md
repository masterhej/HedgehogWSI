# Mesa KosmicKrisp decoupled Metal WSI patch series

This 3-commit bisectable patch series targets upstream Mesa [cad5ef5553](https://gitlab.freedesktop.org/mesa/mesa/-/commit/cad5ef5553b83009f6e5c805011b653bd72a46db) (`Mesa 27.0.0-devel`) and has **zero dependency on HedgehogWSI**.

See [RFC_DECOUPLED_METAL_WSI.md](RFC_DECOUPLED_METAL_WSI.md) for the design rationale and [benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md](../../benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md) for full Apple M4 4-way hardware verification (`hedgehogwsi-bench`, `vkQuake + LibreQuake`, and `SaschaWillems/Vulkan`).

## Patch series (apply in numeric order)

1. [patches/0001-vulkan-wsi-add-optional-present-ready-timeline-and-metal-hooks.patch](patches/0001-vulkan-wsi-add-optional-present-ready-timeline-and-metal-hooks.patch)
   - Adds optional Metal object callbacks on `wsi_device`, an optional `finish_create` swapchain hook, and an optional per-swapchain `present_ready_timeline` semaphore signaled in `wsi_common_queue_present()` (`VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`, atomic `p_atomic_inc_return` serial allocation, duplicate timeline deduplication, and ordered `QueueSubmit2` bypassing `copy_sync_payloads`).
   - Switches `wsi_common_metal.c` from `wsi_base_image_params` to `wsi_metal_image_params` for safe `container_of()` in `get_blit_type()`. Zero behavioral change on any platform until a backend opts in.
2. [patches/0002-wsi-metal-add-opt-in-decoupled-async-presenter-for-immediate.patch](patches/0002-wsi-metal-add-opt-in-decoupled-async-presenter-for-immediate.patch)
   - Adds `MESA_VK_WSI_METAL_DECOUPLED` (`DEBUG_GET_ONCE_BOOL_OPTION`, default `false`, documented in `docs/envvars.rst`) and the asynchronous latest-completed-frame Metal 3 presenter (`wsi_common_metal_presenter.{h,m}`) for `VK_PRESENT_MODE_IMMEDIATE_KHR` swapchains.
3. [patches/0003-kk-wsi-wire-metal-object-hooks-for-decoupled-presentation.patch](patches/0003-kk-wsi-wire-metal-object-hooks-for-decoupled-presentation.patch)
   - Wires `kk_get_mtl_device`, `kk_get_image_mtl_texture`, and `kk_get_semaphore_mtl_shared_event` (with null sync guard) on KosmicKrisp's `wsi_device`.

## Build and run (macOS 26+ / Metal 4 SDK on Apple Silicon)

Prerequisites (Homebrew): `llvm`, `libclc`, `spirv-llvm-translator`, `spirv-tools`, `bison`, `ninja`, `pkg-config`, and Python 3. From the repository root:

```sh
./upstream/kosmickrisp/build_kosmickrisp_macos.sh
```

The script clones Mesa into a fresh directory under `.cache/`, checks out the pinned commit `cad5ef5553b83009f6e5c805011b653bd72a46db`, applies all three patches in numeric order (`--whitespace=error-all`), builds a Release arm64 `libvulkan_kosmickrisp.dylib`, verifies the arm64 architecture via `lipo`, and writes a self-contained ICD manifest at `out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json`.

Launch any Vulkan loader application (SDL3, GLFW, or direct `VK_EXT_metal_surface`) with:

```sh
VK_DRIVER_FILES="$PWD/out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json" \
MESA_VK_WSI_METAL_DECOUPLED=true \
./your-vulkan-app
```

Omit `MESA_VK_WSI_METAL_DECOUPLED` or set it to `false` for 100% stock Mesa KosmicKrisp behavior.

## What changes

1. **Opt-in env gate (`MESA_VK_WSI_METAL_DECOUPLED=true`, default `false`):**
   - When disabled, capabilities (`minImageCount = 3, maxImageCount = 3`), present modes (`IMMEDIATE`, `FIFO`), `WSI_SWAPCHAIN_IMAGE_BLIT`, acquire, present, and destroy are identical to stock Mesa.
   - When enabled on a hardware Metal driver implementing the three optional callbacks (`get_mtl_device`, `get_image_mtl_texture`, `get_semaphore_mtl_shared_event`), legacy `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` preserves `maxImageCount = 3` for FIFO parity while `VK_KHR_surface_maintenance1` advertises up to `maxImageCount = 8` (bounded by the device working-set budget) specifically for `VK_PRESENT_MODE_IMMEDIATE_KHR`. Decoupled `IMMEDIATE` swapchains configure `CAMetalLayer.maximumDrawableCount = 2` for lower scanout queue depth while preserving 2–8 application images in the decoupled ring (honoring `minImageCount = 2` for engines that assert exact 2-image swapchains); stock FIFO layer counts remain untouched, and fallback requests exceeding 3 images on the stock path are rejected.
   - `VK_PRESENT_MODE_FIFO_KHR`, mixed-mode swapchains allowing `FIFO`, and software WSI (`wsi->sw`) remain strictly on the stock Mesa path. `VK_PRESENT_MODE_MAILBOX_KHR` is not advertised.
2. **Zero-blit GPU handoff (`wsi_common.c` + `kk_wsi.c`):**
   - Decoupled `IMMEDIATE` swapchains allocate 2 to 8 private intermediate `VkImage`s (`WSI_SWAPCHAIN_NO_BLIT`) with explicit `VK_IMAGE_USAGE_SAMPLED_BIT` (and linear-backed sRGB views when needed) and skip per-acquire drawable binding and WSI blit command buffer recording.
   - `wsi_common_queue_present()` appends a monotonic `present_ready_timeline` semaphore signal (`VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT`) onto the existing ordered `vkQueueSubmit2` after all client `pWaitSemaphores`. Because KosmicKrisp backs timeline semaphores with `id<MTLSharedEvent>` (`struct kk_sync_timeline`), the Metal 4 render queue signals the event natively with zero extra command buffers.
3. **Asynchronous latest-completed-frame Metal 3 presenter (`wsi_common_metal_presenter.{h,m}`):**
   - `vkAcquireNextImageKHR` claims a `FREE` slot from the private ring without ever calling `[CAMetalLayer nextDrawable]` (with clamped 3600s wait slices for large finite timeouts).
   - `MTLSharedEventListener` on a serial `QOS_CLASS_USER_INTERACTIVE` GCD queue promotes GPU-completed frames into the single `READY_LATEST` slot, superseding stale unclaimed frames immediately while retiring `VK_KHR_present_wait` / `VK_KHR_present_wait2` strictly in submission order without treating dropped `presentedTime == 0.0` as an error.
   - A dedicated `QOS_CLASS_USER_INTERACTIVE` presenter thread calls `[CAMetalLayer nextDrawable]` outside all locks **before** claiming the freshest `READY_LATEST` slot (with exponential backoff on nil drawables), waits on `render_event` via `[MTLCommandBuffer encodeWaitForEvent:value:]`, renders a 3-vertex fullscreen triangle (supporting both `MTLTextureType2D` and `MTLTextureType2DArray` slice 0, `opaque_composition`, `framebufferOnly = YES`, and on-demand per-pixel-format pipeline caching) on an independent Metal 3 `MTLCommandQueue`, and recycles the slot in `addCompletedHandler:`.
   - Recreating a swapchain uses reversible pause/resume/retire on `oldSwapchain`'s presenter before reconfiguring `CAMetalLayer`, and `vkDestroySwapchainKHR` drains in-flight renders, blits, and presented handler callbacks safely with manual reference counting (`MesaWSIMetalState`).

## Apple M4 verification summary (3-commit audited series)

- **Compiler warnings (AppleClang 21 / Clang 23, non-ARC `.m`):** `0` across all 11 touched Mesa files.
- **Standalone torture suite (`tools/m4_wsi_torture.cpp`, `MTL_DEBUG_LAYER=1`):**
  - `MESA_VK_WSI_METAL_DECOUPLED=true`: **ALL TORTURE TESTS PASSED** (`0` Metal API errors) across `caps_and_modes` (`min=3 max=3 mailbox=0`), `caps2_maint1` (`FIFO max=3, IMM max=8`), `rapid_resize_storm` (48 resizes / 192 frames), `mode_switch_cycle` (6 `IMMEDIATE <-> FIFO` transitions), `timeouts_srgb_and_wait` (120 frames `B8G8R8A8_SRGB` mutable + `present_id2`/`present_wait2` + present fences), and `repeated_teardown` (6 full lifecycles).
  - `MESA_VK_WSI_METAL_DECOUPLED=false`: **ALL TORTURE TESTS PASSED** (`0` Metal API errors, `FIFO max=3, IMM max=3`).
- **Metal GPU Shader Validation (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`):** `hedgehogwsi-bench` 720p windowed `DECOUPLED=true` passed 796 frames with `0` API or GPU shader validation errors. *(Under `MTL_SHADER_VALIDATION=1`, rapid 48-resize swapchain destruction hits a pre-existing upstream KosmicKrisp + Apple Metal 4 `MetalTools::HeapUsageTable::processHeapEntry` crash during `kk_queue_submit` identically with `DECOUPLED=false`.)*
- **`hedgehogwsi-bench` 720p windowed (`IMMEDIATE`, audited 3-commit build):** `120.0 FPS` (`105.0` 1% low, `8.131 ms` acquire) -> **`1,317.8 FPS`** (**`863.8 FPS`** 1% low, `0.163 ms` acquire, `0.008 ms` submit) (**10.98x FPS**, **8.23x 1% low**). `FIFO` stays untouched (`120.0 FPS` on both `true` and `false`).
- **Third-party Apple M4 workloads (prior full sweep in `benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md`):**
  - `vkQuake 1.37.0 + LibreQuake` 720p `demo1` / 1080p fullscreen: `120.0 -> 945.6 FPS` (**7.88x**) / `120.0 -> 748.8 FPS` (**6.24x**).
  - `SaschaWillems/Vulkan` (`deferred`, `instancing`, `shadowmapping`, `pbrtexture`): `7.46x-23.21x` FPS and `5.73x-14.79x` 1% lows (`603-1,554 FPS` 1% lows).
