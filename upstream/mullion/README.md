# Mullion Direct3D 10 / 11 / 12 & NVIDIA Reflex Integration Guide

This directory documents the HedgehogWSI-inspired upstream contribution stack
for [dttdrv/mullion](https://github.com/dttdrv/mullion) (Direct3D 10, 11, and
12 on Apple Silicon Metal 3 and Metal 4).

> **License Firewall:** HedgehogWSI is MIT-licensed; Mullion is
> LGPL-2.1-or-later. In compliance with both licenses and Mullion's
> `CONTRIBUTING.md`, **no Mullion source code, LGPL patches, or built Mullion
> DLLs are bundled in this repository.** This document summarizes the
> architecture, standalone MIT benchmark tooling (`tools/win_d3d12_bench.cpp`
> and `tools/win_d3d11_bench.cpp`), and live Apple M4 verification results for
> the 5-PR upstream series developed cleanly inside a separate Mullion checkout.

---

## Pinned Upstream Base & 5-PR Stack

- **Upstream pin:** `dttdrv/mullion` `main` @ `4d35122a43558b886f0f1cd1afcaf8e724bad662`
- **ABI / Bridge constraint:** Zero changes to `src/winemetal/` and zero changes
  to `src/mullion/mullion_command.metal`. All cross-DLL communication between
  `nvapi64.dll` and `d3d11.dll` / `d3d12core.dll` goes through a plain POD + COM
  interface (`IMTLReflexDevice`) without linking `libmullion` into `nvapi64.dll`.
- **Opt-in posture:** Both new runtime features default to **OFF**
  (`dxgi.asyncPresent = False` and `dxgi.reflexPacing = False` in `mullion.conf`),
  giving zero behavioral change when disabled and preserving `SyncInterval >= 1`
  VSync pacing, `kPresentLatency = 3` backpressure, MetalFX spatial scaling,
  and GPU capture intact.

| PR | Scope | Key Controls & Tests |
| --- | --- | --- |
| **PR 1** | Extract `Presenter::encodeCommandsToTarget<CommandBuffer>()` (Metal 3 & Metal 4) and add `diag::profile` `"drawable"` wait spans in D3D12 | `tests/d3d12/d3d12_drawable_profile.cpp`, `tests/d3d12/d3d12_profile.cpp`, `tools/mullion-diag`, fault patch `tests/breaks/d3d12_drawable_profile.patch` |
| **PR 2** | Shared GPU-safe `AsyncPresentRing` + `AsyncPresenter` worker (bounded 4-5 private Metal texture ring, latest-completed supersession, `ready_serial`-first backpressure, passthrough reuse of `vs_present_quad`/`fs_present_quad`) + D3D10/11 wiring | `dxgi.asyncPresent = False` / `MULLION_ASYNC_PRESENT=1`, strictly `SyncInterval == 0` (`after == 0.0`); `tests/host/async_present_ring.cpp` (100,901 checks), `tests/d3d11/d3d11_async_present.cpp`, fault patch `tests/breaks/d3d11_async_present.patch` |
| **PR 3** | Wire D3D12 Metal 3 & Metal 4 (`MTLD3D12SwapChain` + `MTLD3D12CommandQueueImpl<Metal4>`) into `AsyncPresenter` with Metal 4 global residency registration, ordered `MTL4CommandQueue::signalEvent` under `mutex_commit_`, `ResizeBuffers1` multi-queue, MetalFX scaling, and preserved `kPresentLatency = 3` finish-thread `present_semaphore_` release | `tests/d3d12/d3d12_async_present.cpp` (shader-free), fault patch `tests/breaks/d3d12_async_present.patch` |
| **PR 4** | Shared pure-C++20 `ReflexState` 64-frame telemetry core + `IMTLReflexDevice` COM bridge + real Metal 3 / Metal 4 / D3D11 GPU completion timestamps via ordered feedback settlement (zero extra Metal 4 `waitUntilCompleted()` before semaphore release) + all 8 NVAPI Reflex entry points + Frame Generation / out-of-band queue isolation | `MULLION_ENABLE_NVEXT=1`; `tests/host/reflex_state.cpp`, `tests/nvapi/nvapi_reflex.cpp`, fault patch `tests/breaks/nvapi_reflex.patch` |
| **PR 5** | Opt-in `NvAPI_D3D_Sleep()` 4-regime pre-input pacing control law (FPS cap, GPU-bound low-latency delay, CPU-bound zero delay, VSync pacing + wait-credit deduction + Frame Generation bypass) + precision Wine sleep (`CreateWaitableTimerExW(HIGH_RESOLUTION)` coarse wait + short QPC tail) + `bLowLatencyBoost` QoS boost strictly outside all locks | `dxgi.reflexPacing = False` / `MULLION_REFLEX_PACING=1`; `tests/host/reflex_pacing.cpp`, `tests/nvapi/nvapi_reflex_pacing.cpp`, fault patch `tests/breaks/nvapi_reflex_pacing.patch` |

---

## Verified Apple M4 Results

> **Methodology**
>
> FPS and 1% Low FPS in the D3D11 and D3D12 tables measure producer
> `Present()` submission throughput. They do not measure physical scanout.
> With the screen unlocked in windowed immediate mode, `SyncQPCTime` rates
> around 330-358 Hz reflect WindowServer compositor latches. The panel
> still refreshes at **60.00 Hz**.

The Mullion benchmarks ran on an **Apple M4 Mac mini** (10-core
Apple M4 GPU, 16 GiB unified memory, GPU Family Metal 4 / Apple 9, ARM64X
Mullion build running under Wine 12).

### 1. Direct3D 11 (`tools/win_d3d11_bench.cpp`, 1280x720, `FLIP_DISCARD`, `SyncInterval=0`, `fill-passes=1`, `resize-stress=2`, `verify-serial=1`)

| Mode | FPS | 1% Low FPS | Frame p50 | Frame p99 | Present Mean | Present p99 | Verified Serials |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Stock (`MULLION_ASYNC_PRESENT=0`) | `119.64` | `54.37` | `8.545 ms` | `17.658 ms` | `7.632 ms` | `15.287 ms` | `12/12` (`0` mismatches) |
| **AsyncPresenter (`MULLION_ASYNC_PRESENT=1`)** | **`6,327.96`** (**52.9x**) | **`1,205.97`** (**22.2x**) | **`0.170 ms`** | **`0.643 ms`** | **`0.128 ms`** | **`0.485 ms`** | **`632/632`** (`0` mismatches) |
| **AsyncPresenter + Waitable + Mode-Switch** | **`1,730.87`** | **`189.11`** | **`0.515 ms`** | **`0.948 ms`** | **`0.532 ms`** | **`0.882 ms`** | `mode_switch_sync1=122.33 FPS` |

### 2. Direct3D 12 Metal 4 & Metal 3 (`tools/win_d3d12_bench.cpp`, 1280x720, 3 buffers, `SyncInterval=0`, `fill-passes=2`, `resize-stress`, `verify-pixels`)

| Backend & Mode | FPS | Frame Mean | Frame p50 | Frame p95 | Frame p99 | Resizes / Pixels |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| **Metal 4** Stock (`MULLION_ASYNC_PRESENT=0`) | `118.96` | `8.406 ms` | `9.183 ms` | `15.122 ms` | `28.290 ms` | `7` / `passed` |
| **Metal 4 AsyncPresenter (`MULLION_ASYNC_PRESENT=1`)** | **`2,608.42`** (**21.9x**) | **`0.383 ms`** | **`0.177 ms`** | **`0.548 ms`** | `9.142 ms` *(resize)* | `7` / `passed` |
| **Metal 4 AsyncPresenter + Waitable** (`resizes=0`) | **`2,698.57`** (**22.7x**) | **`0.370 ms`** | **`0.340 ms`** | **`0.572 ms`** | **`0.683 ms`** | `0` / `passed` |
| **Metal 3** Stock (`MULLION_ASYNC_PRESENT=0`) | `119.73` | `8.351 ms` | `9.114 ms` | `14.475 ms` | `25.005 ms` | `7` / `passed` |
| **Metal 3 AsyncPresenter (`MULLION_ASYNC_PRESENT=1`)** | **`2,580.09`** (**21.6x**) | **`0.387 ms`** | **`0.163 ms`** | **`0.534 ms`** | `9.494 ms` *(resize)* | `7` / `passed` |
| **Metal 3 AsyncPresenter + Waitable** (`resizes=0`) | **`2,520.48`** (**21.1x**) | **`0.396 ms`** | **`0.377 ms`** | **`0.586 ms`** | **`0.712 ms`** | `0` / `passed` |

### 3. Mullion Native `d3d12_perf_probe.exe present` (200 frames, Apple M4)

| Backend & Mode | CPU Mean | CPU Median | CPU p95 | CPU Max | GPU Mean |
| --- | ---: | ---: | ---: | ---: | ---: |
| **Metal 4** Stock (`MULLION_ASYNC_PRESENT=0`) | `8.321 ms` | `9.020 ms` | `13.427 ms` | `16.146 ms` | `0.673 ms` |
| **Metal 4 AsyncPresenter (`MULLION_ASYNC_PRESENT=1`)** | **`0.257 ms`** (**32.4x**) | **`0.243 ms`** | **`0.411 ms`** | **`0.737 ms`** | **`0.330 ms`** |
| **Metal 3** Stock (`MULLION_ASYNC_PRESENT=0`) | `8.361 ms` | `9.140 ms` | `13.463 ms` | `15.236 ms` | `0.700 ms` |
| **Metal 3 AsyncPresenter (`MULLION_ASYNC_PRESENT=1`)** | **`0.252 ms`** (**33.2x**) | **`0.231 ms`** | **`0.476 ms`** | **`0.967 ms`** | **`0.411 ms`** |

Stock parity when `MULLION_ASYNC_PRESENT=0` is within `< 0.7%` of unmodified
upstream Mullion (`8.38 ms` baseline).

### 4. NVIDIA Reflex Telemetry & Precision Sleep Pacing (`MULLION_ENABLE_NVEXT=1`)

| Test / Measurement (Apple M4 Wine 12) | Measured Result |
| --- | --- |
| Raw Wine `Sleep(2 ms)` baseline overshoot (200 samples) | `p50 = 11.796 ms`, `p99 = 16.030 ms` |
| Wine `CreateWaitableTimerExW(HIGH_RESOLUTION)` 2 ms overshoot (200 samples) | `p50 = 0.539 ms`, `p99 = 0.560 ms`, `max = 0.567 ms` |
| **`NvAPI_D3D_Sleep` @ `8.333 ms` target (D3D12 Metal 4, 30 calls)** | **`242.625 ms` total**, **median `8.333 ms`** (`0.000 ms` error), Frame Generation bypass verified |
| **`NvAPI_D3D_Sleep` @ `8.333 ms` target (D3D11, 30 calls)** | **`242.616 ms` total**, **median `8.333 ms`** (`0.000 ms` error), Frame Generation bypass verified |
| **`NvAPI_D3D_Sleep` @ `8.333 ms` target (D3D12 Metal 3, 30 calls)** | **`242.617 ms` total**, **median `8.334 ms`** (`+0.001 ms` error), Frame Generation bypass verified |
| **`nvapi_reflex.exe` (D3D11 + D3D12 Metal 4, Metal 3 & AsyncPresent=1)** | `0 wrong results` under `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1` (64-frame history, real GPU times, OOB/FG isolation) |

### 5. Metal Validation & Fault Injection Gates

- All host unit tests pass on both Linux GCC and native macOS AppleClang with
  `-std=c++20 -Wall -Wextra -Werror`: `host_async_present_ring` (`100,901`
  checks), `host_reflex_state`, `host_reflex_pacing`, and `config_keys.py`
  (`5` config-name checks).
- Every PR includes a dedicated fault-injection patch under `tests/breaks/`
  (`d3d12_drawable_profile.patch`, `d3d11_async_present.patch`,
  `d3d12_async_present.patch`, `nvapi_reflex.patch`,
  `nvapi_reflex_pacing.patch`), each verified on Apple M4 to fail
  deterministically when applied and pass cleanly after revert.
- All D3D11, D3D12 (Metal 4 and Metal 3), DXGI, and NVAPI GPU tests passed with
  `0 wrong results` under `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`.

---

## v0.6.0 Display-Timing Findings & Mode Trade-Offs

In the [unlocked Apple M4 native Metal benchmark](../../benchmarks/displayed_scanout_and_copy_overhead_m4_2026-12-22.md),
direct rendering had lower median input-to-display latency under heavy GPU
load (64 passes, `d=2`). Both direct modes used **0 extra copies and 0 MB
of ring VRAM**. The uncapped asynchronous latest-completed-frame presenter
used a 14.06 MB ring and copied each selected frame to a drawable.

| Mode | Direct input p50 | Async input p50 | Async GPU copy |
| --- | --- | --- | ---: |
| VSync | `direct-vsync-paced` 34.23 ms | `async-mailbox` 40.60 ms | 1.487 ms |
| Immediate | `direct-immediate` 10.15 ms | `async-immediate` 15.18 ms | 1.561 ms |

These results support keeping `dxgi.asyncPresent` **off by default**.
Opt in for CPU-bound, high-FPS titles using `SyncInterval=0` to keep the
producer responsive during drawable waits. For GPU-bound DirectX 10/11/12
games, prefer Reflex pre-input pacing (PRs 4 and 5, coordinated with
[#663](https://github.com/dttdrv/mullion/issues/663)) to reduce latency.

**Drawable queue depth.** In light `direct-vsync`, reducing
`CAMetalLayer.maximumDrawableCount` from `d=3` to `d=2` cut median
submit-to-display latency from 48.86 to 32.21 ms, saving **16.65 ms**
(one vblank at 60 Hz). Mullion's `WMTLayerProps` leaves the macOS default
of 3 in place. Changing it is a separate follow-up outside PRs 1-5, which
leave the `winemetal` ABI unchanged.

**Dropped frames.** Mullion's `winemetal_unix.c` already checks
`drawable.presentedTime` before recording a timestamp. A value of `0.0`
indicates a dropped frame and never generates a synthetic display time.

**Upstream coordination.** [RFC #666](https://github.com/dttdrv/mullion/issues/666)
outlines the stack. PR 1 opened as [#677](https://github.com/dttdrv/mullion/pull/677).
The async design aligns `present_id` with submitted frames per
[#669](https://github.com/dttdrv/mullion/issues/669) and preserves queued
frames when `SetColorSpace1` or a resize triggers `LayerChanged`.

---

## Reproducing D3D12 Benchmarks With `tools/win_d3d12_bench.cpp`

HedgehogWSI includes a zero-dependency MIT C++20 Win32 Direct3D 12 benchmark
at [`../../tools/win_d3d12_bench.cpp`](../../tools/win_d3d12_bench.cpp) that
dynamically loads `d3d12.dll`, `dxgi.dll`, and `d3dcompiler_47.dll`:

```bash
x86_64-w64-mingw32-g++ -O2 -std=c++20 -Wall -Wextra -static \
  tools/win_d3d12_bench.cpp -o win_d3d12_bench.exe -luser32 -lgdi32

# Stock control vs. opt-in AsyncPresenter on Metal 4 or Metal 3:
MULLION_D3D12_METAL4=1 MULLION_ASYNC_PRESENT=0 wine win_d3d12_bench.exe \
  --frames 300 --warmup 30 --sync-interval 0 --fill-passes 2 --resize-stress --verify-pixels
MULLION_D3D12_METAL4=1 MULLION_ASYNC_PRESENT=1 wine win_d3d12_bench.exe \
  --frames 300 --warmup 30 --sync-interval 0 --fill-passes 2 --resize-stress --verify-pixels
```
