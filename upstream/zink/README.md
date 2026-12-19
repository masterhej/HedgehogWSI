# HedgehogWSI Mesa Zink WGL (`opengl32.dll` + `libgallium_wgl.dll` for OpenGL on Vulkan)

Clean upstream Mesa patch and reproducible macOS `llvm-mingw` cross-build for
Windows OpenGL via **Mesa Zink** (OpenGL translated to Vulkan), pinned to Mesa
commit `cad5ef5553b83009f6e5c805011b653bd72a46db`.

## What the Patch Fixes

Patch: [`patches/0001-zink-wgl-wire-swap-interval-to-kopper-present-mode.patch`](patches/0001-zink-wgl-wire-swap-interval-to-kopper-present-mode.patch)

In upstream Mesa WGL (`src/gallium/frontends/wgl/` + `src/gallium/drivers/zink/`):
1. `zink_kopper_set_present_mode_for_interval()` hardcoded
   `VK_PRESENT_MODE_IMMEDIATE_KHR` under `#if DETECT_OS_WINDOWS` and ignored the
   application's swap interval.
2. `stw_st_fill_private_loader_data()` left `kopper_loader_info` partially
   uninitialized and never populated `out->initial_swap_interval`.
3. `stw_framebuffer_swap_locked()` ran a legacy CPU-sleep `wait_swap_interval()`
   hack (`fudge = 1.75f`) instead of updating the Vulkan swapchain present mode.

The patch wires WGL's swap interval cleanly through
`kopper_loader_info::initial_swap_interval` and `zink_kopper_set_swap_interval()`:
- `wglSwapIntervalEXT(0)` selects `VK_PRESENT_MODE_IMMEDIATE_KHR`, enabling
  HedgehogWSI's decoupled Metal Vulkan WSI presenter (`MESA_VK_WSI_METAL_DECOUPLED=true`).
- `wglSwapIntervalEXT(>= 1)` selects true `VK_PRESENT_MODE_FIFO_KHR` VSync
  without the CPU sleep hack.

## Reproducible macOS Cross-Build (`x64` & `32-bit x86 WoW64`)

[`build_zink_wgl_macos.sh`](build_zink_wgl_macos.sh) cross-compiles both `x64`
and `x32` Windows PE DLL pairs (`opengl32.dll` + `libgallium_wgl.dll`) plus the
standalone Windows OpenGL benchmarks (`win_gl_bench.exe` and
`win_gl_bench_x86.exe`) using `llvm-mingw`, Meson, Ninja, and Homebrew Bison:

```bash
./upstream/zink/build_zink_wgl_macos.sh --arch both
```

Outputs are written inside the repository to `out/zink-build/`:
- `x64/opengl32.dll` (~161 KB) + `x64/libgallium_wgl.dll` (~16 MB)
- `x32/opengl32.dll` (~133 KB) + `x32/libgallium_wgl.dll` (~15 MB)
- `win_gl_bench.exe` (x64) + `win_gl_bench_x86.exe` (x86)
- `build_info.json`

Both DLLs link the C++/pthreads runtime statically and depend only on standard
Windows system DLLs (`KERNEL32.dll`, `USER32.dll`, `GDI32.dll`, UCRT), loading
`vulkan-1.dll` dynamically at runtime.

## Runtime Compatibility & Vulkan ICD Notes

- **Mach9 v0.8.0+ / ARM64 Wine + HedgehogWSI Mesa KosmicKrisp (Verified):**
  KosmicKrisp implements `VK_KHR_robustness2` with `nullDescriptor = true`,
  allowing Mesa Zink (`x64` and `32-bit WoW64`) to initialize cleanly and unlock
  uncapped presentation via `MESA_VK_WSI_METAL_DECOUPLED=true`.
- **OpenGL Version Note (`VK_EXT_custom_border_color`):**
  Mesa KosmicKrisp at our pinned commit `cad5ef5553` lacks
  `VK_EXT_custom_border_color`, so Zink logs a missing-requirement warning and
  reports `OpenGL 2.1 Mesa 27.0.0-devel` (while rendering and `glReadPixels`
  pass cleanly). Newer Mesa KosmicKrisp builds that include
  `VK_EXT_custom_border_color` (such as Mach9 v0.8.0's bundled Mesa `ec4684d478`)
  expose full `OpenGL 4.6 (Compatibility Profile)`.
- **Why MoltenVK 1.4.3 / CrossOver 26.3 Cannot Run Mesa 27 Zink:**
  MoltenVK 1.4.3 explicitly sets `robustness2Features->nullDescriptor = false`
  (`MVKDevice.mm:638`), and Mesa 27 Zink refuses to initialize without
  `nullDescriptor` (`Zink requires the nullDescriptor feature of KHR/EXT robustness2`).
  For CrossOver 26.3 Windows DirectX/Vulkan titles, use
  [`tools/crossover/apply_crossover.sh`](../../tools/crossover/README.md) with
  `moltenvk`, `dxvk`, or `dxmt-async`; for native macOS OpenGL ES apps, use
  [`upstream/angle/`](../angle/README.md).

## Usage on Mach9 v0.8.0+ with HedgehogWSI KosmicKrisp

1. Build HedgehogWSI KosmicKrisp (`./upstream/kosmickrisp/build_kosmickrisp_macos.sh`)
   and Mesa Zink WGL (`./upstream/zink/build_zink_wgl_macos.sh --arch both`).
2. Copy the matching architecture's `opengl32.dll` and `libgallium_wgl.dll`
   (`x64/` for 64-bit games or `x32/` for 32-bit WoW64 games) next to the game
   executable.
3. Launch Wine with `opengl32=n` and HedgehogWSI's KosmicKrisp ICD:

```bash
WINEDLLOVERRIDES="opengl32=n" \
VK_DRIVER_FILES="$PWD/out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json" \
MESA_VK_WSI_METAL_DECOUPLED=true \
  wine your_opengl_game.exe
```

## Verified Apple M4 Benchmarks (Mach9 v0.8.0 + KosmicKrisp, `1280x720`)

Measured live on an **Apple M4 Mac mini** (`11/11` cases green, `2.5 s` measured
after `0.5 s` warmup):

| Workload (`1280x720`, Mach9 v0.8.0) | Stock (`DECOUPLED=false`) | **HedgehogWSI (`DECOUPLED=true`)** | Gain / Verification |
| --- | ---: | ---: | --- |
| Mach9 Built-in Zink OpenGL 4.6 (`fill=4`, stock ICD) | `119.85 FPS` *(1% low `77.81`, swap `8.284 ms`)* | - | Baseline `120 FPS` Core Animation lock (`readback=PASS`) |
| **x64 Zink WGL** Uncapped (`fill=4`, `wglSwapIntervalEXT(0)`) | `120.36 FPS` *(1% low `77.44`, p50 `8.733 ms`, swap `8.293 ms`)* | **`3,217.09 FPS`** *(1% low `1,268.77`, p50 `0.281 ms`, swap `0.303 ms`)* | **26.7x FPS**, **16.4x higher 1% low**, `readback=PASS` |
| **x64 Zink WGL** Heavy GPU (`fill=64`, `wglSwapIntervalEXT(0)`) | `120.18 FPS` *(1% low `75.99`, swap `8.282 ms`)* | **`1,183.19 FPS`** *(1% low `577.85`, p50 `0.800 ms`, swap `0.813 ms`)* | **9.8x FPS**, **7.6x higher 1% low** |
| **x64 Zink WGL** Resize Stress (`--resize-stress 25`) | - | **`1,774.20 FPS`** *(p50 `0.276 ms`, swap `0.400 ms`)* | Live window resize stress passed, 0 crashes |
| **x64 Zink WGL** VSync ON (`wglSwapIntervalEXT(1)`) | - | **`118.59 FPS`** *(p50 `8.532 ms`, swap `8.417 ms`)* | True `VK_PRESENT_MODE_FIFO_KHR` VSync intact |
| **32-bit x86 WoW64 Zink WGL** Uncapped (`fill=4`) | `120.31 FPS` *(1% low `76.58`, p50 `8.246 ms`, swap `8.288 ms`)* | **`3,254.67 FPS`** *(1% low `1,141.63`, p50 `0.279 ms`, swap `0.294 ms`)* | **27.1x FPS**, **14.9x higher 1% low**, `readback=PASS` |
| **32-bit x86 WoW64 Zink WGL** VSync ON (`wglSwapIntervalEXT(1)`) | - | **`119.86 FPS`** *(p50 `8.374 ms`, swap `8.322 ms`)* | True `VK_PRESENT_MODE_FIFO_KHR` VSync intact |
