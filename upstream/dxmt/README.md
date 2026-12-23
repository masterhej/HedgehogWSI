# DXMT asynchronous latest-completed-frame presenter patches

This directory contains independently reviewable HedgehogWSI `git format-patch`
series for [DXMT](https://github.com/3Shain/dxmt), plus a reproducible macOS
build script for the CrossOver 26.3-compatible v0.72 ABI. The patches add a
strictly opt-in **asynchronous latest-completed-frame presenter** for DirectX
10/11 and, in the HEAD series, DirectX 12.

In keeping with upstream DXMT's contribution policy, these patches are
maintained as local HedgehogWSI patches. They have **not** been submitted as
AI-generated upstream pull requests. Each patch is intended to be reviewed as a
plain `git format-patch` diff in upstream DXMT's own idioms.

## Patch series

| Patch | Upstream pin | Coverage | ABI posture |
| --- | --- | --- | --- |
| `patches/v0.72/0001-dxmt-add-opt-in-async-latest-frame-presenter.patch` | `3d8d2aa15564401cbc978014950b14aa87c686c0` | D3D10/D3D11 on DXMT v0.72 **(frozen maintenance pin)** | Matches CrossOver 26.3's exact 126-export `winemetal.dll` ABI with zero new `winemetal.dll` exports and zero COM/vtable layout changes |
| `patches/head/0001-dxmt-add-opt-in-async-latest-frame-presenter-d3d11-d3d12.patch` | `f9bff574266e135291e00099de2268738b1f72ce` | D3D11 and D3D12 on legacy DXMT HEAD **(superseded)** | Superseded by the active 5-PR upstream series targeting [dttdrv/mullion](../mullion/README.md) (Direct3D 10/11/12 on Metal 3 & Metal 4 + NVIDIA Reflex telemetry & pacing) |

The v0.72 series is **frozen** as the validated CrossOver 26.3 compatibility
path because CrossOver's built-in `winemetal.dll`/`winemetal.so` pair is
preserved unchanged. The `patches/head/` series is **superseded** by active
Direct3D 10/11/12 Metal 3 & Metal 4 development for
[`dttdrv/mullion`](../mullion/README.md), where live Apple M4 D3D11 and D3D12
Metal 4 / Metal 3 async presentation and NVIDIA Reflex telemetry & pacing have
been validated end-to-end. No DirectX 12 performance result is claimed for the
archived DXMT HEAD patch; the live CrossOver numbers below are the verified
v0.72 D3D10/D3D11 results.

## Architecture

The presenter is deliberately **not** described as wait-free and does not alter
VSync semantics. It is a bounded, mutex/condition-variable based asynchronous
latest-completed-frame presenter:

1. DXMT's existing present fragment shader pass is preserved. The pass still
   handles sRGB conversion, HDR PQ/scRGB/EDR metadata, scaling, and MetalFX
   before presentation. The patch changes the destination of that pass, not its
   visual processing semantics.
2. For an eligible `SyncInterval == 0` present, the present pass renders into a
   working-set-budgeted **3–5 slot private Metal texture ring** (capped by
   `recommendedMaxWorkingSetSize / 32` using existing `winemetal.dll` exports,
   falling back to direct presentation if fewer than 3 slots fit) instead of
   calling `CAMetalLayer.nextDrawable()` on DXMT's producer/encoding path.
3. Completion is explicit and GPU-driven. `WaitForFinishThread` publishes the
   slot only after its producer command buffer completes successfully, and
   cancels the slot on `WMTCommandBufferStatusError`. Monotonic serials prevent
   an older completion from overwriting a newer ready frame.
4. A dedicated `dxmt-present-thread` waits for completed slots, acquires
   `CAMetalDrawable` objects away from the producer thread, copies or blits the
   newest completed private texture to the drawable, and presents it on an
   independent Metal command queue. A wait in this presenter thread does not
   become a `nextDrawable()` stall in the game's D3D present/encoding path.
5. When a newer completed frame becomes ready, the older ready frame is
   superseded and its slot becomes reusable. When every slot is busy, the
   asynchronous encode for that frame is skipped rather than moving the Core
   Animation drawable wait back onto the producer thread.
6. Resize, layer-property changes, synchronous/asynchronous mode transitions
   (`SyncInterval` `0 -> >=1`), and teardown use strict barriers: queued frames
   are flushed with a bounded timeout before layer reconfiguration or sync
   hand-off (preventing last-frame loss on pause without deadlocking occluded
   windows), while any already-committed GPU presentation is waited on
   unconditionally before mutating `CAMetalLayer` or issuing direct presents.
   (`CAMetalLayer.maximumDrawableCount` remains controlled by CrossOver's
   built-in `winemetal.so` to preserve 100% ABI compatibility.)
7. Allocation, pipeline, command-buffer, or presenter-thread creation failures
   conservatively fall back to the stock synchronous path where a correct
   synchronous present is still possible, or disable asynchronous presentation
   rather than corrupting presentation state.

### Opt-in and preservation of synchronous behavior

Asynchronous presentation is OFF by default. It requires either:

- `DXMT_ASYNC_PRESENT=1` (also accepting `true` or `yes` in the v0.72 patch), or
- `dxgi.asyncPresent = true` in DXMT's configuration.

Even when opted in, it is restricted to eligible uncapped `SyncInterval == 0`
presents. `SyncInterval >= 1`, frame-rate-limited presentation,
`DXGI_PRESENT_TEST`, unsupported multisample/incomplete swapchain cases, and
the default configuration remain on the stock synchronous presentation path.
In particular, VSync/FIFO-style behavior is not rewritten, and the feature is
not a substitute for correct application-side frame pacing.

The benchmark FPS values below measure how much producer-side presentation
throughput is unlocked. They are not a claim that every produced frame reaches
the physical display: superseded frames are intentionally not displayed, which
is the defining behavior of a latest-completed-frame presenter.

## Reproducible v0.72 build on macOS

From the repository root:

```bash
./upstream/dxmt/build_dxmt_macos.sh --arch both
```

The script:

- clones upstream DXMT at exactly
  `3d8d2aa15564401cbc978014950b14aa87c686c0` into an ephemeral repository-local
  workspace under `.cache/`;
- applies `patches/v0.72/0001-dxmt-add-opt-in-async-latest-frame-presenter.patch`
  unless `--patch none` is supplied for a stock control build;
- builds native Windows PE `dxgi.dll`, `d3d11.dll`, and `d3d10core.dll` for both
  `x64` (`x86_64`) and `x32` (`i386`/WoW64) with llvm-mingw, Meson, and Ninja;
- reads, but never modifies, CrossOver 26.3's architecture-specific
  `winemetal.dll` files to generate matching import libraries;
- validates that the outputs are native PE DLLs, do not contain Wine builtin
  markers, do not import `winemetal.dll` by ordinal, and only import symbols
  present in CrossOver's `winemetal.dll` export table;
- writes `out/dxmt-build/x64/`, `out/dxmt-build/x32/`, and
  `out/dxmt-build/build_info.json` with SHA-256 hashes and build metadata.

The build works either with full Xcode or with Command Line Tools. When the
Xcode Metal compiler is available, `dxmt_command.metal` is compiled normally.
Otherwise the script extracts and validates the unmodified v0.72
`dxmt_command.metallib` blob embedded in the stock v0.72 `d3d11.dll` (or a
caller-supplied raw `.metallib`/DLL via `--metallib-source`). In both cases it
makes **zero edits to `CrossOver.app`** and does **not** build Wine or LLVM-15.
If llvm-mingw or Meson/Ninja are absent, repository-local copies are created
under `.cache/`; no project artifact is written outside the repository.

Useful controls and overrides:

```bash
# Stock unpatched control binaries at the same pin
./upstream/dxmt/build_dxmt_macos.sh --arch both --patch none

# Thin architecture selection
./upstream/dxmt/build_dxmt_macos.sh --arch x86_64
./upstream/dxmt/build_dxmt_macos.sh --arch i386

# Non-default CrossOver bundle or explicit winemetal.dll locations
./upstream/dxmt/build_dxmt_macos.sh --arch both \
  --crossover-app /Applications/CrossOver.app \
  --winemetal-x64 /Applications/CrossOver.app/Contents/SharedSupport/CrossOver/lib/dxmt/x86_64-windows/winemetal.dll \
  --winemetal-x32 /Applications/CrossOver.app/Contents/SharedSupport/CrossOver/lib/dxmt/i386-windows/winemetal.dll
```

Do not copy a built `winemetal.dll` into a game directory: the build
intentionally produces only `dxgi.dll`, `d3d11.dll`, and `d3d10core.dll`, while
CrossOver's built-in `winemetal.dll`/`winemetal.so` pair remains in charge of
the host Metal bridge. Install the three PE DLLs with
`tools/crossover/apply_crossover.sh --backend dxmt-async` as documented in
[`../../tools/crossover/README.md`](../../tools/crossover/README.md).

## Applying the HEAD D3D11 + D3D12 patch

The HEAD patch is supplied for review and experimentation against upstream
DXMT pin `f9bff574266e135291e00099de2268738b1f72ce`:

```bash
git clone https://github.com/3Shain/dxmt.git
cd dxmt
git checkout --detach f9bff574266e135291e00099de2268738b1f72ce
git apply <hedgehogwsi-checkout>/upstream/dxmt/patches/head/0001-dxmt-add-opt-in-async-latest-frame-presenter-d3d11-d3d12.patch
```

The specialized `build_dxmt_macos.sh` script is intentionally pinned to the
v0.72/CrossOver ABI and is not represented as a HEAD build system. HEAD builds
should use upstream DXMT's normal build process after applying the patch.

## Verified Apple M4 CrossOver 26.3 results

All results in this section were measured on live Apple M4 hardware under
CrossOver 26.3.0 with `/Applications/CrossOver.app` unmodified, using the
standalone `tools/win_d3d11_bench.cpp` benchmark at 1280x720 unless otherwise
stated. `async=0` is the identical patched binary with asynchronous
presentation disabled; `async=1` enables the opt-in presenter. `lat` means the
effective DXGI maximum frame latency. The benchmark default leaves the API
default (`lat=3`) untouched, while `--max-frame-latency N` explicitly requests
other latency values.

### D3D11 throughput, formats, swap effects, and WoW64

| Configuration | Measured result | Detail |
| --- | --- | --- |
| x64 `FLIP_DISCARD` `bgra8`, default `lat=3` | `119.94 -> 757.21 FPS` | `f_p50=0.055 ms`, `present_mean=8.24 -> 1.30 ms`, **6.31x** |
| x64 `FLIP_DISCARD` `bgra8`, `lat=8` | `1,794.48 FPS` | `f_p50=0.033 ms`, `present_mean=0.54 ms`, **14.96x** |
| x64 `FLIP_DISCARD` `rgb10a2` | `764.26 FPS` | HDR/10-bit swapchain format path |
| x64 `FLIP_DISCARD` `rgba16f` | `620.88 FPS` | FP16 swapchain format path |
| x64 legacy `DISCARD` `bgra8` | `703.07 FPS` | Non-flip swap effect path |
| x64 `SyncInterval=1` VSync | `119.28 FPS` | Synchronous VSync path untouched |
| 32-bit x86 WoW64 `FLIP_DISCARD` `bgra8` | `119.74 -> 461.91 FPS` | **3.86x** |

### Correctness and lifetime torture coverage

| Torture/configuration | Measured result | Verification |
| --- | --- | --- |
| `--verify-serial 1` | `554.15 FPS` | `46/46` serial checks passed, `0` mismatches |
| `--resize-stress 6` | `622.79 FPS` | `6/6` live `ResizeBuffers` resize cycles completed |
| `--mode-switch 1` | `610.30 FPS` | Mid-run `SyncInterval=1` segment measured `125.8 FPS` before returning to uncapped mode |

These runs specifically exercise completion-driven publication, resize and
mode-switch barriers, teardown safety, and the preservation of the synchronous
`SyncInterval >= 1` path.

### Heavy GPU-bound `--fill-passes 64` behavior

This workload intentionally stresses the honest GPU-bound limit rather than the
lightweight presenter-only case. Asynchronous presentation still removes the
producer-side display-queue stall, but it does not make shader or fill work
free.

| Configuration | FPS | 1% low | Additional timing |
| --- | ---: | ---: | --- |
| `async=0` | `120.79` | `36.78` | - |
| `async=1`, `lat=1` | `180.66` | `114.46` | - |
| `async=1`, `lat=2` | `363.59` | `108.10` | - |
| `async=1`, `lat=3` | `623.56` | `119.28` | `p99=5.20 ms` |

The large 1% low improvement is the important heavy-workload result: even when
the GPU is busy, removing the compositor queue from the producer path reduces
multi-millisecond frame-time spikes. Power and thermal cost still apply when
rendering uncapped frames, so applications should use VSync, a frame cap, or an
explicit pacing mechanism when maximum throughput is not desired.
