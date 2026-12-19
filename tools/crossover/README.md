# HedgehogWSI CrossOver Integration & A/B Benchmarks

Non-destructive macOS tooling for running HedgehogWSI's patched MoltenVK
(**asynchronous latest-completed-frame presenter**, strictly opt-in via
`MVK_CONFIG_DECOUPLED_PRESENTATION=1`) inside CodeWeavers CrossOver 26+ bottles
on Apple Silicon without modifying `/Applications/CrossOver.app` in place.

## How CrossOver 26+ Loads `CX_LIBVULKAN`

CrossOver 26.3's `win32u.so` supports overriding `libMoltenVK.dylib` via
`CX_LIBVULKAN`, **specifically when `CX_ACTIVE_GRAPHICS_BACKEND` equals
`"wined3d"`** (set by `cxcompatdb.so` when `"CX_GRAPHICS_BACKEND" = "wined3d"`
in `cxbottle.conf`). `wineloader` is thin `x86_64` (running under Rosetta 2)
with `com.apple.security.cs.disable-library-validation = true`, so an ad-hoc
signed `x86_64` or `universal` (`arm64 + x86_64`) `libMoltenVK.dylib` loads
cleanly with **zero modification to `CrossOver.app`**.

- **Native Windows Vulkan apps** work immediately after `apply_crossover.sh --apply`
  (setting `CX_GRAPHICS_BACKEND=wined3d`, `CX_LIBVULKAN`, and
  `MVK_CONFIG_DECOUPLED_PRESENTATION=1`).
- **D3D11/D3D10 apps via DXVK** can use the exact same zero-resign path by
  placing native Windows PE `DXVK-macOS` DLLs (`d3d11.dll`, `d3d10core.dll` from
  `Gcenx/DXVK-macOS`, which do not require CodeWeavers' custom
  `VK_EXT_transform_feedback` / `geometryShader` MoltenVK fork patches) next to
  the application executable with `--dll "d3d11,d3d10core=n"` (or bottle DLL
  overrides), relying on CrossOver's builtin `dxgi.dll`.
- Under Rosetta 2, MoltenVK defaults to `MVKSemaphoreStyleSingleQueue`. Patch 2
  supports `SingleQueue` safely because render-to-copy and copy-to-acquire
  handoffs synchronize strictly on Metal completion handlers.

## Design Guarantees

- **Zero modification to `CrossOver.app`**: `apply_crossover.sh` only inspects
  `win32u.so` read-only to confirm `CX_LIBVULKAN` support. It never resigns,
  patches, or replaces files inside `CrossOver.app`.
- **Bottle-scoped and reversible**: copies the patched `libMoltenVK.dylib` into
  `<bottle>/drive_c/hedgehogwsi/libMoltenVK.dylib`, backs up `cxbottle.conf`
  automatically (`.hedgehogwsi.orig` on first apply plus timestamped
  `.hedgehogwsi.bak.<UTC>` before every edit), remembers any prior
  `CX_GRAPHICS_BACKEND`, and updates `CX_GRAPHICS_BACKEND`, `CX_LIBVULKAN`, and
  `MVK_CONFIG_DECOUPLED_PRESENTATION` under `[EnvironmentVariables]`.
- **Strict opt-in**: `VK_PRESENT_MODE_FIFO_KHR` behavior is untouched, and
  decoupled presentation can be toggled off (`--decoupled 0`) for controlled
  A/B runs against the exact same MoltenVK binary.

## Build Universal MoltenVK (macOS)

```bash
./upstream/moltenvk/build_moltenvk_macos.sh --arch universal --deployment-target 13.0
```

This produces `out/moltenvk-build/libMoltenVK.dylib` (`x86_64 + arm64`,
`@rpath/libMoltenVK.dylib`, ad-hoc signed) and `out/moltenvk-build/build_info.json`.

## Using `apply_crossover.sh`

### Check bottle and CrossOver status (read-only)

```bash
bash tools/crossover/apply_crossover.sh \
  --status \
  --bottle "MyBottle" \
  --dylib out/moltenvk-build/libMoltenVK.dylib
```

### Apply HedgehogWSI MoltenVK to a bottle

```bash
bash tools/crossover/apply_crossover.sh \
  --apply \
  --bottle "MyBottle" \
  --dylib out/moltenvk-build/libMoltenVK.dylib
```

Optional flags:

- `--crossover-app /path/to/CrossOver.app` (defaults to `/Applications/CrossOver.app`)
- `--decoupled 0|1` (defaults to `1`; pass `0` to benchmark the patched binary
  with decoupled presentation disabled as a control)
- `--bottle` accepts either a bottle name under
  `${CX_BOTTLE_PATH:-$HOME/Library/Application Support/CrossOver/Bottles}` or
  a direct path to a bottle directory containing `cxbottle.conf`.

### Revert a bottle back to stock CrossOver

```bash
bash tools/crossover/apply_crossover.sh \
  --revert \
  --bottle "MyBottle"
```

This removes `CX_LIBVULKAN` and `MVK_CONFIG_DECOUPLED_PRESENTATION`, restores
the bottle's prior `CX_GRAPHICS_BACKEND` (or removes it if previously unset),
saves a backup first, and deletes `drive_c/hedgehogwsi/libMoltenVK.dylib`.

## Windows x64 A/B Benchmarks

Two standalone zero-dependency Windows x64 C++17 benchmarks are included under
`tools/` for reproducible A/B testing across **DXVK**, **DXMT**, **D3DMetal**,
and **native Windows Vulkan**:

1. **`tools/win_d3d11_bench.cpp`**: Win32 + D3D11 + DXGI benchmark rendering
   an animated fullscreen triangle via `D3DCompile` HLSL shaders. Supports
   `--sync-interval 0|1`, `--flip-model 0|1` (`FLIP_DISCARD` + `ALLOW_TEARING`
   when supported vs legacy `DISCARD`), `--format bgra8|rgba16f|rgb10a2`,
   `--fill-passes N`, `--max-frame-latency N`, `--width N`, `--height N`,
   `--seconds F`, `--warmup F`, and `--json <path>`.
2. **`tools/win_vk_bench.cpp`**: Win32 + `VK_KHR_win32_surface` Vulkan
   benchmark using `VK_NO_PROTOTYPES` and dynamic `LoadLibraryA("vulkan-1.dll")`
   loading (no SDL3 or `vulkan-1.lib` required). Renders animated
   `vkCmdClearColorImage` frames with full layout barriers and supports
   `--mode immediate|fifo`, `--format bgra8|bgra8_srgb|rgb10a2`,
   `--mixed-modes 0|1` (`VkSwapchainPresentModesCreateInfoEXT` when supported),
   `--width N`, `--height N`, `--seconds F`, `--warmup F`, and `--json <path>`.

### Building on Windows x64 (MSVC)

```bat
cl /O2 /EHsc /W4 /std:c++17 tools\win_d3d11_bench.cpp d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib
cl /O2 /EHsc /W4 /std:c++17 /I .cache\vulkan-headers\include tools\win_vk_bench.cpp user32.lib gdi32.lib
```

## Verified Apple M4 Hardware Results (CrossOver 26.3.0, Rosetta 2, 1280×720)

All runs executed on an Apple M4 Mac mini running CrossOver 26.3.0 (`win10_64`
bottle, `WINEMSYNC=1`) with `/Applications/CrossOver.app` completely unmodified.

### Native Windows Vulkan (`win_vk_bench.exe`)

| Configuration | Mode | Format | Semaphore Style | FPS | 1% Low | `vkQueueSubmit` | `vkQueuePresent` |
| --- | --- | --- | --- | ---: | ---: | ---: | ---: |
| Stock CrossOver MoltenVK 1.2.10 | `IMMEDIATE` | `bgra8` | `SingleQueue` | 119.5 | 41.7 | 0.012 ms | 0.040 ms |
| Stock CrossOver MoltenVK 1.2.10 | `FIFO` | `bgra8` | `SingleQueue` | 119.8 | 42.6 | 0.011 ms | 0.032 ms |
| Patched MoltenVK 1.4.3 (`DECOUPLED=0`) | `IMMEDIATE` | `bgra8` | `SingleQueue` | 119.4 | 60.1 | 8.212 ms | 0.064 ms |
| Patched MoltenVK 1.4.3 (`DECOUPLED=0`) | `FIFO` | `bgra8` | `SingleQueue` | 119.4 | 60.6 | 8.232 ms | 0.059 ms |
| **Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `IMMEDIATE` | `bgra8` | `SingleQueue` (Rosetta default) | **5,913.7** | **1,533.3** | **0.020 ms** | **0.006 ms** |
| **Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `IMMEDIATE` | `rgb10a2` | `SingleQueue` | **5,898.9** | **1,533.3** | **0.020 ms** | **0.007 ms** |
| **Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `IMMEDIATE` | `bgra8_srgb` | `SingleQueue` | **5,914.7** | **1,525.6** | **0.020 ms** | **0.007 ms** |
| **Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `IMMEDIATE` | `bgra8` | `MTLEvent` (`style=2`) | **7,883.0** | **1,669.0** | **0.018 ms** | **0.008 ms** |
| **Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `IMMEDIATE` | `bgra8` | `Emulation` (`style=3`) | **3,009.3** | **1,399.8** | **0.021 ms** | **0.305 ms** |
| **Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `FIFO` | `bgra8` | `SingleQueue` | 119.8 | 66.9 | 8.217 ms | 0.061 ms |

### DirectX 11 (`win_d3d11_bench.exe`, `--sync-interval 0`, `ALLOW_TEARING=true`)

| Backend | Swap Effect / Format | FPS | 1% Low | `Present()` Mean | `Present()` P99 |
| --- | --- | ---: | ---: | ---: | ---: |
| Stock CrossOver DXVK (MoltenVK 1.2.10) | `FLIP_DISCARD` (`bgra8`) | 119.0 | 47.2 | 8.357 ms | 18.712 ms |
| Stock CrossOver DXMT | `FLIP_DISCARD` (`bgra8`) | 120.0 | 105.5 | 8.171 ms | 9.284 ms |
| Stock CrossOver D3DMetal (Apple GPTK) | `FLIP_DISCARD` (`bgra8`) | 119.3 | 53.7 | 8.259 ms | 15.883 ms |
| DXVK-macOS + Patched MoltenVK 1.4.3 (`DECOUPLED=0`) | `FLIP_DISCARD` (`bgra8`) | 119.0 | 62.7 | 8.350 ms | 15.304 ms |
| **DXVK-macOS + Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `FLIP_DISCARD` (`bgra8`) | **3,380.4** | **1,162.4** | **0.291 ms** | **0.711 ms** |
| **DXVK-macOS + Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `DISCARD` (`bgra8`) | **3,330.0** | **1,124.2** | **0.295 ms** | **0.762 ms** |
| **DXVK-macOS + Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `FLIP_DISCARD` (`rgb10a2`) | **3,353.0** | **1,136.9** | **0.293 ms** | **0.755 ms** |
| **DXVK-macOS + Patched MoltenVK 1.4.3 (`DECOUPLED=1`)** | `FLIP_DISCARD` (`--sync-interval 1` FIFO) | 119.3 | 62.5 | 8.344 ms | 14.367 ms |

> **DXMT & D3DMetal empirical finding:** Under CrossOver 26.3.0, both stock DXMT
> and Apple D3DMetal stall ~8.2 ms in `IDXGISwapChain::Present(0, DXGI_PRESENT_ALLOW_TEARING)`
> and cap at 120 FPS (matching stock DXVK). A future upstream DXMT PR applying
> the same asynchronous latest-completed-frame presenter pattern would unlock
> uncapped D3D11 on DXMT as well.
