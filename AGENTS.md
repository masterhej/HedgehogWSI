# HedgehogWSI Repository Rules

## Architecture & Independence

- HedgehogWSI is a 100% standalone, engine-independent macOS low-latency Vulkan/Metal
  presentation, pacing, and input project (MIT licensed; see `LICENSE`). NEVER introduce
  dependencies on any game engine or proprietary game headers/assets.
- Public SDK headers under `include/hedgehogwsi/` MUST remain strict C11-compatible
  (`extern "C"` guarded, zero C++ or Objective-C types in public headers).
- Keep all build artifacts, caches, upstream clones, logs, and outputs inside this
  repository (`build/`, `out/`, `.cache/`). Never write project artifacts into `/tmp`.

## Code Quality & Complexity Gate

- Every first-party function under `include/`, `src/`, `bench/`, and `tests/` must have
  standard cyclomatic complexity (CCN) of **15 or less**.
- Never use misleading terminology:
  - Describe our decoupled uncapped presenter accurately as an **asynchronous
    latest-completed-frame presenter** (bounded mutex/condvar, non-blocking steady-state
    producer), not formally wait-free and not confusing `IMMEDIATE` (`displaySyncEnabled=NO`)
    with vsync-aligned Vulkan `MAILBOX`.
  - Distinguish `presentedTime == 0.0` (dropped frame per Apple Metal documentation) from
    actually displayed frames; never fabricate fake display timestamps.
  - Keep `VK_PRESENT_MODE_FIFO_KHR` semantics untouched unless the application explicitly
    opts into pre-input pacing (`hwsi_pacer_wait_before_input()` / `VK_AMD_anti_lag`).
- Upstream patches (`upstream/moltenvk/`, `upstream/kosmickrisp/`, `upstream/sdl3/`) must be
  clean, independently reviewable `git format-patch` diffs reimplemented in the target project's
  idioms, never copy-pasted from game code.

## Private / Offscreen Testing

- All Linux graphical tests and benchmarks MUST run offscreen (`SDL_VIDEO_DRIVER=offscreen
  SDL_VIDEODRIVER=offscreen SDL_AUDIO_DRIVER=dummy`) without disturbing the live desktop.
- macOS verification runs on `macos-external-arm64` via `buildlab` with `--compiler-cache off`
  and ephemeral remote workspaces.
