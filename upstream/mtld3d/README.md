# mtld3d zero-copy single-queue latest-frame presenter patch

This directory contains an independently reviewable HedgehogWSI `git format-patch`
for [athei/mtld3d](https://github.com/athei/mtld3d) (open-source, zlib-licensed
Rust Direct3D 9, Direct3D 9Ex, and Direct3D 8 on Apple Metal by Alexander
Theissen), plus a reproducible macOS build script. The patch adds a strictly
opt-in **zero-copy single-queue latest-frame presenter** for 32-bit `i686` and
64-bit `ARM64X` Windows workloads on Apple Silicon.

## Patch overview

| Item | Value |
| --- | --- |
| Upstream repository | [`athei/mtld3d`](https://github.com/athei/mtld3d) |
| Upstream pin | `19efe9cec6632602e7e5a94e6f2ac409082988fa` (`v0.19.1`) |
| Patch file | `patches/0001-mtld3d-add-opt-in-immediate-latest-presenter.patch` |
| Diff footprint | 26 files, `+1313` / `-130` lines |
| Target APIs & arches | Direct3D 9, Direct3D 9Ex, Direct3D 8 (`i686` 32-bit and `ARM64X` 64-bit) |

## Architecture

The presenter is deliberately **not** described as wait-free and does not alter
VSync or paced presentation semantics. It implements opt-in **zero-copy
single-queue latest-frame supersession** with a **post-`nextDrawable`
late-latch**, reusing `mtld3d`'s existing presentation machinery rather than
bolting on a separate Metal stack:

- **Zero extra runtime infrastructure:** `0` new threads, `0` new
  `MTLCommandQueue`s, `0` extra VRAM texture rings, `0` extra 32-bit guest
  virtual address space, and `0` steady-state per-frame blits.
- **Reuses `mtld3d`'s existing pipeline:** builds directly on `mtld3d`'s
  existing 4-slot snapshot ring, presenter thread, single Metal command queue,
  upscale cache, and color/gamma pipeline.
- **Latest-frame supersession on the producer side:** when opted in for an
  eligible uncapped `SyncInterval == 0` present, newer completed frames
  supersede older unpresented slots in the existing 4-slot snapshot ring instead
  of stalling the game's `Present()` path behind Core Animation's 3-drawable
  limit.
- **Post-`nextDrawable` late-latch on the presenter side:** once the existing
  presenter thread acquires a `CAMetalDrawable` from `CAMetalLayer`, it latches
  the freshest completed snapshot available at that moment and encodes directly
  through the existing single Metal command queue, upscale cache, and
  color/gamma pipeline without an extra intermediate copy/blit pass.
- **Clean lifetime and reset handling:** device resets (including legacy non-Ex
  `IDirect3DDevice9::Reset()` and D3D9Ex `ResetEx()`), swapchain resize, and
  teardown synchronize cleanly with the presenter thread so no stale slot or
  drawable is referenced across a reset.

## Strict opt-in and bypass preservation

The presenter is **OFF by default** (`present.immediateLatest = false`). It is
enabled only when explicitly configured via:

- `mtld3d.conf`:
  ```ini
  present.immediateLatest = true
  ```
- or the environment variable:
  ```bash
  MTLD3D_CONFIG="present.immediateLatest=true"
  ```

Even when `present.immediateLatest = true` is active, the following paths
remain completely untouched on `mtld3d`'s stock presentation path:

- VSync (`SyncInterval >= 1`)
- `present.maxFps` frame-rate limiting
- `present.clock` paced presentation
- `COPY` swap effects (`D3DSWAPEFFECT_COPY`)
- Sub-rect and window-override presents (`pSourceRect`, `pDestRect`,
  `hDestWindowOverride`)
- Metal GPU capture sessions

Benchmark FPS numbers below measure producer-side presentation throughput
unlocked by removing the Core Animation drawable stall. Superseded frames are
intentionally not displayed; use VSync, `present.maxFps`, or `present.clock`
when power, thermals, or paced scanout matter more than uncapped throughput.

## Reproducible macOS build

From the repository root on Apple Silicon macOS:

```bash
./upstream/mtld3d/build_mtld3d_macos.sh
```

The script clones upstream `athei/mtld3d` at
`19efe9cec6632602e7e5a94e6f2ac409082988fa` into a repository-local workspace
under `.cache/`, applies
`patches/0001-mtld3d-add-opt-in-immediate-latest-presenter.patch`, builds the
release bundle (`make PROD=1 bundle`), and writes build outputs under `out/`
inside this repository.

## Installation and compatibility requirements

> **Platform and Wine architecture requirement:** `mtld3d` requires **Apple
> Silicon**, **macOS 26.4+** (**Mach9 v0.8.0** requires **macOS 27**), and an
> **arm64 Wine** runtime (`aarch64-unix`). Standard **CrossOver 26.3**
> Intel/Rosetta `x86_64` bottles cannot load `mtld3d.so`; for CrossOver 26.3
> Rosetta bottles, use
> [`tools/crossover/apply_crossover.sh --backend moltenvk --dx9`](../../tools/crossover/README.md)
> instead.

### Mach9 v0.8.0+ (builtin route)

Mach9 v0.8.0+ runs an arm64 Wine (`aarch64-unix`) environment where `mtld3d`
can be installed via the builtin DLL/unixlib route:

1. Place the built `mtld3d` bundle binaries (`d3d9.dll`, `d3d8.dll`,
   `mtld3d.dll`, `mtld3d.so`, and any `prefix-markers` stubs needed for an
   existing prefix) in the Mach9 Wine library tree according to `mtld3d`'s
   bundled `INSTALL.md` builtin instructions.
2. Enable the opt-in presenter per launch or in `mtld3d.conf`:
   ```bash
   MTLD3D_CONFIG="present.immediateLatest=true" wine your_game.exe
   ```

### CrossOver Preview arm64 bottles (native-override + `WINEDLLPATH` route)

For CrossOver Preview arm64 (`aarch64-unix`) bottles, follow `mtld3d`'s bundled
`INSTALL.md` native-override + `WINEDLLPATH` route:

1. Copy `wine/` (`mtld3d.dll`, `mtld3d.so`, etc.) into a bottle directory,
   install the `prefix-markers` stubs into `syswow64`/`system32`, and point
   `WINEDLLPATH` at that directory as documented in `mtld3d`'s bundled
   `INSTALL.md`.
2. Configure native DLL overrides for `d3d9` (and `d3d8` when running Direct3D 8
   titles) in the bottle, rather than relying on Rosetta `x86_64` wine loaders.
3. Enable `present.immediateLatest = true` in `mtld3d.conf` or via
   `MTLD3D_CONFIG="present.immediateLatest=true"`.

## Verified Apple M4 gate results

All upstream quality, unit, end-to-end, and production bundle gates were
verified on live Apple M4 hardware:

| Gate | Result | Scope |
| --- | --- | --- |
| `make check` | **PASS** | Clippy `nursery` + `pedantic` (`-D warnings`) across `host`, `i686`, `ARM64X`, `native-d3d`, and `PERF=1`; `make audit` clean across 723 files; `make doc` clean |
| `make test-unit` | **PASS** | Full Rust unit test suite |
| End-to-end suite (Apple Main Thread Checker) | **214/214 PASS** | `69/69` native `libd3d9.dylib` + `81/81` 32-bit `i686` + `64/64` 64-bit `ARM64X` (including 3 new `present_latest::` tests) |
| `make PROD=1 bundle` | **PASS** | Fat LTO, `NDEBUG`, `production-assert-gate`, `EXPORT_ORDINAL_GATE`, and `D3D_VERSION_GATE` |

## Verified Apple M4 live A/B benchmarks (18 cases)

All 18 cases below were measured on live Apple M4 hardware at `1280x720` under
**Mach9 v0.8.0** arm64 Wine using the `PROD=1` release bundle (`0.5s` warmup +
`2.5s` measured window) with `tools/win_d3d9_bench.cpp` compiled for 32-bit
`x86` and 64-bit `x64`.

**Honest methodology note:** Because the lab Mac mini GUI session was
screen-locked during the unattended run, `debug.presentOccluded=true` was
passed identically to both the A (stock) and B (patched) arms. Stock control
arms locked to the exact Core Animation 3-drawable `119.94 FPS` / `8.22 ms`
`Present()` ceiling, confirming the Core Animation presentation bottleneck was
fully active in the control arm, and all 18 runtime logs completed with zero
errors, zero warnings, and zero panics.

### 1. 32-bit x86 D3D9 / D3D9Ex throughput and reset stress

| Case | Configuration | Arm | FPS | Speedup | 1% Low | `f_p50` | `Present()` Mean | `Present()` P99 | Verification |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| 1 | 32-bit x86 D3D9 `DISCARD` (`lat=auto`) | Stock | `119.94` | - | `75.29` | `9.009 ms` | `8.236 ms` | `12.832 ms` | Stock 3-drawable ceiling |
| 2 | 32-bit x86 D3D9 `DISCARD` (`lat=auto`) | **Patched** | **`8,594.18`** | **71.7x** | **`274.89`** | **`0.071 ms`** | **`0.093 ms`** | **`0.425 ms`** | Uncapped `SyncInterval=0` |
| 3 | 32-bit x86 D3D9 `DISCARD` (`maxFrameLatency=1`) | **Patched** | **`6,205.19`** | **51.7x** | **`329.91`** | **`0.130 ms`** | **`0.134 ms`** | **`0.495 ms`** | Tightest latency bound |
| 4 | 32-bit x86 D3D9Ex `FLIPEX` | Stock | `119.89` | - | `78.53` | `9.161 ms` | `8.219 ms` | `12.354 ms` | Stock 3-drawable ceiling |
| 5 | 32-bit x86 D3D9Ex `FLIPEX` | **Patched** | **`8,567.29`** | **71.5x** | **`365.79`** | **`0.081 ms`** | **`0.093 ms`** | **`0.447 ms`** | Ex swapchain path |
| 6 | 32-bit x86 legacy D3D9 `--reset-stress 4` | Stock | `114.51` | - | `15.77` | - | - | - | `4/4` live `Reset()` cycles passed |
| 7 | 32-bit x86 legacy D3D9 `--reset-stress 4` | **Patched** | **`8,611.51`** | **75.2x** | **`277.79`** | - | - | - | `4/4` live `Reset()` cycles passed |
| 8 | 32-bit x86 D3D9Ex `--reset-stress 4` | **Patched** | **`7,918.84`** | - | **`278.67`** | - | **`0.102 ms`** | - | `4/4` live `ResetEx()` cycles passed |

### 2. 32-bit x86 heavy GPU-bound `--fill-passes 64`

| Case | Configuration | Arm | FPS | Speedup | 1% Low | 1% Low Gain | `Present()` Mean | `Present()` P99 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 9 | 32-bit x86 `--fill-passes 64` | Stock | `119.75` | - | `40.57` | - | `7.890 ms` | `12.371 ms` |
| 10 | 32-bit x86 `--fill-passes 64` (`lat=1`) | **Patched** | **`4,340.59`** | **36.2x** | **`889.08`** | **21.9x** | **`0.142 ms`** | **`0.378 ms`** |
| 11 | 32-bit x86 `--fill-passes 64` (`lat=3`) | **Patched** | **`6,595.52`** | **55.1x** | **`354.07`** | **8.7x** | **`0.063 ms`** | **`0.268 ms`** |

### 3. 64-bit x64 ARM64X D3D9 / D3D9Ex throughput

| Case | Configuration | Arm | FPS | Speedup | 1% Low | `f_p50` | `Present()` Mean | `Present()` P99 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 12 | 64-bit x64 ARM64X D3D9 `DISCARD` | Stock | `119.94` | - | `79.83` | `9.106 ms` | `8.222 ms` | `12.233 ms` |
| 13 | 64-bit x64 ARM64X D3D9 `DISCARD` | **Patched** | **`8,111.17`** | **67.6x** | **`225.52`** | **`0.070 ms`** | **`0.102 ms`** | **`0.486 ms`** |
| 14 | 64-bit x64 ARM64X D3D9Ex `FLIPEX` | Stock | `119.99` | - | `62.85` | `8.803 ms` | `8.215 ms` | `12.845 ms` |
| 15 | 64-bit x64 ARM64X D3D9Ex `FLIPEX` | **Patched** | **`7,943.05`** | **66.2x** | **`274.33`** | **`0.078 ms`** | **`0.104 ms`** | **`0.504 ms`** |

### 4. Strict paced controls (32-bit x86 with `present.immediateLatest=true`)

These controls verify that enabling `present.immediateLatest=true` never
bypasses VSync or explicit frame pacing:

| Case | Paced control | FPS | 1% Low | `f_p50` | `Present()` Mean | Verification |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| 16 | `--sync-interval 1` (VSync) | `60.00` | `59.45` | `16.667 ms` | `16.558 ms` | VSync untouched |
| 17 | `present.maxFps=60` | `60.00` | `59.26` | `16.665 ms` | `16.559 ms` | `maxFps` pacing untouched |
| 18 | `present.clock=60` | `60.00` | `59.91` | `16.667 ms` | `16.541 ms` | `clock` pacing untouched |

## Attribution and license

- Upstream **[`athei/mtld3d`](https://github.com/athei/mtld3d)** is
  Copyright (c) 2026 **Alexander Theissen** and is distributed under the
  **zlib License**.
- HedgehogWSI's patch under `patches/` follows `mtld3d`'s `CONTRIBUTING.md`
  rules and is maintained as a clean, independently reviewable
  `git format-patch` diff in upstream `mtld3d`'s own Rust idioms.
