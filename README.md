# HedgehogWSI 🦔⚡

**Low-latency macOS Vulkan & Metal presentation, JIT frame pacing, and raw mouse input for Apple Silicon.**

Open-sourced under the **[MIT License](LICENSE)**.

![HedgehogWSI: How Decoupled Presentation & JIT Pacing Cut macOS Gaming Latency](docs/assets/hedgehogwsi-explainer.png)

---

## Origin Story: Built for SHADOWFRAG

HedgehogWSI was originally engineered in-house for our own macOS renderer powering **[SHADOWFRAG](https://shadowfrag.com)**, a high-speed competitive arena shooter where every millisecond of input latency and 1% low stability directly affects gunfights. While bringing SHADOWFRAG to Apple Silicon, we hit a wall that affects Vulkan games across macOS: even with VSync disabled, Core Animation's 3-drawable queue capped presentation at 120 FPS and stalled the render loop for 6-8 ms on every frame.

Once we built decoupled asynchronous presentation, pre-input JIT frame pacing, and raw uncoalesced mouse input to hit competitive PC-grade responsiveness in **[SHADOWFRAG](https://shadowfrag.com)**, it was obvious the exact same bottleneck was holding back the rest of macOS gaming. Rather than keeping that work private inside our own game engine, we extracted our presentation, pacing, and raw-input stack into this standalone, engine-independent MIT project (along with upstream patches for MoltenVK, Mesa KosmicKrisp, and SDL3) so every Mac gamer and developer can benefit from it.

---

## What Is HedgehogWSI? (In Simple Gamer Terms)

If you play Vulkan games on a Mac (through **MoltenVK** or **Mesa KosmicKrisp**), you may have noticed something weird: even on fast Apple Silicon (like an M4) and **even with VSync turned OFF**, games frequently get stuck at **120 FPS** and feel slightly sluggish or "floaty" compared to Windows or Linux.

That happens because of how macOS's window compositor (**Core Animation** / `CAMetalLayer`) works:

1. **The Problem:** macOS gives a window at most **3 screen drawables** at a time. When a Vulkan game finishes rendering a frame in under `1 ms`, stock MoltenVK and stock Mesa KosmicKrisp ask macOS for the next screen slot (`[CAMetalLayer nextDrawable]`) and **freeze the entire game loop for 6-8 ms** waiting for Core Animation to hand one back.
   - In **stock MoltenVK**, that stall hides inside `vkQueueSubmit` (`5.4-6.5 ms` per frame).
   - In **stock Mesa KosmicKrisp**, that stall happens directly inside `vkAcquireNextImageKHR` (`5.8-8.1 ms` per frame).
   - Either way, your mouse input and rendered frame sit trapped in a queue for **8-16 ms** before ever reaching your monitor.
2. **How HedgehogWSI Fixes VSync OFF (`IMMEDIATE` / `MAILBOX`):** Instead of rendering directly into macOS's tiny 3-slot queue, HedgehogWSI lets your game render into a **private ring of offscreen textures** at full GPU speed (`500-3,000+ FPS`), while a dedicated **asynchronous latest-completed-frame Metal 3 presenter** runs on its own high-priority thread. Older unshown frames are superseded automatically, and the instant macOS hands out a drawable, the presenter displays the **freshest completed frame** (`<1-2 ms` old).
3. **How HedgehogWSI Fixes VSync ON (`FIFO`):** If you prefer tear-free VSync, HedgehogWSI **never breaks VSync** or silently drops frames. Instead, its **Just-In-Time (JIT) Frame Pacer** learns your display cadence and sleeps *before* the game reads your mouse and keyboard, cutting post-input stall by **-66.8% to -72.2%** while staying locked at `120.0 FPS`.
4. **Raw Mouse & Scheduling:** HedgehogWSI also packages capture-scoped uncoalesced macOS mouse input (`CGEvent` / `GCMouse` with scroll-wheel protection) and `QOS_CLASS_USER_INTERACTIVE` / `NSActivityLatencyCritical` scheduling helpers.

> **Important:** HedgehogWSI does **not** replace MoltenVK or Mesa KosmicKrisp, and it does not translate shaders or Vulkan draw calls. It upgrades the **WSI (Window System Integration)** presentation bridge that both drivers rely on, and also ships a standalone C11 SDK (`libhedgehog`) and an explicit Vulkan telemetry/pacing layer (`VK_LAYER_HEDGEHOG_macos_latency`) with **zero game-engine dependencies**.

---

## Wait: Is That Just Bypassing a 120 FPS Lock, or Is It a Real Gain?

This is the most important question to answer honestly.

**Short answer:** Yes, HedgehogWSI removes an artificial `120 FPS` `CAMetalLayer` presentation stall, **and removing that stall creates real, measurable latency and smoothness gains**, while still having clear physical limits.

### What It Does *Not* Do
HedgehogWSI is **not** magic shader acceleration. If an Apple M4 GPU already takes `0.7 ms` to draw a 3D frame offscreen, HedgehogWSI does not make the shaders run 10× faster. What it stops is macOS forcing your game to sit frozen for **6-8 ms of dead air** on top of that `0.7 ms` frame.

### Why Removing That Stall *Is* a Real Gameplay Win (Not Just a Bigger FPS Counter)
1. **Much fresher aim & movement at scanout (Fast Sync / `MAILBOX` effect):** When a game is frozen at `120 FPS` behind a 3-slot queue, the frame your monitor scans out can reflect mouse input that is **8-16 ms old**, even on a 60 Hz or 120 Hz screen. With decoupled presentation, the game samples your mouse and renders **500-2,000+ times per second** into a private ring, so when the monitor refreshes, it displays a frame rendered **<1-2 ms** earlier. That is the exact same reason competitive players on Windows and Linux run 300-1,000+ FPS on 60/120/144 Hz monitors.
2. **Actually feeding high-refresh monitors (144 / 240 / 360 Hz):** Stock MoltenVK and stock KosmicKrisp were both stuck at `120.0 FPS` even with VSync OFF. Decoupled presentation lifts that ceiling so high-refresh displays receive real frames past 120 Hz.
3. **Far cleaner 1% lows (less micro-stutter):** Removing `nextDrawable` waits eliminates `10-16 ms` compositor hiccups, boosting **1% lows by 4.3×-14.8×** across unmodified 3D workloads (`SaschaWillems/Vulkan` 1% lows jump from `~105 FPS` to `603-1,554 FPS` on KosmicKrisp).
4. **Real latency reduction even with VSync ON (locked `120.0 FPS`):** Under strict `FIFO` VSync, FPS stays locked at `120.0 FPS` and nothing is bypassed, yet `libhedgehog`'s pre-input JIT pacer still cuts post-input wait by **-72.2%** on MoltenVK (`6.50 → 1.81 ms`) and **-66.8%** on KosmicKrisp (`6.55 → 2.18 ms`).

### Honest Limits (Where HedgehogWSI Will *Not* Help)
- **Heavy GPU-bound AAA games (<60-120 FPS):** If a game already takes `20 ms` per frame (`50 FPS`) purely on GPU shader or pixel-fill work, `CAMetalLayer` is not the bottleneck and decoupled presentation will not increase framerate.
- **Higher uncapped GPU power & heat:** Rendering `900+ FPS` instead of idling at `120 FPS` keeps the GPU actively drawing frames. On battery or fanless laptops, use an in-game FPS cap or VSync + JIT pacing when power/thermals matter.
- **Software telemetry scope:** Every latency and stall measurement in [`benchmarks/`](benchmarks/) comes from live Apple M4 Vulkan-layer call timings (`VK_LAYER_HEDGEHOG_macos_latency`) and per-frame timing logs, rather than physical mouse-switch-to-monitor photodiode capture (which remains future hardware validation).
- **macOS packaging realities:** Apps that link `libMoltenVK.dylib` directly bypass the Khronos Vulkan loader, and notarized Hardened Runtime apps enforce Library Validation against externally injected dylibs. That is why HedgehogWSI ships clean, opt-in upstream patches for MoltenVK, Mesa KosmicKrisp, and SDL3 rather than relying on fragile implicit-layer hacks.

---

## Plain-English Gamer Glossary

| Term | What It Actually Means |
|---|---|
| **WSI (Window System Integration)** | The bridge between a 3D graphics API (like Vulkan) and your operating system's window manager that hands finished frames from the GPU to your monitor. |
| **Vulkan & Metal** | Graphics APIs that let games talk to GPUs. Cross-platform games often use **Vulkan**; Apple Silicon Macs speak **Metal** natively. |
| **MoltenVK & Mesa KosmicKrisp** | Two Vulkan-on-Metal drivers for macOS. **MoltenVK** is Khronos's long-standing translation library; **Mesa KosmicKrisp** is Mesa's native NIR-to-MSL Vulkan driver built for Apple Silicon's Metal 4 pipeline. |
| **`CAMetalLayer` & `nextDrawable`** | macOS Core Animation's screen surface and its "give me a screen buffer" call. It holds at most 3 drawables; calling it directly from your game loop freezes the game whenever all 3 are busy. |
| **`FIFO` (VSync ON)** | First-In, First-Out presentation. Every rendered frame is shown in order on monitor refresh, giving zero screen tearing at a fixed refresh cadence. HedgehogWSI keeps `FIFO` strictly intact. |
| **`IMMEDIATE` & `MAILBOX` (Fast Sync)** | Low-latency present modes. **`IMMEDIATE`** submits right away without waiting for vertical blanking; **`MAILBOX`** stays vsync-aligned while letting the game overwrite older unshown frames so only the newest completed frame hits the screen. |
| **1% Lows** | The average framerate of your **slowest 1% of frames**. A game at 120 average FPS with bad 1% lows feels hitchy; high 1% lows mean consistently smooth aim and motion. |
| **JIT Frame Pacer** | *Just-In-Time* frame pacing (similar in spirit to NVIDIA Reflex / AMD Anti-Lag pacing). For VSync ON, it puts the wait *before* reading your mouse/keyboard so your clicks don't sit waiting inside a queue. |
| **Input-to-Photon Latency** | The total time from moving your mouse or pressing a key until the resulting pixel actually changes on your monitor. |

---

## Verified Apple M4 Benchmarks (4-Way Head-to-Head)

All numbers below were measured on live **Apple M4 Mac mini** hardware (10-core Apple M4 GPU, 16 GiB unified memory, GPU Family Metal 4 / Apple 9, macOS `27.2.1` `arm64`, 1080p @ 60 Hz display) using **completely standalone benchmarks and unmodified / open-source third-party Vulkan titles**. Identical-binary controls (`DECOUPLED=0`) matched stock drivers within `<0.1%` across every workload.

### 1. Throughput & 1% Lows: Stock vs. HedgehogWSI (MoltenVK `1.4.2` & Mesa KosmicKrisp `cad5ef5`)

| Workload (Uncapped `IMMEDIATE`) | Stock MoltenVK `1.4.2` | **HedgehogWSI MoltenVK** | Stock KosmicKrisp `cad5ef5` | **HedgehogWSI KosmicKrisp** | Highlight |
|---|---:|---:|---:|---:|---|
| **`hedgehogwsi-bench` 720p Windowed** | 120.0 FPS *(105.0 1% low)* | **880.7 FPS** *(640.9 1% low)* | 120.0 FPS *(104.3 1% low)* | **1,414.1 FPS** *(766.3 1% low)* | **11.78× FPS** (`100.9%` of offscreen ceiling) |
| **`hedgehogwsi-bench` 1050p Fullscreen** | 120.0 FPS *(108.1 1% low)* | **760.0 FPS** *(646.2 1% low)* | 120.0 FPS *(105.3 1% low)* | **842.3 FPS** *(559.2 1% low)* | **7.02× FPS** (`99.2%` of offscreen ceiling) |
| **`hedgehogwsi-bench` Heavy 4× Fill** | 118.5 FPS *(1050p, 105.0 1%)* | **256.8 FPS** *(1050p, 209.7 1%)* | 120.0 FPS *(720p ctrl, 105.4 1%)* | **486.5 FPS** *(720p, 256.9 1%)* | **2.17×** (MVK 1050p) / **4.05×** (KK 720p) |
| **`Quake3e` + `OpenArena 0.8.8` 720p** *(prebuilt binary)* | 120.0 FPS | **2,093.7 FPS** | *N/A*\* | *N/A*\* | **17.45× FPS** (zero recompilation) |
| **`Quake3e` + `OpenArena 0.8.8` 1080p FS** *(prebuilt binary)* | 120.0 FPS | **1,921.9 FPS** | *N/A*\* | *N/A*\* | **16.02× FPS** (zero recompilation) |
| **`vkQuake 1.37.0` + `LibreQuake` 720p `demo1`** | 120.0 FPS | **507.5 FPS** | 120.0 FPS | **945.6 FPS** | **7.88× FPS** (**1.86×** faster on KK vs. MVK) |
| **`vkQuake 1.37.0` + `LibreQuake` 1080p FS `demo1`** | 120.0 FPS | **339.6 FPS** | 120.0 FPS | **748.8 FPS** | **6.24× FPS** (**2.20×** faster on KK vs. MVK) |
| **`SaschaWillems` `deferred` (720p)** | 120.0 FPS *(105.5 1% low)* | **1,255.6 FPS** *(683.3 1% low)* | 120.0 FPS *(103.4 1% low)* | **1,139.4 FPS** *(887.2 1% low)* | **+29.8% higher 1% low** on KK vs. MVK |
| **`SaschaWillems` `instancing` (720p)** | 120.0 FPS *(107.2 1% low)* | **961.7 FPS** *(459.1 1% low)* | 120.0 FPS *(105.3 1% low)* | **895.5 FPS** *(603.5 1% low)* | **+31.5% higher 1% low** on KK vs. MVK |
| **`SaschaWillems` `shadowmapping` (720p)** | 120.0 FPS *(106.2 1% low)* | **3,172.9 FPS** *(839.8 1% low)* | 120.0 FPS *(105.0 1% low)* | **2,784.6 FPS** *(1,440.7 1% low)* | **23.2×-26.4× FPS**, **+71.6% 1% low** on KK |
| **`SaschaWillems` `pbrtexture` (720p)** | 120.0 FPS *(106.2 1% low)* | **2,810.5 FPS** *(1,099.4 1% low)* | 120.0 FPS *(105.1 1% low)* | **2,768.3 FPS** *(1,553.8 1% low)* | **23.1×-23.4× FPS**, **+41.3% 1% low** on KK |

*\*Honest upstream compatibility note: Prebuilt `Quake3e` uses legacy macOS `SDL2`, which requires the deprecated MoltenVK-only `VK_MVK_macos_surface` extension not exposed by Mesa KosmicKrisp (which uses modern `VK_EXT_metal_surface`). Bridging via `sdl2-compat`→SDL3 allows KosmicKrisp enumeration, after which `Quake3e` hits an identical upstream crash during device/swapchain init on stock unpatched KosmicKrisp `cad5ef5`.*

### 2. Stall Attribution, VSync JIT Pacer & Metal Validation

| Verification Metric (Live Apple M4) | Stock Driver | **HedgehogWSI** | Delta / Result |
|---|---:|---:|---|
| **MoltenVK `vkQueueSubmit` stall** (`hedgehogwsi-bench` 720p) | `6.507 ms` | **`0.030 ms`** | **217× lower submit stall** |
| **MoltenVK `vkQueueSubmit` stall** (`Quake3e` 720p, layer) | `5.362 ms` | **`0.080 ms`** | **67× lower submit stall** |
| **KosmicKrisp `vkAcquireNextImageKHR` stall** (`hedgehogwsi-bench`, layer) | `8.102 ms` | **`0.000155 ms`** (`155 ns`) | **52,274× lower acquire stall** |
| **KosmicKrisp `vkAcquireNextImageKHR` stall** (`vkQuake demo1`, layer) | `5.840 ms` | **`0.001 ms`** | **5,840× lower acquire stall** |
| **VSync ON (`FIFO`) + `libhedgehog` JIT Pacer (MoltenVK)** | `120.0 FPS`, `6.500 ms` post-input stall | **`119.9 FPS`, `1.807 ms` stall** (`6.396 ms` JIT sleep) | **-72.2% post-input stall** (FIFO intact) |
| **VSync ON (`FIFO`) + `libhedgehog` JIT Pacer (KosmicKrisp)** | `120.0 FPS`, `6.552 ms` post-input stall | **`119.7 FPS`, `2.176 ms` stall** (`5.996 ms` JIT sleep) | **-66.8% post-input stall** (FIFO intact) |
| **Metal API + GPU Shader Validation (`MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`)** | - | **4/4 MoltenVK + 6/6 KosmicKrisp PASS** | **0 errors**, **0 warnings**, ASan+UBSan **5/5 PASS** |

Full raw methodology, sweep tables, and BuildLab run IDs live in:
- [`benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md`](benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md): 4-way KosmicKrisp vs. MoltenVK head-to-head report
- [`benchmarks/third_party_games_m4_2026-12-12.md`](benchmarks/third_party_games_m4_2026-12-12.md): `Quake3e`, `vkQuake`, and `SaschaWillems/Vulkan` MoltenVK report
- [`benchmarks/apple_m4_2026-12-12.md`](benchmarks/apple_m4_2026-12-12.md): Controlled Phase 0 confounder sweep, JIT pacer, Metal validation, and ASan/UBSan report

---

## Repository Structure

| Path | Purpose |
|---|---|
| `include/hedgehogwsi/`, `src/` | **`libhedgehog`** standalone C11 SDK (`hwsi_pacer.h`, `hwsi_presenter.h`, `hwsi_input.h`) with native Metal 3 async presenter and macOS raw-input/QoS helpers. |
| `src/layer/` | **`VK_LAYER_HEDGEHOG_macos_latency`** explicit Vulkan layer for non-invasive per-stage stall attribution (`acquire` / `submit` / `present`), closed-loop pacing, and optional `VK_AMD_anti_lag` pre-input sleep. |
| `bench/` | **`hedgehogwsi-bench`** standalone Vulkan + SDL3 WSI benchmark and confounder sweep with JSON telemetry. |
| `upstream/moltenvk/` | Audited 2-commit `git format-patch` series against MoltenVK `5189f8de86` ([PR #2960](https://github.com/KhronosGroup/MoltenVK/pull/2960), [PR #2961](https://github.com/KhronosGroup/MoltenVK/pull/2961)) and `arm64`/`x86_64`/`universal` build script. |
| `upstream/dxmt/` | Local audited `git format-patch` series for DXMT v0.72 (`3d8d2aa`, D3D10/11 CrossOver 26.3 ABI) and HEAD (`f9bff57`, D3D11 + D3D12), plus a reproducible x64/x32 native Windows PE build script. |
| `upstream/kosmickrisp/` | Audited 3-commit bisectable `git format-patch` series against Mesa `cad5ef5553` (`MESA_VK_WSI_METAL_DECOUPLED=true` + zero-blit `MTLSharedEvent` handoff), RFC, and arm64 build script. |
| `upstream/sdl3/` | Local DCO-signed `git format-patch` series against SDL3 `9a8de4a` (capture-scoped mouse coalescing, `CGEvent` raw relative deltas, opt-in `QOS_CLASS_USER_INTERACTIVE`). |
| `tests/`, `tools/` | Unit/integration test suite (`ctest`), Apple M4 WSI torture harness (`m4_wsi_torture.cpp`), CrossOver 26+ bottle helper (`tools/crossover/`), and standalone Windows x64/x86 D3D9/D3D11/Vulkan A/B benchmarks (`win_d3d9_bench.cpp`, `win_d3d11_bench.cpp`, `win_vk_bench.cpp`). |
| `docs/`, `benchmarks/` | Architecture guide, benchmark methodology, upstream roadmap, infographic asset, and M4 hardware reports. |

---

## Quickstart

### 1. Build & Test `libhedgehog`, Vulkan Layer, and `hedgehogwsi-bench` (macOS or Linux)
```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

### 2. Run Standalone Offscreen Vulkan Benchmark
```bash
SDL_VIDEO_DRIVER=offscreen SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy \
  ./build/release/bench/hedgehogwsi-bench --mode offscreen --seconds 3 --json out/offscreen.json
```

### 3. Enable the Explicit Vulkan Stall-Attribution & Pacing Layer
```bash
VK_ADD_LAYER_PATH="$PWD/build/release" \
VK_LOADER_LAYERS_ENABLE=VK_LAYER_HEDGEHOG_macos_latency \
HEDGEHOGWSI_LAYER_TELEMETRY="$PWD/out/layer-telemetry.json" \
  ./your_vulkan_app
```

### 4. Build & Use Drop-In Patched `libMoltenVK.dylib` + DXMT (Apple Silicon macOS & CrossOver 26+)
```bash
# Native arm64 or universal (arm64 + x86_64 for Rosetta 2 / CrossOver 26+)
./upstream/moltenvk/build_moltenvk_macos.sh --arch universal --deployment-target 13.0

VK_DRIVER_FILES="$PWD/out/moltenvk-build/HedgehogMoltenVK_icd.json" \
MVK_CONFIG_DECOUPLED_PRESENTATION=1 \
  ./your_vulkan_app
```
For **CodeWeavers CrossOver 26+** bottles (zero edits to `/Applications/CrossOver.app`):
```bash
# Native Windows Vulkan; add --dx9 for DirectX 9/9Ex through WineD3D Vulkan
./tools/crossover/apply_crossover.sh --apply --bottle "MyBottle" \
  --backend moltenvk --dylib out/moltenvk-build/libMoltenVK.dylib

# DirectX 10/11 through patched DXMT (x64 shown; use --arch x32 for WoW64)
./upstream/dxmt/build_dxmt_macos.sh --arch both
./tools/crossover/apply_crossover.sh --apply --bottle "MyBottle" \
  --backend dxmt-async --dxmt-dir out/dxmt-build --arch x64 --game-dir "$GAME_DIR"

# Revert cleanly at any time:
./tools/crossover/apply_crossover.sh --revert --bottle "MyBottle"
```

Verified compact CrossOver 26.3.0 Apple M4 matrix (1280x720, Rosetta 2, uncapped rows use stock/control -> opt-in presenter):

| API / translation path | Verified result | Scope |
| --- | --- | --- |
| **DirectX 9/9Ex** through WineD3D Vulkan + patched MoltenVK 1.4.3 | x64 D3D9 `119.25 -> 5,063.18 FPS` (42.5x); x64 D3D9Ex `118.73 -> 4,575.68 FPS` (38.5x); x86 WoW64 `119.12 -> 5,307.46 FPS` (44.6x) | Zero extra Windows PE DLLs; `SyncInterval=1` untouched at `119.53 FPS` |
| **DirectX 10/11** through patched DXMT v0.72 async | x64 default `lat=3` `119.94 -> 757.21 FPS` (6.31x); `lat=8` `1,794.48 FPS` (14.96x); x86 WoW64 `119.74 -> 461.91 FPS` (3.86x) | `46/46` serial checks, `6/6` resizes, mode switch passed; `SyncInterval=1` untouched at `119.28 FPS` |
| **DirectX 10/11** through DXVK-macOS + patched MoltenVK 1.4.3 | `119.0 -> 3,380.4 FPS` | `SyncInterval=1` FIFO path remains `119.3 FPS` |
| **DirectX 12** through patched DXMT HEAD | D3D11 + D3D12 patch coverage at upstream pin `f9bff574266e135291e00099de2268738b1f72ce` | Architecture/review series only; no live D3D12 performance number is claimed |

Native Windows Vulkan in the same verified CrossOver environment jumps from `119.5 FPS` to **`5,913.7 FPS`** (`SingleQueue`) / **`7,883.0 FPS`** (`MTLEvent`). Omit `MVK_CONFIG_DECOUPLED_PRESENTATION`/`DXMT_ASYNC_PRESENT` or set them to `0` for stock synchronous behavior. See [`upstream/moltenvk/README.md`](upstream/moltenvk/README.md), [`upstream/dxmt/README.md`](upstream/dxmt/README.md), and [`tools/crossover/README.md`](tools/crossover/README.md).

### 5. Build & Use Drop-In Patched `libvulkan_kosmickrisp.dylib` (Apple Silicon macOS 26+ / Metal 4 SDK)
```bash
./upstream/kosmickrisp/build_kosmickrisp_macos.sh

VK_DRIVER_FILES="$PWD/out/kosmickrisp-build/HedgehogKosmicKrisp_icd.json" \
MESA_VK_WSI_METAL_DECOUPLED=true \
  ./your_vulkan_app
```
Omit `MESA_VK_WSI_METAL_DECOUPLED` or set it to `false` for 100% stock Mesa KosmicKrisp behavior. See [`upstream/kosmickrisp/README.md`](upstream/kosmickrisp/README.md) and [`upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md`](upstream/kosmickrisp/RFC_DECOUPLED_METAL_WSI.md).

---

## Further Technical Documentation

- [`tools/crossover/README.md`](tools/crossover/README.md): Non-destructive CrossOver 26+ bottle integration, DirectX 9/10/11 backend setup, DXVK-macOS setup, and verified M4 CrossOver A/B benchmarks
- [`upstream/dxmt/README.md`](upstream/dxmt/README.md): DXMT v0.72 and HEAD asynchronous latest-completed-frame presenter patches, reproducible macOS build, and verified D3D10/11 results
- [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md): Internal design of the decoupled presenter, JIT pacer, raw input, and Vulkan layer
- [`docs/BENCHMARK_METHODOLOGY.md`](docs/BENCHMARK_METHODOLOGY.md): Phase 0 confounder controls and measurement protocol
- [`docs/UPSTREAM_ROADMAP.md`](docs/UPSTREAM_ROADMAP.md): MoltenVK, Mesa KosmicKrisp, and SDL3 upstreaming plan
- [`upstream/sdl3/README.md`](upstream/sdl3/README.md): SDL3 macOS mouse coalescing, `CGEvent` deltas, and interactive QoS patches

---

## Credits & License

- **Originally Built For:** **[SHADOWFRAG](https://shadowfrag.com)** (extracted from our own engine and open-sourced for all macOS gamers and developers)
- **Author:** **Aleksandr Oreshkin**
- **Organization / Web:** **[CYBERFRACTURE.COM](https://cyberfracture.com)**
- **License:** **[MIT License](LICENSE)** (Copyright (c) 2026 Aleksandr Oreshkin / CYBERFRACTURE.COM)

External upstream projects referenced under `upstream/` (MoltenVK, DXMT, Mesa / KosmicKrisp, SDL3) and third-party benchmark suites remain the property of their respective authors under their own licenses.
