# Mesa KosmicKrisp decoupled Metal WSI patch

This patch targets upstream Mesa [cad5ef5553](https://gitlab.freedesktop.org/mesa/mesa/-/commit/cad5ef5553b83009f6e5c805011b653bd72a46db) (`Mesa 27.0.0-devel`) and has **zero dependency on HedgehogWSI**.

See [RFC_DECOUPLED_METAL_WSI.md](RFC_DECOUPLED_METAL_WSI.md) for the design rationale and [benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md](../../benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md) for full Apple M4 hardware verification (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`, `hedgehogwsi-bench`, `vkQuake + LibreQuake`, and `SaschaWillems/Vulkan`).

## Build and run (macOS 26+ / Metal 4 SDK on Apple Silicon)

Prerequisites (Homebrew): `llvm`, `libclc`, `spirv-llvm-translator`, `spirv-tools`, `bison`, `ninja`, `pkg-config`, and Python 3. From the repository root:

```sh
./upstream/kosmickrisp/build_kosmickrisp_macos.sh
```

The script clones Mesa into a fresh directory under `.cache/`, checks out the pinned commit `cad5ef5553b83009f6e5c805011b653bd72a46db`, applies [patches/0001-wsi-metal-add-opt-in-decoupled-async-presenter-for-kosmickrisp.patch](patches/0001-wsi-metal-add-opt-in-decoupled-async-presenter-for-kosmickrisp.patch) (`--whitespace=error-all`), builds a Release arm64 `libvulkan_kosmickrisp.dylib`, verifies the arm64 architecture via `lipo`, and writes a self-contained ICD manifest at `out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json`.

Launch any Vulkan loader application (SDL3, GLFW, or direct `VK_EXT_metal_surface`) with:

```sh
VK_DRIVER_FILES="$PWD/out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json" \
MESA_VK_WSI_METAL_DECOUPLED=1 \
./your-vulkan-app
```

Omit `MESA_VK_WSI_METAL_DECOUPLED` or set it to `0` for 100% stock Mesa KosmicKrisp behavior.

## What changes

1. **Opt-in env gate (`MESA_VK_WSI_METAL_DECOUPLED=1`, default OFF):**
   - When disabled, capabilities (`minImageCount = 3, maxImageCount = 3`), present modes (`IMMEDIATE`, `FIFO`), `WSI_SWAPCHAIN_IMAGE_BLIT`, acquire, present, and destroy are identical to stock Mesa.
   - When enabled on a hardware Metal driver implementing the three optional callbacks (`get_mtl_device`, `get_image_mtl_texture`, `get_semaphore_mtl_shared_event`), exposes `IMMEDIATE`, `MAILBOX`, and `FIFO` with `maxImageCount = 8` while unconditionally clamping `CAMetalLayer.maximumDrawableCount` to `CLAMP(image_count, 2u, 3u)`.
   - `VK_PRESENT_MODE_FIFO_KHR` and software WSI (`wsi->sw`) remain strictly on the stock Mesa path.
2. **Zero-blit GPU handoff (`wsi_common.c` + `kk_wsi.c`):**
   - Decoupled swapchains allocate 5–8 private intermediate `VkImage`s (`WSI_SWAPCHAIN_NO_BLIT`) with `VK_IMAGE_USAGE_TRANSFER_SRC_BIT` (ensuring `MTLTextureUsageShaderRead` in KosmicKrisp) and skip per-acquire drawable binding and WSI blit command buffer recording.
   - `wsi_common_queue_present()` appends a monotonic `present_ready_timeline` semaphore signal (`VK_PIPELINE_STAGE_2_TRANSFER_BIT`) onto the existing `vkQueueSubmit2` after all client `pWaitSemaphores`. Because KosmicKrisp backs timeline semaphores with `id<MTLSharedEvent>` (`struct kk_sync_timeline`), the Metal 4 render queue signals the event natively with zero extra command buffers.
3. **Asynchronous latest-completed-frame Metal 3 presenter (`wsi_common_metal_presenter.{h,m}`):**
   - `vkAcquireNextImageKHR` claims a `FREE` slot from the private ring without ever calling `[CAMetalLayer nextDrawable]`.
   - `MTLSharedEventListener` on a serial `QOS_CLASS_USER_INTERACTIVE` GCD queue promotes GPU-completed frames into the single `READY_LATEST` slot, superseding stale unclaimed frames immediately and advancing `VK_KHR_present_wait` / `VK_KHR_present_wait2`.
   - A dedicated `QOS_CLASS_USER_INTERACTIVE` presenter thread calls `[CAMetalLayer nextDrawable]` outside all locks **before** claiming the freshest `READY_LATEST` slot, waits on `render_event` via `[MTLCommandBuffer encodeWaitForEvent:value:]`, renders a 3-vertex fullscreen triangle (supporting both `MTLTextureType2D` and `MTLTextureType2DArray` slice 0, `opaque_composition`, `framebufferOnly = YES`, and on-demand per-pixel-format pipeline caching) on an independent Metal 3 `MTLCommandQueue`, and recycles the slot in `addCompletedHandler:`.
   - Recreating a swapchain retires `oldSwapchain`'s presenter thread before reconfiguring `CAMetalLayer`, and `vkDestroySwapchainKHR` drains callbacks safely with manual reference counting (`MesaWSIMetalState`).

## Apple M4 verification summary

- **Compiler warnings (AppleClang 21 / Clang 23, non-ARC `.m`):** `0` across all 10 touched files.
- **Metal validation (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`):** `6/6` modes PASS, `0` errors.
- **`hedgehogwsi-bench` 720p windowed (`IMMEDIATE`):** `120.01 → 1,414.07 FPS` (**11.78×**), `vkAcquireNextImageKHR` mean `8.102 ms → 0.155 µs` (**52,274×** drop).
- **`vkQuake 1.37.0 + LibreQuake` 720p `demo1` / 1080p fullscreen:** `120.0 → 945.6 FPS` (**7.88×**) / `120.0 → 748.8 FPS` (**6.24×**).
- **`SaschaWillems/Vulkan` (`deferred`, `instancing`, `shadowmapping`, `pbrtexture`):** `7.46×–23.21×` FPS and `5.73×–14.79×` 1% lows (`603–1,554 FPS` 1% lows).
