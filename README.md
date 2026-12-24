<div align="center">

<img src="docs/assets/hedgehogwsi-icon.png" alt="HedgehogWSI" width="128" height="128" />

# HedgehogWSI

**Low-latency macOS presentation, JIT frame pacing, and raw mouse input for Vulkan, DirectX 8/9/10/11/12, OpenGL / OpenGL ES, and Metal on Apple Silicon.**

[![Release](https://img.shields.io/github/v/release/masterhej/HedgehogWSI?style=for-the-badge&logo=github&label=Release&color=22d3ee&labelColor=0f172a)](https://github.com/masterhej/HedgehogWSI/releases)
[![Website](https://img.shields.io/badge/Website-cyberfracture.com-38bdf8?style=for-the-badge&labelColor=0f172a)](https://cyberfracture.com/technologies/hedgehogwsi/)
[![macOS Apple Silicon](https://img.shields.io/badge/Apple_Silicon-M1%20--%20M4%20arm64-10b981?style=for-the-badge&logo=apple&logoColor=white&labelColor=0f172a)](#verified-apple-m4-benchmarks)
[![Metal 3 & 4](https://img.shields.io/badge/Metal-3%20%26%204-38bdf8?style=for-the-badge&logo=apple&logoColor=white&labelColor=0f172a)](#architecture-overview)
[![Vulkan 1.4](https://img.shields.io/badge/Vulkan-MoltenVK%20%26%20KosmicKrisp-ef4444?style=for-the-badge&logo=vulkan&logoColor=white&labelColor=0f172a)](#2-native-macos-vulkan--real-3d-games)
[![OpenGL & ES 3.0](https://img.shields.io/badge/OpenGL%20%26%20ES_3.0-ANGLE%20%26%20Mesa_Zink-22c55e?style=for-the-badge&logo=opengl&logoColor=white&labelColor=0f172a)](#3-opengl--opengl-es-30-angle-metal--mesa-zink)
[![DirectX 8/9/9Ex](https://img.shields.io/badge/DirectX_8%2F9%2F9Ex-mtld3d%20%26%20WineD3D-06b6d4?style=for-the-badge&logo=windows&logoColor=white&labelColor=0f172a)](#1-directx-8--9--10--11--windows-vulkan)
[![DirectX 10/11/12](https://img.shields.io/badge/DirectX_10%2F11%2F12-DXMT%20%26%20DXVK-a78bfa?style=for-the-badge&logo=windows&logoColor=white&labelColor=0f172a)](#1-directx-8--9--10--11--windows-vulkan)

[![CrossOver & Mach9](https://img.shields.io/badge/Wine-CrossOver%2026%2B%20%26%20Mach9-f59e0b?style=for-the-badge&labelColor=0f172a)](tools/crossover/README.md)
[![Apple M4 Verified](https://img.shields.io/badge/Apple_M4-Up%20to%2071.7x%20Verified-10b981?style=for-the-badge&labelColor=0f172a)](#verified-apple-m4-benchmarks)
[![VSync FIFO Intact](https://img.shields.io/badge/VSync_FIFO-Intact%20%7C%20--72%25%20Stall-34d399?style=for-the-badge&labelColor=0f172a)](#4-stall-elimination-vsync-on-jit-pacing--heavy-gpu-1-lows)
[![Languages](https://img.shields.io/badge/Stack-C11%20%7C%20ObjC%2B%2B%20%7C%20Rust-64748b?style=for-the-badge&labelColor=0f172a)](#repository-structure)
[![License: MIT](https://img.shields.io/badge/License-MIT-22d3ee?style=for-the-badge&labelColor=0f172a)](LICENSE)

<br/>

[Website](https://cyberfracture.com/technologies/hedgehogwsi/) &bull;
[Overview](#what-is-hedgehogwsi) &bull;
[Which Backend?](#which-backend-should-i-use) &bull;
[Benchmarks & Charts](#verified-apple-m4-benchmarks) &bull;
[Architecture](#architecture-overview) &bull;
[Quickstart](#quickstart) &bull;
[Docs & Credits](#further-technical-documentation)

</div>

<br/>

![HedgehogWSI: Low-Latency macOS Gaming Presentation for Vulkan, DirectX 8-12, OpenGL & Metal](docs/assets/hedgehogwsi-explainer.png)

---

## Origin Story: Built for SHADOWFRAG

HedgehogWSI was originally engineered in-house for our own macOS renderer powering **[SHADOWFRAG](https://shadowfrag.com)**, a high-speed competitive arena shooter where every millisecond of input latency and 1% low stability directly affects gunfights. While bringing SHADOWFRAG to Apple Silicon, we hit a wall that affects Vulkan, DirectX, and OpenGL games across macOS: even with VSync disabled, Core Animation's 3-drawable queue locked presentation at 120 FPS and stalled the game loop for 6-8 ms on every single frame.

Once we built decoupled latest-frame presentation, pre-input JIT frame pacing, and raw uncoalesced mouse input to achieve competitive responsiveness in **[SHADOWFRAG](https://shadowfrag.com)**, it was obvious the exact same compositor bottleneck was holding back the rest of macOS gaming across native Vulkan, OpenGL / OpenGL ES, CrossOver, and Mach9. Rather than keeping that work private inside one game engine, we extracted our entire presentation, pacing, and raw-input stack into this standalone, engine-independent MIT project, along with clean opt-in upstream patches for **MoltenVK**, **Mesa KosmicKrisp**, **Mesa Zink WGL**, **Google ANGLE Metal**, **mtld3d**, **DXMT**, and **SDL3**.

---

## What Is HedgehogWSI?

If you play Vulkan, DirectX, or OpenGL games on an Apple Silicon Mac, you have probably noticed that **even with VSync turned OFF**, fast games frequently lock to **120 FPS** and feel slightly delayed compared to Windows or Linux.

That happens inside macOS's window compositor (**Core Animation** / `CAMetalLayer`):

1. **The Bottleneck:** macOS allocates at most **3 screen drawables** per window. When a game finishes rendering a frame in `<1 ms`, stock drivers call `[CAMetalLayer nextDrawable]` on the render or present path and **freeze the game loop for 6-8 ms** waiting for Core Animation to recycle a drawable.
   - In **stock MoltenVK**, that stall hides inside `vkQueueSubmit` (`5.4-6.5 ms`).
   - In **stock Mesa KosmicKrisp**, that stall blocks `vkAcquireNextImageKHR` (`5.8-8.1 ms`).
   - In **stock `mtld3d` / DXMT / WineD3D / ANGLE / Zink**, that stall blocks `Present()` or `SwapBuffers()` (`7.9-8.8 ms`).
   - When the game polls input first, this wait ages the sample before the frame reaches the compositor.
2. **Uncapped presentation (`VSync OFF`)** lets the producer keep rendering while a drawable is unavailable. Older completed frames can be superseded before presentation.
   - **MoltenVK, Mesa KosmicKrisp, Google ANGLE Metal, DXMT & `libhedgehog`** use an **asynchronous latest-completed-frame presenter** with a private texture ring, bounded mutex/condition variable synchronization and a dedicated worker. Once the worker gets a drawable, it selects the freshest completed frame for the presentation pass.
   - **Mesa Zink WGL:** wires `wglSwapIntervalEXT(0)` cleanly into kopper `VK_PRESENT_MODE_IMMEDIATE_KHR` (and `>= 1` into `FIFO`) so Windows OpenGL x64 and 32-bit WoW64 games unlock directly onto HedgehogWSI KosmicKrisp without Mesa's legacy CPU sleep hack.
   - **`mtld3d` (DirectX 8 / 9 / 9Ex):** **zero-copy single-queue latest-frame supersession + post-`nextDrawable` late-latch** (`present.immediateLatest = true`), requiring **0 new threads, 0 new `MTLCommandQueue`s, 0 extra VRAM rings, and 0 steady-state per-frame blits**.
3. **VSync ON (`FIFO`)** keeps FIFO presentation unchanged. Applications can opt into the **Just-In-Time (JIT) Frame Pacer** via `hwsi_pacer_wait_before_input()` or `VK_AMD_anti_lag` input markers. It moves waiting before input sampling and preserves presentation order. The pacer supports fractional-refresh quantization, `min_frame_interval_ms` FPS capping and exclusion of pipeline compilation stalls from feedback.
4. **Raw Mouse Input & Scheduling:** Includes capture-scoped uncoalesced macOS mouse input (`CGEvent` / `GCMouse` with scroll-wheel protection), decoupled GPU-completion slot recycling with monotonic `present_id` high-water tracking, and `QOS_CLASS_USER_INTERACTIVE` (with thread-local `EPERM` fallback latching) / `NSActivityLatencyCritical` scheduling helpers.

> **100% Opt-In by Default:** Every single patch in HedgehogWSI defaults to **OFF** (`0` / `false`). Identical-binary controls with the feature disabled match stock drivers within `<0.1%`, and all VSync (`FIFO` / `SyncInterval >= 1`), `present.maxFps`, and `present.clock` modes stay strictly untouched.

---

## Which Backend Should I Use?

Pick the row that matches your game and runtime. The FPS gains below measure **raw submission or Present throughput**. Physical scanout follows display refresh, and the compositor can latch several frames per refresh.

| Target Game / API | Runtime Environment | Recommended HedgehogWSI Path | Opt-In Switch | Headline M4 Gain |
| --- | --- | --- | --- | --- |
| **DirectX 8 / 9 / 9Ex** *(32-bit & 64-bit, legacy `Reset()` works!)* | **Mach9 v0.8.0+** or **CrossOver Preview arm64** | [`upstream/mtld3d/`](upstream/mtld3d/README.md) (`mtld3d` v0.19.1) | `present.immediateLatest = true` | `119.9 -> 8,594 FPS` (**71.7x**) |
| **DirectX 9 / 9Ex** *(32-bit WoW64 & 64-bit, zero extra PE DLLs)* | **CrossOver 26.3** *(Intel/Rosetta `x86_64` bottles)* | [`apply_crossover.sh --backend moltenvk --dx9`](tools/crossover/README.md) | `MVK_CONFIG_DECOUPLED_PRESENTATION=1` | `119.1 -> 5,307 FPS` (**44.6x**) |
| **DirectX 10 / 11 / 12** *(Metal 4 & Metal 3 + NVIDIA Reflex telemetry & pacing)* | **Wine 12 ARM64X** ([`dttdrv/mullion`](upstream/mullion/README.md)) | [`upstream/mullion/`](upstream/mullion/README.md) (5-PR upstream stack) | `MULLION_ASYNC_PRESENT=1` / `MULLION_REFLEX_PACING=1` | D3D11 `119.6 -> 6,328 FPS` (**52.9x**); D3D12 M4 `119.0 -> 2,608 FPS` (**21.9x**), `perf_probe` **32.4x** |
| **DirectX 10 / 11** *(CrossOver 26.3 frozen v0.72 ABI, HDR10/EDR, MetalFX)* | **CrossOver 26.3+** *(x64 & 32-bit WoW64)* | [`upstream/dxmt/`](upstream/dxmt/README.md) (`--backend dxmt-async`) | `DXMT_ASYNC_PRESENT=1` | `119.9 -> 1,794 FPS` (**15.0x**) |
| **DirectX 10 / 11** *(maximum uncapped FPS via Vulkan)* | **CrossOver 26.3+** *(x64)* | [`apply_crossover.sh --backend dxvk`](tools/crossover/README.md) | `MVK_CONFIG_DECOUPLED_PRESENTATION=1` | `119.0 -> 3,380 FPS` (**28.4x**) |
| **Windows Vulkan** | **CrossOver 26.3+** | [`apply_crossover.sh --backend moltenvk`](tools/crossover/README.md) | `MVK_CONFIG_DECOUPLED_PRESENTATION=1` | `119.5 -> 7,883 FPS` (**66.0x**) |
| **Native macOS Vulkan** *(Metal 4, highest 1% lows)* | Apple Silicon **macOS 26+** | [`upstream/kosmickrisp/`](upstream/kosmickrisp/README.md) | `MESA_VK_WSI_METAL_DECOUPLED=true` | `120 -> 2,785 FPS` (**23.2x**) |
| **Native macOS Vulkan** *(universal Metal 3, macOS 13+)* | Apple Silicon **macOS 13+** | [`upstream/moltenvk/`](upstream/moltenvk/README.md) | `MVK_CONFIG_DECOUPLED_PRESENTATION=1` | `120 -> 3,173 FPS` (**26.4x**) |
| **Native macOS OpenGL ES 2.0 / 3.0 & EGL** *(Google ANGLE)* | Apple Silicon **macOS 13+** | [`upstream/angle/`](upstream/angle/README.md) (`ANGLE Metal`) | `ANGLE_METAL_ASYNC_PRESENT=1` | `120.0 -> 7,186 FPS` (**59.9x**) |
| **Windows OpenGL (WGL)** *(32-bit WoW64 & 64-bit via Zink)* | **Mach9 v0.8.0+** *(arm64 Wine + KosmicKrisp)* | [`upstream/zink/`](upstream/zink/README.md) + [`upstream/kosmickrisp/`](upstream/kosmickrisp/README.md) | `MESA_VK_WSI_METAL_DECOUPLED=true` | `120.3 -> 3,255 FPS` (**27.1x**) |
| **VSync ON (`FIFO`) Pacing / Telemetry / Raw Input** | Any macOS Vulkan or SDL3 app | `libhedgehog` + `VK_LAYER_HEDGEHOG_macos_latency` + [`upstream/sdl3/`](upstream/sdl3/README.md) | Explicit SDK / Layer / SDL hints | **-72.2%** post-input stall |

---

## Verified Apple M4 Benchmarks

Every chart and table below comes directly from live **Apple M4 Mac mini** hardware (10-core Apple M4 GPU, 16 GiB unified memory, GPU Family Metal 4 / Apple 9) using standalone zero-dependency benchmarks and unmodified open-source 3D Vulkan games.

> **FPS and 1% lows in sections 1–4 measure producer throughput.** A completed `Present()` or `SwapBuffers()` call does not confirm a displayed frame. See [Real Gain vs. Honest Limits](#real-gain-vs-honest-limits) for measured display timestamps and the panel refresh limit.

### 1. DirectX 8 / 9 / 10 / 11 & Windows Vulkan

![DirectX 8 / 9 / 10 / 11 and Windows Vulkan on Apple M4](docs/assets/chart-directx-macos.svg)

<details>
<summary><b>Expand full verified DirectX & Windows Vulkan tables (mtld3d 18 cases + CrossOver 26.3 matrix)</b></summary>

#### DirectX 8 / 9 / 9Ex via Patched `mtld3d` v0.19.1 (`Mach9 v0.8.0` arm64 Wine, `PROD=1` Bundle, `1280x720`)

*Methodology note: All 18 cases ran with zero errors, zero warnings, and zero panics in `mtld3d` logs (`214/214` e2e tests + `make check` + `make PROD=1 bundle` all green). Because the lab Mac mini GUI session was screen-locked, `debug.presentOccluded=true` was set identically on both A and B arms so `mtld3d` executed the real `CAMetalLayer.nextDrawable()` presentation path, verified by stock controls locking to the exact Core Animation 3-drawable `119.94 FPS` / `8.22 ms` `Present()` ceiling.*

| Workload | Stock (`immediateLatest=false`) | **Patched (`immediateLatest=true`)** | Speedup / Result |
| --- | ---: | ---: | --- |
| 32-bit x86 D3D9 `DISCARD` (`lat=auto`) | `119.94 FPS` *(1% low `75.29`, `Present` `8.236 ms`)* | **`8,594.18 FPS`** *(1% low `274.89`, `Present` `0.093 ms`, `f_p50` `0.071 ms`)* | **71.7x FPS**, **88.6x lower `Present()`** |
| 32-bit x86 D3D9 `DISCARD` (`maxFrameLatency=1`) | `119.94 FPS` | **`6,205.19 FPS`** *(1% low `329.91`, `Present` `0.134 ms`)* | **51.7x FPS**, **4.38x higher 1% low** |
| 32-bit x86 D3D9Ex `FLIPEX` | `119.89 FPS` *(1% low `78.53`, `Present` `8.219 ms`)* | **`8,567.29 FPS`** *(1% low `365.79`, `Present` `0.093 ms`)* | **71.5x FPS**, **4.66x higher 1% low** |
| 32-bit x86 Legacy D3D9 `--reset-stress 4` | `114.51 FPS` *(1% low `15.77`)* | **`8,611.51 FPS`** *(1% low `277.79`)* | **75.2x FPS**, **`4/4` live legacy `Reset()` passed** |
| 32-bit x86 D3D9Ex `--reset-stress 4` | - | **`7,918.84 FPS`** *(1% low `278.67`, `Present` `0.102 ms`)* | **`4/4` live `ResetEx()` passed** |
| 32-bit x86 Heavy `--fill-passes 64` (`lat=1` / `lat=3`) | `119.75 FPS` *(1% low `40.57`, `Present` `7.890 ms`)* | **`4,340.59 FPS`** (`889.08` 1% low) / **`6,595.52 FPS`** (`354.07` 1% low) | **36.2x / 55.1x FPS**, **21.9x higher 1% low** |
| 64-bit x64 ARM64X D3D9 `DISCARD` | `119.94 FPS` *(1% low `79.83`, `Present` `8.222 ms`)* | **`8,111.17 FPS`** *(1% low `225.52`, `Present` `0.102 ms`)* | **67.6x FPS**, **80.6x lower `Present()`** |
| 64-bit x64 ARM64X D3D9Ex `FLIPEX` | `119.99 FPS` *(1% low `62.85`, `Present` `8.215 ms`)* | **`7,943.05 FPS`** *(1% low `274.33`, `Present` `0.104 ms`)* | **66.2x FPS**, **4.36x higher 1% low** |
| Strict Paced Controls (`SyncInterval=1`, `maxFps=60`, `clock=60`) | - | **`60.00 FPS`** (`16.67 ms` across all 3 controls) | **Zero bypass confirmed** |

#### CrossOver 26.3.0 Matrix (`1280x720`, Rosetta 2, Unmodified `CrossOver.app`)

| API / Translation Path | Verified Result | Scope & Correctness |
| --- | --- | --- |
| **DirectX 9/9Ex** via WineD3D Vulkan + MoltenVK 1.4.3 | x64 D3D9 `119.25 -> 5,063.18 FPS` (**42.5x**); x64 D3D9Ex `118.73 -> 4,575.68 FPS` (**38.5x**); x86 WoW64 `119.12 -> 5,307.46 FPS` (**44.6x**) | Zero extra PE DLLs; `4/4` `ResetEx()` passed; `SyncInterval=1` untouched (`119.53 FPS`) |
| **DirectX 10/11** via Patched DXMT v0.72 Async | x64 default `lat=3` `119.94 -> 757.21 FPS` (**6.31x**); `lat=8` `1,794.48 FPS` (**14.96x**); HDR `rgb10a2` `764.26 FPS`; FP16 `rgba16f` `620.88 FPS`; x86 WoW64 `461.91 FPS` (**3.86x**) | Zero new `winemetal` exports; `46/46` serial checks, `6/6` resizes, mode switch passed; `SyncInterval=1` untouched (`119.28 FPS`) |
| **DirectX 10/11** via DXVK-macOS + MoltenVK 1.4.3 | `119.0 -> 3,380.4 FPS` (**28.4x**, 1% low `1,162.4`, `Present` `0.291 ms`) | `SyncInterval=1` FIFO untouched (`119.3 FPS`) |
| **Native Windows Vulkan** via MoltenVK 1.4.3 | `119.5 -> 5,913.7 FPS` (`SingleQueue`) / **`7,883.0 FPS`** (`MTLEvent`, **66.0x**) | `bgra8`, `bgra8_srgb`, `rgb10a2` verified; FIFO untouched (`119.8 FPS`) |
| **DirectX 10/11/12 & NVIDIA Reflex** via [`dttdrv/mullion`](upstream/mullion/README.md) (5-PR ARM64X stack, Wine 12) | D3D11 `119.64 -> 6,327.96 FPS` (**52.9x**, `632/632` serials); D3D12 Metal 4 `118.96 -> 2,608.42 FPS` (**21.9x**, waitable `2,698.57 FPS`, `d3d12_perf_probe` `8.32 -> 0.26 ms` **32.4x**); D3D12 Metal 3 `119.73 -> 2,580.09 FPS` (**21.6x**, `d3d12_perf_probe` **33.2x**); Reflex `NvAPI_D3D_Sleep` `8.333 ms` median (`0 us` median error) | Zero `winemetal` or shader changes; 100% pass under `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`; `SyncInterval>=1` & Frame Generation bypass intact |
| **DirectX 12** via archived DXMT HEAD (`f9bff57`) | Superseded by the `dttdrv/mullion` 5-PR stack above | Archived patch only; v0.72 remains frozen for CrossOver 26.3 |

</details>

---

### 2. Native macOS Vulkan & Real 3D Games

![Native macOS Vulkan and Real 3D Games on Apple M4](docs/assets/chart-vulkan-games.svg)

<details>
<summary><b>Expand full 4-way MoltenVK vs. Mesa KosmicKrisp benchmark table</b></summary>

| Workload (Uncapped `IMMEDIATE`) | Stock MoltenVK `1.4.2` | **HedgehogWSI MoltenVK** | Stock KosmicKrisp `cad5ef5` | **HedgehogWSI KosmicKrisp** | Highlight |
| --- | ---: | ---: | ---: | ---: | --- |
| **`hedgehogwsi-bench` 720p Windowed** | 120.0 FPS *(105.0 1% low)* | **880.7 FPS** *(640.9 1% low)* | 120.0 FPS *(104.3 1% low)* | **1,414.1 FPS** *(766.3 1% low)* | **11.78x FPS** (`100.9%` of offscreen ceiling) |
| **`hedgehogwsi-bench` 1050p Fullscreen** | 120.0 FPS *(108.1 1% low)* | **760.0 FPS** *(646.2 1% low)* | 120.0 FPS *(105.3 1% low)* | **842.3 FPS** *(559.2 1% low)* | **7.02x FPS** (`99.2%` of offscreen ceiling) |
| **`hedgehogwsi-bench` Heavy 4x Fill** | 118.5 FPS *(1050p, 105.0 1%)* | **256.8 FPS** *(1050p, 209.7 1%)* | 120.0 FPS *(720p ctrl, 105.4 1%)* | **486.5 FPS** *(720p, 256.9 1%)* | **2.17x** (MVK 1050p) / **4.05x** (KK 720p) |
| **`Quake3e` + `OpenArena 0.8.8` 720p** *(prebuilt)* | 120.0 FPS | **2,093.7 FPS** | *N/A*\* | *N/A*\* | **17.45x FPS** (zero recompilation) |
| **`Quake3e` + `OpenArena 0.8.8` 1080p FS** *(prebuilt)* | 120.0 FPS | **1,921.9 FPS** | *N/A*\* | *N/A*\* | **16.02x FPS** (zero recompilation) |
| **`vkQuake 1.37.0` + `LibreQuake` 720p `demo1`** | 120.0 FPS | **507.5 FPS** | 120.0 FPS | **945.6 FPS** | **7.88x FPS** (**1.86x** faster on KK vs. MVK) |
| **`vkQuake 1.37.0` + `LibreQuake` 1080p FS `demo1`** | 120.0 FPS | **339.6 FPS** | 120.0 FPS | **748.8 FPS** | **6.24x FPS** (**2.20x** faster on KK vs. MVK) |
| **`SaschaWillems` `deferred` (720p)** | 120.0 FPS *(105.5 1% low)* | **1,255.6 FPS** *(683.3 1% low)* | 120.0 FPS *(103.4 1% low)* | **1,139.4 FPS** *(887.2 1% low)* | **+29.8% higher 1% low** on KK vs. MVK |
| **`SaschaWillems` `instancing` (720p)** | 120.0 FPS *(107.2 1% low)* | **961.7 FPS** *(459.1 1% low)* | 120.0 FPS *(105.3 1% low)* | **895.5 FPS** *(603.5 1% low)* | **+31.5% higher 1% low** on KK vs. MVK |
| **`SaschaWillems` `shadowmapping` (720p)** | 120.0 FPS *(106.2 1% low)* | **3,172.9 FPS** *(839.8 1% low)* | 120.0 FPS *(105.0 1% low)* | **2,784.6 FPS** *(1,440.7 1% low)* | **23.2x-26.4x FPS**, **+71.6% 1% low** on KK |
| **`SaschaWillems` `pbrtexture` (720p)** | 120.0 FPS *(106.2 1% low)* | **2,810.5 FPS** *(1,099.4 1% low)* | 120.0 FPS *(105.1 1% low)* | **2,768.3 FPS** *(1,553.8 1% low)* | **23.1x-23.4x FPS**, **+41.3% 1% low** on KK |

*\*Prebuilt `Quake3e` uses legacy macOS `SDL2` requiring deprecated MoltenVK-only `VK_MVK_macos_surface`, whereas KosmicKrisp implements modern `VK_EXT_metal_surface`.*

</details>

---

### 3. OpenGL & OpenGL ES 3.0 (ANGLE Metal & Mesa Zink)

![OpenGL and OpenGL ES 3.0 on Apple M4 (ANGLE Metal & Mesa Zink WGL)](docs/assets/chart-opengl-macos.svg)

<details>
<summary><b>Expand full verified OpenGL & OpenGL ES 3.0 tables (ANGLE Metal 9 cases + Mesa Zink WGL 11 cases)</b></summary>

| Workload (`1280x720`, Live Apple M4) | Stock (Core Animation Cap) | **HedgehogWSI Patched** | Gain / Correctness |
| --- | ---: | ---: | --- |
| **Native ANGLE Metal** OpenGL ES 3.0 Uncapped (`fill=4`) | `119.96 FPS` *(1% low `80.08`, p50 `8.789 ms`)* | **`7,185.59 FPS`** *(1% low `1,892.07`, p50 `0.123 ms`, swap `0.020 ms`)* | **59.9x FPS**, **23.6x 1% low**, `glReadPixels=PASS` |
| **Native ANGLE Metal** Heavy GPU (`fill=64`) | `119.97 FPS` *(1% low `77.36`, p50 `8.777 ms`)* | **`1,844.11 FPS`** *(1% low `848.25`, p50 `0.506 ms`)* | **15.4x FPS**, **11.0x 1% low** |
| **Native ANGLE Metal** Resize Stress (`every 25 frames`) | `119.94 FPS` *(p50 `8.806 ms`)* | **`1,498.02 FPS`** *(3,751 frames, 150 resizes)* | **12.5x FPS**, 0 crashes |
| **Native ANGLE Metal** Validation (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`) | - | **`876.87 FPS`** *(88 resizes, `glReadPixels=PASS`)* | **0 Metal errors, 0 warnings** |
| **Native ANGLE Metal** VSync ON (`eglSwapInterval(1)`) | `119.98 FPS` *(p50 `8.764 ms`)* | **`119.93 FPS`** *(p50 `8.695 ms`)* | **100% untouched VSync** |
| **Windows OpenGL x64** (Mach9 + Mesa Zink WGL + KosmicKrisp) | `120.36 FPS` *(1% low `77.44`, swap `8.293 ms`)* | **`3,217.09 FPS`** *(1% low `1,268.77`, swap `0.303 ms`)* | **26.7x FPS**, **16.4x 1% low**, `glReadPixels=PASS` |
| **Windows OpenGL x64** Heavy GPU (`fill=64`) / Resize Stress | `120.18 FPS` *(1% low `75.99`)* | **`1,183.19 FPS`** (`fill=64`) / **`1,774.20 FPS`** (`resize`) | **9.8x FPS**, 0 crashes |
| **Windows OpenGL 32-bit x86 WoW64** (Mach9 + Zink WGL + KosmicKrisp) | `120.31 FPS` *(1% low `76.58`, swap `8.288 ms`)* | **`3,254.67 FPS`** *(1% low `1,141.63`, swap `0.294 ms`)* | **27.1x FPS**, **14.9x 1% low**, `glReadPixels=PASS` |
| **Windows OpenGL** VSync ON (`wglSwapIntervalEXT(1)`, x64 / x86) | - | **`118.59 FPS`** (x64) / **`119.86 FPS`** (x86) | True `FIFO` VSync via Zink WGL swap-interval patch |

</details>

---

### 4. Stall Elimination, VSync ON JIT Pacing & Heavy GPU 1% Lows

![Stall Collapse, VSync ON JIT Pacing and Heavy GPU 1% Lows](docs/assets/chart-latency-vsync.svg)

<details>
<summary><b>Expand verification, Metal debug/shader validation, ASan/UBSan & e2e gate summary</b></summary>

| Verification Metric (Live Apple M4) | Stock Driver | **HedgehogWSI** | Delta / Result |
| --- | ---: | ---: | --- |
| **MoltenVK `vkQueueSubmit` stall** (`hedgehogwsi-bench` 720p) | `6.507 ms` | **`0.030 ms`** | **217x lower submit stall** |
| **MoltenVK `vkQueueSubmit` stall** (`Quake3e` 720p, layer) | `5.362 ms` | **`0.080 ms`** | **67x lower submit stall** |
| **KosmicKrisp `vkAcquireNextImageKHR` stall** (`hedgehogwsi-bench`, layer) | `8.102 ms` | **`0.000155 ms`** (`155 ns`) | **52,274x lower acquire stall** |
| **KosmicKrisp `vkAcquireNextImageKHR` stall** (`vkQuake demo1`, layer) | `5.840 ms` | **`0.001 ms`** | **5,840x lower acquire stall** |
| **`mtld3d` 32-bit DX9 `Present()` stall** (`win_d3d9_bench_x86`) | `8.236 ms` | **`0.093 ms`** | **88.6x lower present stall** |
| **VSync ON (`FIFO`) + `libhedgehog` JIT Pacer (MoltenVK)** | `120.0 FPS`, `6.500 ms` stall | **`119.9 FPS`, `1.807 ms` stall** (`6.396 ms` JIT sleep) | **-72.2% post-input stall** (FIFO intact) |
| **VSync ON (`FIFO`) + `libhedgehog` JIT Pacer (KosmicKrisp)** | `120.0 FPS`, `6.552 ms` stall | **`119.7 FPS`, `2.176 ms` stall** (`5.996 ms` JIT sleep) | **-66.8% post-input stall** (FIFO intact) |
| **Metal API + GPU Shader Validation (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`)** | - | **4/4 MoltenVK + 6/6 KosmicKrisp PASS** | **0 errors**, **0 warnings**, ASan+UBSan **5/5 PASS** |
| **`mtld3d` Official Gates (`make check` + `test-unit` + Main Thread Checker e2e + `PROD=1 bundle`)** | - | **214/214 e2e PASS** (`69` native + `81` i686 + `64` ARM64X) | Clippy `nursery`+`pedantic` `-D warnings`, `723` files audit clean |

</details>

---

## Architecture Overview

```mermaid
flowchart LR
    subgraph Native["Native macOS Games & Engines"]
        VK["Vulkan 1.4 Apps & Engines"]
        GLES["OpenGL ES 2.0 / 3.0 & EGL"]
        SDL["SDL3 Raw Mouse & QoS"]
    end

    subgraph Rosetta["CrossOver 26.3 (Rosetta 2 x86_64)"]
        DX11["DirectX 10 / 11"]
        DX9R["DirectX 9 / 9Ex"]
        WVK["Windows Vulkan"]
    end

    subgraph ARM64Wine["Mach9 v0.8.0+ & CrossOver Preview (arm64 Wine)"]
        DX9A["DirectX 8 / 9 / 9Ex (32-bit i686 & 64-bit ARM64X)"]
        WGL["Windows OpenGL (32-bit WoW64 & 64-bit x64)"]
    end

    subgraph Presenters["HedgehogWSI Opt-In Presentation and Pacing Layer"]
        KK["Mesa KosmicKrisp - Async Latest-Frame (Metal 4)"]
        MVK["Patched MoltenVK 1.4.3 - Async Latest-Frame (Metal 3)"]
        ANGLE["Patched Google ANGLE Metal - Async Latest-Frame (GLES 3.0)"]
        DXMT["Patched DXMT v0.72 / HEAD - Async Latest-Frame (DX10-12)"]
        MTL["Patched mtld3d v0.19.1 - Zero-Copy Single-Queue Late-Latch"]
        JIT["libhedgehog C11 SDK - VSync FIFO JIT Pacer and Layer"]
    end

    subgraph Apple["Apple Silicon GPU & Compositor"]
        CA["CAMetalLayer (2 or 3 Core Animation Drawables)"]
        DISP["60 / 120 / 144 / 240+ Hz Display Scanout"]
    end

    VK --> KK
    VK --> MVK
    VK --> JIT
    GLES --> ANGLE
    SDL --> DISP
    WVK --> MVK
    DX9R -- "WineD3D Vulkan" --> MVK
    DX11 -- "DXMT Async" --> DXMT
    DX11 -- "DXVK-macOS" --> MVK
    DX9A --> MTL
    WGL -- "Mesa Zink WGL" --> KK

    KK --> CA
    MVK --> CA
    ANGLE --> CA
    DXMT --> CA
    MTL --> CA
    JIT --> CA
    CA --> DISP
```

### Real Gain vs. Honest Limits

Moving `nextDrawable` off the producer lets the event loop keep polling input. With patched MoltenVK, decoupling raised submissions from **60.01 to 1088.67 FPS**. `VK_GOOGLE_display_timing` reported **181 displayed frames at 60.00 Hz** in both runs. The decoupled run had 3085 unshown or dropped submissions.

#### Displayed Scanout Timing, Queue Depth & Copy Overhead (v0.6.0)

These native Metal runs used an unlocked Apple M4 on macOS 27.3.1, a 1280×720 window, a 60.00 Hz panel and two drawables. Paired values show **light / heavy** GPU load (4 / 64 passes). Both latency columns end at the same positive `MTLDrawable.presentedTime` and start at input sampling or render submission respectively.

| Mode | `submit_fps` | `displayed_fps` (Hz) | `input_to_display` p50 (ms) | `submit_to_display` p50 (ms) | Copy GPU ms (duty) |
| --- | ---: | ---: | ---: | ---: | ---: |
| `direct-vsync` | 60.4 / 60.3 | 60.00 / 60.00 | 48.79 / 48.76 | 32.21 / 32.19 | 0.000 (0.00%) |
| `direct-vsync-paced` | 60.3 / 59.0 | 60.00 / 58.99 | 33.91 / 34.23 | 32.20 / 32.17 | 0.000 (0.00%) |
| `async-mailbox` | 7139.4 / 523.1 | 60.00 / 60.00 | 33.20 / 40.60 | 33.08 / 38.70 | 0.099 (0.60%) / 1.487 (9.01%) |
| `direct-immediate` | 360.7 / 313.5 | 359.99* / 313.09* | 10.21 / 10.15 | 7.51 / 7.37 | 0.000 (0.00%) |
| `async-immediate` | 6655.2 / 515.2 | 360.12* / 355.43* | 8.44 / 15.18 | 8.31 / 13.67 | 0.105 (3.77%) / 1.561 (55.65%) |

- **Display timing.** `*` Windowed immediate rates near 360 Hz measure WindowServer compositor latches. Physical scanout remains at 60.00 Hz. These are software timings, with no photodiode measurement. Light `async-mailbox` superseded 21237 frames and recorded zero drops. Metal's `presentedTime == 0.0` indicates a drop and supplies no display timestamp.
- **Queue depth.** The `libhedgehog` default `max_drawable_count = 2` saved one vblank vs 3 in light `direct-vsync` (48.86 to 32.21 ms from submission). In **v0.6.1**, `maximumDrawableCount = 2` on decoupled immediate swapchains is rolled out consistently across `libhedgehog`, MoltenVK, Mesa KosmicKrisp, and Google ANGLE Metal. The worker cannot bypass Core Animation's queue after commit.
- **GPU-bound choices.** Under heavy load, `direct-vsync-paced` and `direct-immediate` beat their async counterparts on median input latency with zero copies and 0.00 MB of private ring memory. Both async modes used 14.06 MB. Heavy `async-mailbox` held 60.00 Hz and cut the maximum event-pump gap to 4.00 ms vs 45.76 ms for paced VSync. Consider pacing or a frame cap when power and heat matter.

#### Cross-Stack Hardening & Verification (v0.6.1 – v0.6.2)

- **KosmicKrisp 2-image `IMMEDIATE` compatibility (v0.6.2):** Decoupled Metal WSI swapchains in Mesa KosmicKrisp now clamp `minImageCount` to `[2, 8]` instead of `[3, 8]`, preserving exact 2-image counts for engines that hardcode `minImageCount = 2` and assert `vkGetSwapchainImagesKHR == 2`, with regression coverage in `tools/m4_wsi_torture.cpp`.
- **Working-set VRAM budgeting:** Private presentation rings across `libhedgehog`, Mesa KosmicKrisp, DXMT v0.72, and Google ANGLE Metal now clamp slot counts against `MTLDevice.recommendedMaxWorkingSetSize / 32` to protect memory headroom at 4K HDR / `RGBA16Float`.
- **Queued-frame preservation & zero-drop bringup:** DXMT v0.72 and Google ANGLE Metal preserve queued `READY` frames across `SyncInterval` `0 -> 1` switches, color-space changes, and resizes; `hedgehogwsi-metal-bench` runs synchronous main-thread `MapWindow()` bringup (`0` dropped frames, `0` nil drawables, `8.87 ms` mean / `8.32 ms` p50 `input_to_display` on live Apple M4 under `MTL_DEBUG_LAYER=1`).
- **Vulkan & swapchain lifecycle fixes:** MoltenVK `waitForPresent()` fixes `UINT64_MAX` timeout overflow and retired-swapchain wakeups while preserving `presentedTime == 0.0` honesty; KosmicKrisp preserves accepted `present_id` completion across retirement.
- **Deterministic fault-injection verification (`tests/check_fault_breaks.py`):** Four minimal break patches under `tests/breaks/` verify that fabricated `presentedTime == 0.0`, reverting `d=2` to `d=3`, disabling pre-input JIT pacing, and bypassing the working-set slot budget are all caught automatically (`16/16` Apple M4 CTests, `0` Metal API/shader validation errors, `713` first-party functions at `CCN <= 15`).

See the [full M4 measurements and mode selection guide](benchmarks/displayed_scanout_and_copy_overhead_m4_2026-12-22.md) for p99 latency, copy costs, frame outcomes and the locked-screen control.

---

## Quickstart

For Steam games using **NotProton**, follow the [per-game plugin guide](tools/notproton/README.md).
Run `./tools/notproton/install_notproton.sh --apply` with the patched builds available, then enable the desired HedgehogWSI toggle for each game.

### 1. DirectX 8 / 9 / 9Ex via Patched `mtld3d` (Mach9 `v0.8.0+` & CrossOver Preview arm64)
```bash
# Build the official PROD=1 release bundle (mtld3d.tar.xz) on Apple Silicon macOS:
./upstream/mtld3d/build_mtld3d_macos.sh

# Enable the zero-copy single-queue latest-frame presenter per launch or in mtld3d.conf:
MTLD3D_CONFIG="present.immediateLatest=true" wine your_d3d9_game.exe
```
See [`upstream/mtld3d/README.md`](upstream/mtld3d/README.md) for Mach9 builtin and CrossOver Preview arm64 `WINEDLLPATH` install steps.

### 2. CrossOver 26+ Bottles: DirectX 9/9Ex, DirectX 10/11 & Windows Vulkan (Zero Edits to `CrossOver.app`)
```bash
# Build universal (arm64 + x86_64) MoltenVK and/or x64+x32 DXMT v0.72 PE DLLs:
./upstream/moltenvk/build_moltenvk_macos.sh --arch universal --deployment-target 13.0
./upstream/dxmt/build_dxmt_macos.sh --arch both

# Native Windows Vulkan; add --dx9 for DirectX 9/9Ex through WineD3D Vulkan:
./tools/crossover/apply_crossover.sh --apply --bottle "MyBottle" \
  --backend moltenvk --dx9 --dylib out/moltenvk-build/libMoltenVK.dylib

# DirectX 10/11 through patched DXMT v0.72 (use --arch x32 for 32-bit WoW64):
./tools/crossover/apply_crossover.sh --apply --bottle "MyBottle" \
  --backend dxmt-async --dxmt-dir out/dxmt-build --arch x64 --game-dir "$GAME_DIR"

# Revert any bottle cleanly at any time:
./tools/crossover/apply_crossover.sh --revert --bottle "MyBottle"
```

### 3. Native macOS Vulkan: MoltenVK (Metal 3) & Mesa KosmicKrisp (Metal 4)
```bash
# Drop-in MoltenVK (macOS 13+):
VK_DRIVER_FILES="$PWD/out/moltenvk-build/HedgehogMoltenVK_icd.json" \
MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
  ./your_vulkan_app

# Drop-in Mesa KosmicKrisp (Apple Silicon macOS 26+ / Metal 4):
./upstream/kosmickrisp/build_kosmickrisp_macos.sh
VK_DRIVER_FILES="$PWD/out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json" \
MESA_VK_WSI_METAL_DECOUPLED=true \
  ./your_vulkan_app
```

### 4. OpenGL & OpenGL ES 3.0: Google ANGLE Metal & Mesa Zink WGL
```bash
# Native macOS OpenGL ES 2.0 / 3.0 & EGL via Google ANGLE Metal (zero depot_tools):
./upstream/angle/build_angle_macos.sh --arch arm64
ANGLE_METAL_ASYNC_PRESENT=1 ./out/angle-build/macos_gles_bench --egl-dir out/angle-build

# Windows OpenGL (x64 & 32-bit WoW64) via Mesa Zink WGL + HedgehogWSI KosmicKrisp (Mach9):
./upstream/zink/build_zink_wgl_macos.sh --arch both
```

### 5. Standalone `libhedgehog` C11 SDK, Vulkan Latency Layer & Benchmark Suite

After building, run `hedgehogwsi-bench` for Vulkan WSI and `VK_GOOGLE_display_timing` or `hedgehogwsi-metal-bench` on macOS for the five native Metal modes. Keep the window visible and the screen unlocked for [display timing comparisons](docs/BENCHMARK_METHODOLOGY.md).

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure

# Explicit Vulkan stall-attribution & closed-loop pacing layer:
VK_ADD_LAYER_PATH="$PWD/build/release" \
VK_LOADER_LAYERS_ENABLE=VK_LAYER_HEDGEHOG_macos_latency \
HEDGEHOGWSI_LAYER_TELEMETRY="$PWD/out/layer-telemetry.json" \
  ./your_vulkan_app
```

---

## Repository Structure

| Path | Purpose |
| --- | --- |
| `include/hedgehogwsi/`, `src/` | **`libhedgehog`** standalone C11 SDK (`hwsi_pacer.h`, `hwsi_presenter.h`, `hwsi_input.h`) with native Metal 3 async presenter and macOS raw-input/QoS helpers. |
| `src/layer/` | **`VK_LAYER_HEDGEHOG_macos_latency`** explicit Vulkan layer for per-stage stall attribution (`acquire` / `submit` / `present`), closed-loop pacing, and optional `VK_AMD_anti_lag` pre-input sleep. |
| `bench/` | **`hedgehogwsi-bench`** for Vulkan + SDL3 WSI, display timing and JSON telemetry. **`hedgehogwsi-metal-bench`** for native Metal latency, frame outcomes, copy GPU time and private ring memory. |
| `upstream/mtld3d/` | Opt-in zero-copy single-queue latest-frame presenter `git format-patch` for `athei/mtld3d` v0.19.1 (`19efe9c`, D3D8/D3D9/D3D9Ex on arm64 Wine) plus a reproducible macOS `PROD=1 bundle` build script. |
| `upstream/mullion/` | MIT architecture & Apple M4 verification guide for the 5-PR `dttdrv/mullion` stack (Direct3D 10/11/12 Metal 3 & Metal 4 async presentation + NVIDIA Reflex 64-frame telemetry & pre-input pacing; zero LGPL code bundled). |
| `upstream/dxmt/` | Audited `git format-patch` series for DXMT v0.72 (`3d8d2aa`, frozen CrossOver 26.3 ABI) and archived HEAD (`f9bff57`, superseded by `dttdrv/mullion`), plus a reproducible x64/x32 PE build script. |
| `upstream/moltenvk/` | Audited 2-commit `git format-patch` series against MoltenVK `5189f8de86` ([PR #2960](https://github.com/KhronosGroup/MoltenVK/pull/2960), [PR #2961](https://github.com/KhronosGroup/MoltenVK/pull/2961)) and `arm64`/`x86_64`/`universal` build script. |
| `upstream/kosmickrisp/` | Audited 3-commit bisectable `git format-patch` series against Mesa `cad5ef5553` (`MESA_VK_WSI_METAL_DECOUPLED=true` + zero-blit `MTLSharedEvent` handoff), RFC, and arm64 build script. |
| `upstream/angle/` | Opt-in asynchronous latest-completed-frame Metal presenter `git format-patch` for Google ANGLE `dd43f14fc4a2` (`ANGLE_METAL_ASYNC_PRESENT=1`) and standalone zero-`depot_tools` macOS builder. |
| `upstream/zink/` | Mesa Zink WGL swap-interval `git format-patch` against Mesa `cad5ef5553` and reproducible macOS `llvm-mingw` cross-builder for `x64` & `x32` `opengl32.dll` + `libgallium_wgl.dll`. |
| `upstream/sdl3/` | DCO-signed `git format-patch` series against SDL3 `9a8de4a` (capture-scoped mouse coalescing, `CGEvent` raw relative deltas, opt-in `QOS_CLASS_USER_INTERACTIVE`). |
| `tests/`, `tools/` | Unit/integration test suite (`ctest`), Apple M4 WSI torture harness (`m4_wsi_torture.cpp`), CrossOver 26+ bottle helper (`tools/crossover/`), and standalone MIT Windows x64/x86 D3D9, D3D11, D3D12 (`tools/win_d3d12_bench.cpp`), and Vulkan benchmarks. |
| `docs/`, `benchmarks/` | Architecture guide, benchmark methodology, upstream roadmap, standardized icon, summary infographic, vector charts, and full Apple M4 hardware reports. |

---

## Further Technical Documentation

- [`upstream/mtld3d/README.md`](upstream/mtld3d/README.md): `mtld3d` v0.19.1 zero-copy single-queue latest-frame presenter for D3D8/D3D9/D3D9Ex on Mach9 & CrossOver Preview arm64, build guide, and 18-case M4 benchmarks
- [`tools/crossover/README.md`](tools/crossover/README.md): Non-destructive CrossOver 26+ bottle integration (`moltenvk`, `dxvk`, `dxmt-async`), registry overrides, and M4 CrossOver A/B results
- [`upstream/mullion/README.md`](upstream/mullion/README.md): `dttdrv/mullion` 5-PR upstream stack for Direct3D 10/11/12 (Metal 4 & Metal 3) async presentation and NVIDIA Reflex telemetry & pacing, plus live Apple M4 D3D11/D3D12/Reflex benchmarks
- [`upstream/dxmt/README.md`](upstream/dxmt/README.md): DXMT v0.72 (frozen CrossOver 26.3 ABI) and archived HEAD patches, reproducible build, and D3D10/11 verification
- [`upstream/moltenvk/README.md`](upstream/moltenvk/README.md): MoltenVK decoupled Metal presenter, universal build, and upstream PR details
- [`upstream/kosmickrisp/README.md`](upstream/kosmickrisp/README.md) & [`RFC_DECOUPLED_METAL_WSI.md`](upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md): Mesa KosmicKrisp Metal 4 WSI patch series and architecture RFC
- [`upstream/angle/README.md`](upstream/angle/README.md): Google ANGLE Metal asynchronous latest-frame presenter (`OpenGL ES 3.0`), zero-`depot_tools` macOS build, and M4 benchmarks
- [`upstream/zink/README.md`](upstream/zink/README.md): Mesa Zink WGL swap-interval patch, `x64`/`x32` cross-build, and Mach9 + KosmicKrisp M4 benchmarks
- [`upstream/sdl3/README.md`](upstream/sdl3/README.md): SDL3 macOS mouse coalescing, `CGEvent` raw deltas, and interactive QoS patches
- [`benchmarks/displayed_scanout_and_copy_overhead_m4_2026-12-22.md`](benchmarks/displayed_scanout_and_copy_overhead_m4_2026-12-22.md), [`benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md`](benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md), [`benchmarks/third_party_games_m4_2026-12-12.md`](benchmarks/third_party_games_m4_2026-12-12.md), & [`benchmarks/apple_m4_2026-12-12.md`](benchmarks/apple_m4_2026-12-12.md): Full raw Apple M4 reports
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md), [`docs/BENCHMARK_METHODOLOGY.md`](docs/BENCHMARK_METHODOLOGY.md), & [`docs/UPSTREAM_ROADMAP.md`](docs/UPSTREAM_ROADMAP.md)

---

## Credits & License

- **Originally Built For:** **[SHADOWFRAG](https://shadowfrag.com)** (extracted from our own engine and open-sourced for all macOS gamers and developers)
- **Author:** **Aleksandr Oreshkin**
- **Organization / Web:** **[CYBERFRACTURE.COM (HedgehogWSI)](https://cyberfracture.com/technologies/hedgehogwsi/)**
- **License:** **[MIT License](LICENSE)** (Copyright (c) 2026 Aleksandr Oreshkin / CYBERFRACTURE.COM)

External upstream projects referenced under `upstream/` (`athei/mtld3d` by Alexander Theissen under the zlib License, MoltenVK, DXMT, Mesa / KosmicKrisp / Zink, Google ANGLE, SDL3) and third-party benchmark suites remain the property of their respective authors under their own licenses.
