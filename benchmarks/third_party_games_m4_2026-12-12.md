# HedgehogWSI Third-Party Open-Source Vulkan Games & 3D Benchmarks (Apple M4)

Independent, zero-engine verification of HedgehogWSI's decoupled MoltenVK presenter (`MVK_CONFIG_DECOUPLED_PRESENTATION=1`) and explicit Vulkan telemetry layer (`VK_LAYER_HEDGEHOG_macos_latency`) on **three completely unrelated free open-source Vulkan projects** — with **zero game-engine dependencies**.

- **Date:** 2026-12-12 (UTC `2026-12-13T04:49:58Z` – `05:03:35Z`)
- **Hardware:** Apple M4 Mac mini (10-core Apple M4 GPU, 16 GiB unified memory, Metal 4)
- **OS & Display:** macOS 27.2.1 (`Build 26B131`, Darwin 27.2.0 `arm64`), 1920×1080 @ 60.00 Hz (`V226WL`, contents scale 1.0)
- **Drivers Compared:**
  - **Stock MoltenVK `1.4.2`:** Homebrew `/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json` (`driverVersion 10402`)
  - **Control (`DECOUPLED=0`):** Identical HedgehogWSI-built `libMoltenVK.dylib` (`5189f8de86`, `driverVersion 10403`) with `MVK_CONFIG_DECOUPLED_PRESENTATION=0`
  - **HedgehogWSI (`DECOUPLED=1`):** Same `libMoltenVK.dylib` with `MVK_CONFIG_DECOUPLED_PRESENTATION=1`
- **Reproducer Script:** [tools/m4_thirdparty_bench.py](../tools/m4_thirdparty_bench.py)
- **BuildLab Run IDs:** `20261213T044958Z-924a3142` (`vkQuake` + `Quake3e`), `20261213T050115Z-6cdddaa8` (`SaschaWillems/Vulkan`)

---

## 1. Quake3e (Unmodified Prebuilt macOS arm64 Vulkan Binary) + OpenArena 0.8.8

- **Engine:** Official prebuilt `quake3e-vulkan.aarch64` from `ec-/Quake3e` (zero source modifications, zero recompilation — pure drop-in `VK_DRIVER_FILES` swap)
- **Game Data:** Free GPLv2 `OpenArena 0.8.8` (`baseoa`, built-in `demo088-test1.dm_71`, **3,398 frames**)

| Configuration (`demo088-test1`, 3,398 frames) | Stock MoltenVK `1.4.2` | Control (`DECOUPLED=0`) | **HedgehogWSI (`DECOUPLED=1`)** | Speedup |
|---|---:|---:|---:|---:|
| **1280×720 Windowed (Uncapped)** | 120.0 FPS (28.3 s) | 120.0 FPS (28.3 s) | **2,093.7 FPS (1.62 s)** | **17.45×** |
| **1920×1080 Fullscreen (Uncapped)** | 120.0 FPS (28.3 s) | 120.0 FPS (28.3 s) | **1,921.9 FPS (1.77 s)** | **16.02×** |
| **1280×720 Windowed VSync (`r_swapInterval 1`, FIFO check)** | 120.0 FPS (28.3 s) | — | **120.0 FPS (28.3 s)** | **FIFO untouched** |

**Live `VK_LAYER_HEDGEHOG_macos_latency` Stall Attribution on Quake3e 720p (3,413 presented frames):**
- **Stock MoltenVK:** `acquire_mean = 0.027 ms`, **`submit_mean = 5.362 ms`** (`p99 = 8.040 ms`), `present_mean = 0.019 ms`
- **HedgehogWSI (`DECOUPLED=1`):** `acquire_mean = 0.009 ms`, **`submit_mean = 0.080 ms`** (`p99 = 0.185 ms`), `present_mean = 0.002 ms` (**67× lower submit stall**, **10× lower present call time**, `fifo_frame_count = 0`)

---

## 2. vkQuake 1.37.0 + LibreQuake v0.09-beta

- **Engine:** `Novum/vkQuake` `1.37.0` built against SDL3 + Khronos Vulkan Loader (`-lvulkan`, 80 SPIR-V shaders including compute lightmaps, 4× MSAA, 10-bit A2B10G10R10 color buffer, SSAO, indirect draws)
- **Game Data:** Free BSD-licensed `LibreQuake v0.09-beta` (`demo1` = 4,527 frames, `demo2` = 4,570 frames, `demo3` = 3,237 frames)
- **Benchmark Harness Notes:** Linked against Khronos Vulkan Loader with `VK_KHR_portability_enumeration`/`VK_KHR_portability_subset` so `VK_DRIVER_FILES` swaps cleanly; bypassed unfocused `SDL_Delay(16)` during `cls.timedemo` and auto-quit on timedemo end (applied identically across Stock, Control, and HedgehogWSI runs).

| Workload | Stock MoltenVK `1.4.2` | Control (`DECOUPLED=0`) | **HedgehogWSI (`DECOUPLED=1`)** | Speedup |
|---|---:|---:|---:|---:|
| **720p Windowed `demo1` (4,527 frames)** | 120.0 FPS (37.7 s) | 120.0 FPS (37.7 s) | **507.5 FPS (8.9 s)** | **4.23×** |
| **720p Windowed `demo2` (4,570 frames)** | 120.0 FPS (38.1 s) | 120.0 FPS (38.1 s) | **501.3 FPS (9.1 s)** | **4.18×** |
| **720p Windowed `demo3` (3,237 frames)** | 119.8 FPS (27.0 s) | 119.8 FPS (27.0 s) | **498.0 FPS (6.5 s)** | **4.16×** |
| **1080p Fullscreen `demo1` (4,527 frames)** | 120.0 FPS (37.7 s) | 120.0 FPS (37.7 s) | **339.6 FPS (13.3 s)** | **2.83×** |
| **720p Windowed VSync `demo3` (`vid_vsync 1`, FIFO check)** | 120.0 FPS (27.0 s) | — | **120.0 FPS (27.0 s)** | **FIFO untouched** |

---

## 3. SaschaWillems/Vulkan Modern 3D Rendering Suite (Unmodified Upstream)

- **Suite:** Unmodified `SaschaWillems/Vulkan` built with AppleClang 21 + Khronos Vulkan Loader (`-b -bw 2 -br 6 -bt` built-in 2 s warmup / 6 s timed benchmark with raw per-frame CSV output)

| 3D Scene (1280×720, 6 s measured) | Stock MoltenVK `1.4.2` | Control (`DECOUPLED=0`) | **HedgehogWSI (`DECOUPLED=1`)** | Speedup / Frame-Time Delta |
|---|---|---|---|---|
| **`deferred`** (MRT deferred shading + lights) | 120.0 FPS (105.5 1% low, 7.918 ms p50) | 120.0 FPS (105.5 1% low, 7.917 ms p50) | **1,255.6 FPS (683.3 1% low, 0.790 ms p50)** | **10.46× FPS**, **6.48× 1% low**, **−90.0% p50** |
| **`instancing`** (8,192 instanced 3D asteroids) | 120.0 FPS (107.2 1% low, 7.775 ms p50) | 120.0 FPS (107.3 1% low, 7.777 ms p50) | **961.7 FPS (459.1 1% low, 1.032 ms p50)** | **8.01× FPS**, **4.28× 1% low**, **−86.7% p50** |
| **`shadowmapping`** (real-time depth shadow maps) | 120.0 FPS (106.2 1% low, 7.831 ms p50) | 120.0 FPS (106.1 1% low, 7.835 ms p50) | **3,172.9 FPS (839.8 1% low, 0.311 ms p50)** | **26.44× FPS**, **7.91× 1% low**, **−96.0% p50** |
| **`pbrtexture`** (PBR + IBL textured 3D model) | 120.0 FPS (106.2 1% low, 7.818 ms p50) | 120.0 FPS (106.6 1% low, 7.819 ms p50) | **2,810.5 FPS (1,099.4 1% low, 0.333 ms p50)** | **23.42× FPS**, **10.35× 1% low**, **−95.7% p50** |

---

## Key Conclusions

1. **Zero regression when disabled:** Across all 11 uncapped third-party workloads, identical-binary Control (`DECOUPLED=0`) matches Stock MoltenVK `1.4.2` within `< 0.1%`.
2. **FIFO VSync strictly untouched:** Both `Quake3e` (`r_swapInterval 1`) and `vkQuake` (`vid_vsync 1`) produce identical frame timing with `DECOUPLED=1` enabled, proving FIFO semantics are preserved.
3. **Works on unmodified third-party binaries:** `Quake3e` (`quake3e-vulkan.aarch64`) and all four `SaschaWillems/Vulkan` 3D scenes ran unmodified and jumped **8.0×–26.4×** in throughput and **4.3×–10.4×** in 1% lows simply by pointing `VK_DRIVER_FILES` at HedgehogWSI's patched MoltenVK ICD with `MVK_CONFIG_DECOUPLED_PRESENTATION=1`.
4. **Mesa KosmicKrisp follow-up:** Full Stock vs. HedgehogWSI-Patched Mesa KosmicKrisp (`MESA_VK_WSI_METAL_DECOUPLED=1`) Apple M4 validation and 4-way comparison against MoltenVK are now published in [kosmickrisp_vs_moltenvk_m4_2026-12-12.md](kosmickrisp_vs_moltenvk_m4_2026-12-12.md).
