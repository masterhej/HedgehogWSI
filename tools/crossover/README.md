# HedgehogWSI CrossOver Integration & A/B Benchmarks

For **NotProton** runners, use the [NotProton installer and per-game toggles](../notproton/README.md).
The bottle helper below requires a CrossOver bottle with `cxbottle.conf`.

Non-destructive macOS tooling for running HedgehogWSI's patched MoltenVK and
patched DXMT inside CodeWeavers CrossOver 26+ bottles on Apple Silicon. Both
implementations use an **asynchronous latest-completed-frame presenter** and are
strictly opt-in. The helper never resigns, patches, or replaces files inside
`/Applications/CrossOver.app`.

Three bottle integration backends are supported:

| Backend | Primary use | Required apply arguments | What is installed/configured |
| --- | --- | --- | --- |
| `moltenvk` | Native Windows Vulkan; with `--dx9`, DirectX 9/9Ex through WineD3D Vulkan | `--dylib <path>`; optional `--dx9` | Patched `libMoltenVK.dylib`, `CX_GRAPHICS_BACKEND=wined3d`, `CX_LIBVULKAN`, `MVK_CONFIG_DECOUPLED_PRESENTATION`; `--dx9` also sets `WINE_D3D_CONFIG=renderer=vulkan` and `user.reg` `d3d9=builtin` |
| `dxvk` | DirectX 10/11 through native Windows PE DXVK-macOS plus patched MoltenVK | `--dylib <path> --dxvk-dir <dir> --game-dir <dir>` | Patched `libMoltenVK.dylib`; copies `d3d11.dll` and `d3d10core.dll` (plus optional `d3d9.dll`) beside the game; persists native overrides |
| `dxmt-async` | DirectX 10/11 through patched DXMT v0.72 and CrossOver's preserved `winemetal` bridge | `--dxmt-dir <dir> --arch x64|x32 --game-dir <dir>` | Copies patched native PE `dxgi.dll`, `d3d11.dll`, and `d3d10core.dll` beside the game; sets `CX_GRAPHICS_BACKEND=dxmt`, `DXMT_ASYNC_PRESENT`, and native/builtin DLL overrides |

## How CrossOver 26+ Loads `CX_LIBVULKAN`

CrossOver 26.3's `win32u.so` supports overriding `libMoltenVK.dylib` through
`CX_LIBVULKAN`, specifically when `CX_ACTIVE_GRAPHICS_BACKEND` is `"wined3d"`.
That active backend is set by CrossOver when `"CX_GRAPHICS_BACKEND" = "wined3d"`
is present in `cxbottle.conf`. `wineloader` is thin `x86_64` code running under
Rosetta 2 with `com.apple.security.cs.disable-library-validation = true`, so an
ad-hoc signed `x86_64` or universal (`arm64 + x86_64`) `libMoltenVK.dylib` loads
cleanly with zero modification to `CrossOver.app`.

- Native Windows Vulkan applications use the patched MoltenVK directly through
  `CX_LIBVULKAN`.
- DirectX 9/9Ex with `--backend moltenvk --dx9` uses WineD3D's Vulkan renderer
  on top of the same patched MoltenVK. It needs zero extra Windows PE DLLs.
- DirectX 10/11 with `--backend dxvk` uses native Windows PE DXVK-macOS DLLs
  plus CrossOver's builtin `dxgi.dll`, all still rendered through patched
  MoltenVK.
- DirectX 10/11 with `--backend dxmt-async` does not use `CX_LIBVULKAN`; it
  preserves CrossOver's built-in `winemetal.dll`/`winemetal.so` pair and
  replaces only the game-side DXMT PE DLLs.
- Under Rosetta 2, MoltenVK defaults to `MVKSemaphoreStyleSingleQueue`. The
  MoltenVK presenter supports `SingleQueue` safely because render-to-copy and
  copy-to-acquire handoffs synchronize on Metal completion handlers.

## Why `user.reg` DLL Overrides Are Used

`apply_crossover.sh` persists DLL overrides in `<bottle>/user.reg` under
`[Software\\Wine\\DllOverrides]` instead of relying on `cxbottle.conf`
`WINEDLLOVERRIDES`. CrossOver 26.3's `bin/wine` launcher explicitly clears
`WINEDLLOVERRIDES` from the environment unless `--dll` is passed for that launch.
In contrast, `user.reg` overrides are part of the bottle registry and persist
cleanly for zero-environment GUI launches and ordinary CLI launches.

This distinction is required for reliable native `d3d11.dll`, `d3d10core.dll`,
`dxgi.dll`, and `d3d9.dll` selection without forcing users to remember a custom
environment or command line for every launch.

## Reversible Manifests, SHA-256 Tracking, and Backups

The helper is bottle-scoped and reversible:

- Before the first edit it creates `cxbottle.conf.hedgehogwsi.orig` and
  `user.reg.hedgehogwsi.orig` when those files exist.
- Before every subsequent edit it writes timestamped
  `.hedgehogwsi.bak.<UTC>` backups of `cxbottle.conf` and `user.reg`.
- `<bottle>/drive_c/hedgehogwsi/manifest.env` records the active backend, all
  previous managed `cxbottle.conf` values, all previous managed `user.reg`
  overrides, and every installed file as `FILE=<sha256> <path>`.
- Applying a backend refuses to overwrite a pre-existing untracked DLL or a DLL
  whose current SHA-256 differs from the manifest, unless `--force` is explicitly
  supplied.
- `--revert` restores prior configuration keys and registry overrides, removes
  only files whose SHA-256 still matches the manifest, and preserves modified
  files unless `--force` is supplied.
- `--status` is read-only and reports backend state, managed keys, registry
  overrides, tracked file hashes, and CrossOver feature support.

`--bottle` accepts either a bottle name under CrossOver's configured bottle
root or a direct path to a bottle directory containing `cxbottle.conf`.
`--crossover-app` defaults to `/Applications/CrossOver.app` and is only inspected
read-only.

## Build Inputs

### Patched universal MoltenVK

```bash
./upstream/moltenvk/build_moltenvk_macos.sh --arch universal --deployment-target 13.0
```

This produces `out/moltenvk-build/libMoltenVK.dylib` (`x86_64 + arm64`,
`@rpath/libMoltenVK.dylib`, ad-hoc signed) and `out/moltenvk-build/build_info.json`.
CrossOver requires an `x86_64` slice because its Wine loader runs under Rosetta 2.

### Patched DXMT v0.72 x64 + x32 DLLs

```bash
./upstream/dxmt/build_dxmt_macos.sh --arch both
```

This produces `out/dxmt-build/x64/{dxgi.dll,d3d11.dll,d3d10core.dll}` and
`out/dxmt-build/x32/{dxgi.dll,d3d11.dll,d3d10core.dll}` against CrossOver 26.3's
126-export `winemetal.dll` ABI. It intentionally does not produce or replace
`winemetal.dll`. See [`../../upstream/dxmt/README.md`](../../upstream/dxmt/README.md)
for architecture, DirectX 12 HEAD patch coverage, build details, and the complete
verified DXMT benchmark/torture tables.

### DXVK-macOS native PE DLLs

Use a `Gcenx/DXVK-macOS` native Windows PE build containing `d3d11.dll` and
`d3d10core.dll` (optionally `d3d9.dll`). These builds do not require CodeWeavers'
custom `VK_EXT_transform_feedback` or geometry-shader MoltenVK fork patches.
The helper verifies that inputs are native PE DLLs and rejects Wine builtin DLLs.

## Using `apply_crossover.sh`

### Read-only status

```bash
bash tools/crossover/apply_crossover.sh \
  --status \
  --bottle "MyBottle" \
  --dylib out/moltenvk-build/libMoltenVK.dylib
```

### Backend 1: patched MoltenVK for native Vulkan or DirectX 9/9Ex

```bash
# Native Windows Vulkan through patched MoltenVK
bash tools/crossover/apply_crossover.sh \
  --apply \
  --bottle "MyBottle" \
  --backend moltenvk \
  --dylib out/moltenvk-build/libMoltenVK.dylib

# DirectX 9/9Ex through WineD3D Vulkan plus the same patched MoltenVK
bash tools/crossover/apply_crossover.sh \
  --apply \
  --bottle "MyBottle" \
  --backend moltenvk \
  --dx9 \
  --dylib out/moltenvk-build/libMoltenVK.dylib
```

`--decoupled 0` can be used instead of the default `--decoupled 1` to run an
identical-binary control with the patched MoltenVK presenter disabled.
`VK_PRESENT_MODE_FIFO_KHR` behavior remains untouched either way.

### Backend 2: DXVK-macOS plus patched MoltenVK for DirectX 10/11

```bash
bash tools/crossover/apply_crossover.sh \
  --apply \
  --bottle "MyBottle" \
  --backend dxvk \
  --dylib out/moltenvk-build/libMoltenVK.dylib \
  --dxvk-dir "$DXVK_DLL_DIR" \
  --game-dir "$GAME_DIR"
```

`$DXVK_DLL_DIR` must contain native PE `d3d11.dll` and `d3d10core.dll`;
`$GAME_DIR` is the directory containing the target executable. The helper copies
the DLLs beside the game, tracks their SHA-256 hashes, and persists
`d3d11=native` and `d3d10core=native` in `user.reg`. If a native `d3d9.dll` is
present, it is installed and overridden as native as well.

### Backend 3: patched DXMT asynchronous presenter for DirectX 10/11

```bash
# x64 game
bash tools/crossover/apply_crossover.sh \
  --apply \
  --bottle "MyBottle" \
  --backend dxmt-async \
  --dxmt-dir out/dxmt-build \
  --arch x64 \
  --game-dir "$GAME_DIR"

# 32-bit x86 WoW64 game
bash tools/crossover/apply_crossover.sh \
  --apply \
  --bottle "MyBottle" \
  --backend dxmt-async \
  --dxmt-dir out/dxmt-build \
  --arch x32 \
  --game-dir "$GAME_DIR"
```

`--dxmt-dir` may point either at `out/dxmt-build` (using `--arch` to select
`x64/` or `x32/`) or directly at a directory containing `dxgi.dll`,
`d3d11.dll`, and `d3d10core.dll`. The helper refuses a directory containing
`winemetal.dll`, because CrossOver's built-in `winemetal.dll`/`winemetal.so`
pair must be preserved. It sets `DXMT_ASYNC_PRESENT=1` by default; use
`--decoupled 0` or its alias `--async-present 0` for a same-binary control.

### Revert

```bash
bash tools/crossover/apply_crossover.sh \
  --revert \
  --bottle "MyBottle"
```

Reverting restores the manifest-recorded prior `cxbottle.conf` environment keys
and `user.reg` DLL overrides, writes fresh backups first, and deletes only
manifest-matching installed files.

## Windows Benchmark Programs

Three standalone zero-dependency Windows C++17 benchmarks are included under
`tools/`:

1. **`tools/win_d3d9_bench.cpp`**: Win32 + Direct3D 9/9Ex benchmark for
   WineD3D, DXVK, and native Windows comparisons. Supports
   `--sync-interval 0|1`, `--ex 0|1` (`D3D9/DISCARD` versus
   `D3D9Ex/FLIPEX` with DISCARD fallback), `--width N`, `--height N`,
   `--seconds F`, `--warmup F`, `--fill-passes N`, `--reset-stress N`, and
   `--json <path>`.
2. **`tools/win_d3d11_bench.cpp`**: Win32 + D3D11 + DXGI benchmark rendering an
   animated fullscreen triangle through `D3DCompile` HLSL shaders. Supports
   `--sync-interval 0|1`, `--flip-model 0|1` (`FLIP_DISCARD` plus
   `ALLOW_TEARING` when supported versus legacy `DISCARD`),
   `--format bgra8|rgba16f|rgb10a2`, `--fill-passes N`,
   `--max-frame-latency N`, `--waitable 0|1`, `--resize-stress N`,
   `--mode-switch 0|1`, `--verify-serial 0|1`, `--width N`, `--height N`,
   `--seconds F`, `--warmup F`, and `--json <path>`.
3. **`tools/win_vk_bench.cpp`**: Win32 + `VK_KHR_win32_surface` Vulkan benchmark
   using `VK_NO_PROTOTYPES` and dynamic `LoadLibraryA("vulkan-1.dll")` loading.
   Supports `--mode immediate|fifo`, `--format bgra8|bgra8_srgb|rgb10a2`,
   `--mixed-modes 0|1`, `--width N`, `--height N`, `--seconds F`, `--warmup F`,
   and `--json <path>`.

### Building on Windows with MSVC

```bat
cl /O2 /EHsc /W4 /std:c++17 tools\win_d3d9_bench.cpp d3d9.lib user32.lib gdi32.lib
cl /O2 /EHsc /W4 /std:c++17 tools\win_d3d11_bench.cpp d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib
cl /O2 /EHsc /W4 /std:c++17 /I .cache\vulkan-headers\include tools\win_vk_bench.cpp user32.lib gdi32.lib
```

`win_d3d9_bench.cpp` can be compiled as either x64 or x86; use the matching MSVC
developer prompt. The x86 binary is the WoW64 benchmark used below.

## Verified Apple M4 Hardware Results (CrossOver 26.3.0, Rosetta 2, 1280x720)

All runs executed on an Apple M4 Mac mini running CrossOver 26.3.0 (`win10_64`
bottle, `WINEMSYNC=1`) with `/Applications/CrossOver.app` completely unmodified.
Unless a row explicitly says otherwise, measurements are x64 and use uncapped
`SyncInterval=0`/immediate presentation. FPS arrows show stock or control ->
opt-in asynchronous presenter results for the same workload.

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

### DirectX 9 / 9Ex through WineD3D Vulkan + patched MoltenVK 1.4.3

These rows use `--backend moltenvk --dx9`. WineD3D Vulkan plus the patched
MoltenVK dylib requires zero extra Windows PE DLLs next to the benchmark.

| Benchmark configuration | Stock -> patched async | Speedup | Verification |
| --- | --- | ---: | --- |
| x64 D3D9 `DISCARD` | `119.25 -> 5,063.18 FPS` | **42.5x** | uncapped `PresentationInterval=IMMEDIATE` |
| x64 D3D9Ex `FLIPEX` | `118.73 -> 4,575.68 FPS` | **38.5x** | Ex device creation path |
| x64 D3D9Ex `--reset-stress 4` | `114.84 -> 4,415.37 FPS` | **38.4x** | `4/4` live `ResetEx` resize cycles completed |
| 32-bit x86 WoW64 D3D9 | `119.12 -> 5,307.46 FPS` | **44.6x** | x86 benchmark binary in the same win64 bottle |
| `SyncInterval=1` | `119.53 FPS` | - | VSync/interval-one behavior untouched |

Honest compatibility note: legacy non-Ex `IDirect3DDevice9::Reset()` under
WineD3D Vulkan fails identically on stock CrossOver MoltenVK. That is an
upstream WineD3D/MoltenVK compatibility limitation, not a regression introduced
by the patched presenter; the passing stress row above uses the D3D9Ex
`ResetEx` path.

### Zero-environment end-to-end bottle verification

These runs launched after `apply_crossover.sh` using the persisted bottle
configuration alone, with no ad-hoc environment overrides, verifying that
`cxbottle.conf` plus `user.reg` are sufficient for GUI-style and CLI launches.

| Backend | Zero-environment measured result |
| --- | ---: |
| `dxmt-async` | `610.53 FPS` |
| `moltenvk --dx9` | `4,855.97 FPS` |

### DirectX 10/11 through patched DXMT v0.72 asynchronous presenter

The complete architectural and build documentation lives in
[`../../upstream/dxmt/README.md`](../../upstream/dxmt/README.md). The verified
CrossOver 26.3 D3D11 results are reproduced here for comparison. `lat` means
the effective DXGI maximum frame latency; the benchmark default leaves the API
default (`lat=3`) untouched, while `--max-frame-latency N` explicitly requests
other latency values.

| Configuration | Measured result | Detail |
| --- | --- | --- |
| x64 `FLIP_DISCARD` `bgra8`, default `lat=3` | `119.94 -> 757.21 FPS` | `f_p50=0.055 ms`, `present_mean=8.24 -> 1.30 ms`, **6.31x** |
| x64 `FLIP_DISCARD` `bgra8`, `lat=8` | `1,794.48 FPS` | `f_p50=0.033 ms`, `present_mean=0.54 ms`, **14.96x** |
| x64 `FLIP_DISCARD` `rgb10a2` | `764.26 FPS` | HDR/10-bit swapchain format path |
| x64 `FLIP_DISCARD` `rgba16f` | `620.88 FPS` | FP16 swapchain format path |
| x64 legacy `DISCARD` `bgra8` | `703.07 FPS` | Non-flip swap effect path |
| x64 `SyncInterval=1` VSync | `119.28 FPS` | Synchronous VSync path untouched |
| 32-bit x86 WoW64 `FLIP_DISCARD` `bgra8` | `119.74 -> 461.91 FPS` | **3.86x** |

| Torture/configuration | Measured result | Verification |
| --- | --- | --- |
| `--verify-serial 1` | `554.15 FPS` | `46/46` serial checks passed, `0` mismatches |
| `--resize-stress 6` | `622.79 FPS` | `6/6` live `ResizeBuffers` resize cycles completed |
| `--mode-switch 1` | `610.30 FPS` | Mid-run `SyncInterval=1` segment measured `125.8 FPS` |

Heavy GPU-bound `--fill-passes 64` results:

| Configuration | FPS | 1% low | Additional timing |
| --- | ---: | ---: | --- |
| `async=0` | `120.79` | `36.78` | - |
| `async=1`, `lat=1` | `180.66` | `114.46` | - |
| `async=1`, `lat=2` | `363.59` | `108.10` | - |
| `async=1`, `lat=3` | `623.56` | `119.28` | `p99=5.20 ms` |

### DirectX 10/11 through DXVK-macOS + patched MoltenVK 1.4.3

`win_d3d11_bench.exe` rows below use `--sync-interval 0` and allow tearing when
the flip-model path supports it.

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

### DirectX 12 status

CrossOver 26.3's shipping DXMT ABI is the v0.72 D3D10/D3D11 target validated
above. HedgehogWSI also maintains
`upstream/dxmt/patches/head/0001-dxmt-add-opt-in-async-latest-frame-presenter-d3d11-d3d12.patch`
against upstream DXMT pin `f9bff574266e135291e00099de2268738b1f72ce`, extending
the same opt-in asynchronous latest-completed-frame presenter architecture to
both D3D11 and D3D12. No live DirectX 12 CrossOver performance number is claimed
here; do not treat the D3D11 table as a D3D12 measurement.

## DirectX 9 / 9Ex / 8 on arm64 Wine (CrossOver Preview & Mach9 v0.8.0+) via patched `mtld3d`

Standard CrossOver 26.3 bottles run an Intel/Rosetta `x86_64` Wine loader and
cannot load `mtld3d.so` (`aarch64-unix`), so `--backend moltenvk --dx9` above
remains the right DirectX 9 path for CrossOver 26.3 Rosetta bottles.

On **CrossOver Preview arm64 bottles** and **Mach9 v0.8.0+** (arm64 Wine on
Apple Silicon, macOS 26.4+; Mach9 v0.8.0 requires macOS 27), HedgehogWSI's
patched `mtld3d` under `upstream/mtld3d/` runs native Metal Direct3D 9,
Direct3D 9Ex, and Direct3D 8 (`i686` 32-bit and `ARM64X` 64-bit) with opt-in
zero-copy single-queue latest-frame supersession
(`present.immediateLatest = true`) and verified legacy non-Ex
`IDirect3DDevice9::Reset()` support (`4/4` live `Reset()` cycles verified at
`8,611.51 FPS`). See
[`../../upstream/mtld3d/README.md`](../../upstream/mtld3d/README.md) for build
instructions, installation routes, and the full 18-case Apple M4 benchmark
results.

## OpenGL & OpenGL ES on macOS (Mesa Zink WGL & Google ANGLE Metal)

- **CrossOver 26.3 (`x86_64` MoltenVK 1.4.3):** MoltenVK 1.4.3 explicitly sets
  `robustness2Features->nullDescriptor = false`, which Mesa 27 Zink requires, so
  `apply_crossover.sh` intentionally does not ship a MoltenVK Zink backend.
- **Mach9 v0.8.0+ (arm64 Wine + KosmicKrisp):** Mesa KosmicKrisp supports
  `nullDescriptor = true` and runs HedgehogWSI's patched Mesa Zink WGL DLL pair
  (`opengl32.dll` + `libgallium_wgl.dll`, both `x64` and `32-bit WoW64`) at
  `3,217-3,255 FPS` (`26.7x-27.1x` over stock `120.3 FPS`, VSync ON intact at
  `119.9 FPS`). See [`../../upstream/zink/README.md`](../../upstream/zink/README.md).
- **Native macOS OpenGL ES 2.0 / 3.0 & EGL:** Use HedgehogWSI's patched Google
  ANGLE Metal backend (`ANGLE_METAL_ASYNC_PRESENT=1`, verified at `7,185.59 FPS`
  / `59.9x` with 0 Metal validation errors). See
  [`../../upstream/angle/README.md`](../../upstream/angle/README.md).

## Interpretation and Limits

- These are producer-side throughput and present-call latency measurements. A
  latest-completed-frame presenter intentionally supersedes frames that are not
  displayed; high uncapped FPS is not a claim of equally high physical scanout.
- `FIFO`, VSync, and `SyncInterval >= 1` paths are intentionally preserved.
  Use them, an application frame cap, or explicit pacing when power, thermals,
  or tear-free presentation matter more than maximum uncapped throughput.
- The heavy `--fill-passes 64` table is the honest GPU-bound case: asynchronous
  presentation removes compositor-queue stalls and greatly improves frame-time
  lows, but does not make GPU rendering work free.
