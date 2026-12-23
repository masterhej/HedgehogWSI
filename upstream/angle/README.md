# HedgehogWSI Google ANGLE Metal Backend (`OpenGL ES 2.0 / 3.0` & `EGL` on macOS)

Opt-in **asynchronous latest-completed-frame Metal presenter** for Google ANGLE's
native macOS Metal backend (`WindowSurfaceMtl`), pinned to upstream `google/angle`
commit `dd43f14fc4a2c80a01bf622e8d41a5bdb0e09342`.

## Why Stock ANGLE Metal Stalls at 120 FPS

Even when an application calls `eglSwapInterval(display, 0)` (VSync OFF), stock
`WindowSurfaceMtl::obtainNextDrawable()` calls `[mMetalLayer nextDrawable]`
synchronously on the OpenGL ES render thread and attaches the drawable directly
to the render command buffer (`[cmdBuffer presentDrawable:drawable]`). Because
Core Animation limits `CAMetalLayer` to 3 drawables, uncapped OpenGL ES apps on
macOS lock to **120 FPS** (`~8.78 ms` median frame time) and stall waiting for
Core Animation drawable recycling.

## How the Patch Works (`ANGLE_METAL_ASYNC_PRESENT=1`)

Patch: [`patches/0001-angle-metal-add-opt-in-asynchronous-latest-frame-pre.patch`](patches/0001-angle-metal-add-opt-in-asynchronous-latest-frame-pre.patch)

- **100% opt-in (default OFF):** Disabled unless `ANGLE_METAL_ASYNC_PRESENT=1`
  (or `true`/`yes`/`on`) is set in the environment. When unset or `0`, or
  whenever `eglSwapInterval >= 1` (VSync ON), `WindowSurfaceMtl` executes the
  stock synchronous `CAMetalLayer` path untouched with zero extra threads or
  textures.
- **Working-set-budgeted private texture ring (`AsyncPresenterMtl`) + 2-drawable
  layer depth:** When enabled and `mSwapInterval == 0`, GL rendering targets a
  3–5 slot ring of private `MTLTexture`s sized to stay within
  `recommendedMaxWorkingSetSize / 32` (falling back cleanly to direct
  presentation if fewer than 3 slots fit; `MTLStorageModeShared` on
  unified-memory Apple Silicon so `glReadPixels` works natively without
  CPU-access validation errors, and `MTLStorageModeManaged` on discrete Mac
  GPUs). While active, `WindowSurfaceMtl` saves the layer's prior
  `maximumDrawableCount` (and `allowsNextDrawableTimeout`) and sets
  `maximumDrawableCount = 2` for lower scanout queue depth, restoring both on
  `eglSwapInterval(>=1)`, fallback, or teardown.
- **Completion-driven latest-frame publication:** `ContextMtl::flushForAsyncPresent()`
  attaches an `MTLCommandBuffer` completion handler before commit. Only
  GPU-completed frames (`status == MTLCommandBufferStatusCompleted`) are published
  as `READY_LATEST`, superseding older unpresented slots immediately back to
  `FREE`. On `eglSwapInterval` `0 -> >=1` transitions, `pauseAndDrain(Flush)`
  preserves and flushes the last queued (and mid-frame acquired) frame with a
  bounded wait before restoring synchronous layer settings, while resize and
  teardown invalidate stale-dimension buffers cleanly.
- **Dedicated `angle-metal-presenter` thread & independent `MTLCommandQueue`:**
  Calls `[CAMetalLayer nextDrawable]` off the GL render thread (with 8 ms to
  64 ms exponential backoff when occluded/minimized), checks drawable dimensions
  and pixel format, encodes a zero-shader `MTLBlitCommandEncoder copyFromTexture`
  onto `drawable.texture`, and commits `[blitCmd presentDrawable:drawable]`.
- **Non-ARC (`-fno-objc-arc`) & teardown safety:** Uses `angle::ObjCPtr` /
  `angle::adoptObjCPtr` and `ANGLE_MTL_OBJC_SCOPE` (`@autoreleasepool`) across
  all entry points and completion blocks, with `std::shared_ptr<State>` callback
  ownership and synchronized `pauseAndDrain()` on resize, `eglSwapInterval(>=1)`,
  and `WindowSurfaceMtl::destroy()`.

## Reproducible Standalone macOS Build (Zero `depot_tools`)

[`build_angle_macos.sh`](build_angle_macos.sh) parses ANGLE's own `.gni` source
lists into a clean CMake/Ninja build using Apple Clang and macOS system
`<zlib.h>` (`-lz`), requiring zero Chromium `depot_tools`:

```bash
# Build native arm64 libEGL.dylib + libGLESv2.dylib + macos_gles_bench:
./upstream/angle/build_angle_macos.sh --arch arm64

# Or build universal (arm64 + x86_64) libraries:
./upstream/angle/build_angle_macos.sh --arch universal
```

Outputs are written inside the repository to `out/angle-build/`:
- `libEGL.dylib` (`@rpath/libEGL.dylib`)
- `libGLESv2.dylib` (`@rpath/libGLESv2.dylib`)
- `macos_gles_bench` (standalone Cocoa + `CAMetalLayer` + OpenGL ES 3.0 benchmark)
- `build_info.json`

## Usage

Point your macOS OpenGL ES / EGL app (or Chromium / WebGL / emulator / game
embedding ANGLE) at `out/angle-build/` and opt in with:

```bash
ANGLE_METAL_ASYNC_PRESENT=1 ./out/angle-build/macos_gles_bench \
  --egl-dir out/angle-build --sync-interval 0 --fill-passes 4 --verify-readback 1
```

## Verified Apple M4 Benchmarks (`1280x720`, OpenGL ES 3.0)

Measured live on an **Apple M4 Mac mini** (macOS 26 / Metal 4, `ANGLE 2.1.1`
`dd43f14fc4a2`, `ANGLE Metal Renderer: Apple M4`, `2.5 s` per case after `0.5 s`
warmup, `9/9` pass):

| Workload (`1280x720`, OpenGL ES 3.0) | Stock (`ASYNC_PRESENT=0`) | **HedgehogWSI (`ASYNC_PRESENT=1`)** | Gain / Verification |
| --- | ---: | ---: | --- |
| Uncapped Light (`fill=4`, `eglSwapInterval(0)`) | `119.96 FPS` *(1% low `80.08`, p50 `8.789 ms`, `readback=PASS`)* | **`7,185.59 FPS`** *(1% low `1,892.07`, p50 `0.123 ms`, swap `0.020 ms`, `readback=PASS`)* | **59.9x FPS**, **23.6x higher 1% low**, `0x4080bfff` exact |
| Heavy GPU (`fill=64`, `eglSwapInterval(0)`) | `119.97 FPS` *(1% low `77.36`, p50 `8.777 ms`)* | **`1,844.11 FPS`** *(1% low `848.25`, p50 `0.506 ms`, swap `0.025 ms`)* | **15.4x FPS**, **11.0x higher 1% low** |
| Resize Stress (`--resize-stress 25`) | `119.94 FPS` *(1% low `76.89`, p50 `8.806 ms`)* | **`1,498.02 FPS`** *(3,751 frames, 150 live resizes, p50 `0.090 ms`)* | **12.5x FPS**, 0 crashes |
| VSync ON (`eglSwapInterval(1)`) | `119.98 FPS` *(p50 `8.764 ms`)* | **`119.93 FPS`** *(p50 `8.695 ms`)* | **100% untouched VSync** |
| Metal Validation (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`, resize + readback) | - | **`876.87 FPS`** *(1,761 frames, 88 resizes, `readback=PASS`)* | **0 Metal validation errors, 0 warnings** |
