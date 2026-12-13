# SDL3 Apple input and scheduling patches

This series targets [libsdl-org/SDL at 9a8de4a](https://github.com/libsdl-org/SDL/commit/9a8de4a) (SDL 3.6-dev). All three hints preserve existing behavior when unset. The patches retain SDL's zlib notices and use the Cocoa driver's existing Objective-C ARC model.

> **Upstream policy note:** `libsdl-org/SDL` explicitly prohibits LLM-generated pull requests (`PULL_REQUEST_TEMPLATE.md`). In compliance with SDL's policy, these patches are not submitted upstream and are maintained here as clean, DCO-signed patches for local or custom SDL3 builds.

## Checking the series

Run these checks from the repository root with an unchanged `.cache/ref-sdl3` at `9a8de4a`. First check patch 1 alone, then pass all three files to Git in numerical order. The final command feeds Git one continuous patch stream so each later diff sees the earlier changes in memory. All three checks leave the reference tree untouched.

```sh
p1=upstream/sdl3/patches/0001-cocoa-add-capture-scoped-mouse-coalescing-control.patch
p2=upstream/sdl3/patches/0002-cocoa-support-cgevent-unaccelerated-relative-deltas.patch
p3=upstream/sdl3/patches/0003-macos-add-opt-in-interactive-qos-hint.patch

git apply --directory=.cache/ref-sdl3 --check "$p1"
git apply --directory=.cache/ref-sdl3 --check "$p1" "$p2" "$p3"
cat "$p1" "$p2" "$p3" | git apply --directory=.cache/ref-sdl3 --check --whitespace=error -
```

For integration, apply the numbered patches in order to a separate SDL checkout at the pinned revision.

## 1. Mouse event coalescing

Set `SDL_HINT_MAC_MOUSE_COALESCING` (`SDL_MAC_MOUSE_COALESCING`) to `"0"` before entering relative mode. The default `"1"` leaves the application setting alone.

After successful cursor disassociation, active Cocoa capture saves `[NSEvent isMouseCoalescingEnabled]` once and calls `[NSEvent setMouseCoalescingEnabled:NO]`. This setting affects the entire process. Relative-mode exit restores the saved value even if cursor reassociation fails. Application deactivation and `Cocoa_QuitMouse` also restore it.

A pending focus click or window move defers capture. Reactivation checks for successful capture, keyboard focus, relative mode and the pending state. The existing window listener retries capture when the deferral clears.

## 2. Relative motion source

Set `SDL_HINT_MAC_RELATIVE_MOUSE_CGEVENT_DELTAS` (`SDL_MAC_RELATIVE_MOUSE_CGEVENT_DELTAS`) to `"1"` to opt in. The default is `"0"`. The selection order in `Cocoa_HandleMouseEvent` is as follows.

1. With `SDL_HINT_MOUSE_RELATIVE_SYSTEM_SCALE` enabled, keep the floating-point NSEvent deltas.
2. Otherwise, an active GCMouse relative input source retains priority. The pinned driver already supports `SDL_HINT_MAC_USE_GCMOUSE` on macOS 14 and later. It defaults off and must be set before SDL initialization.
3. For Cocoa relative motion, the new hint selects integer `kCGMouseEventDeltaX` and `kCGMouseEventDeltaY` from the current NSEvent's borrowed CGEvent. If unavailable, keep the NSEvent deltas. Existing warp compensation follows source selection.

`Cocoa_VideoInit` registers an `SDL_AddHintCallback` that initializes and updates an `SDL_AtomicInt`. `Cocoa_VideoQuit` removes the callback. Motion handling needs no hint lookup, event tap or additional ownership of the CGEvent. Wheel handling remains unchanged.

## 3. Interactive thread QoS

Set `SDL_HINT_MAC_THREAD_QOS_INTERACTIVE` (`SDL_MAC_THREAD_QOS_INTERACTIVE`) to `"1"` before the first `SDL_SetCurrentThreadPriority()` call. The default `"0"` preserves SDL's scheduler mapping. Only the calling thread is affected.

| Priority on Apple platforms | Requested QoS with the hint enabled |
| --- | --- |
| `HIGH`, `TIME_CRITICAL` | `QOS_CLASS_USER_INTERACTIVE`, relative priority 0 |
| `NORMAL`, `LOW` | `QOS_CLASS_DEFAULT`, relative priority 0 |

Explicit `SDL_HINT_THREAD_PRIORITY_POLICY` values `"rr"` and `"fifo"` use the original scheduler path and skip QoS. With `"current"`, SDL preserves the existing policy and uses QoS only on `SCHED_OTHER` threads. Otherwise the opt-in selects `SCHED_OTHER`, overriding the usual Apple high-priority policy and `SDL_HINT_THREAD_FORCE_REALTIME_TIME_CRITICAL`.

Threads already on `SCHED_OTHER` skip `pthread_setschedparam` on the QoS path. [Darwin's pthread QoS contract](https://github.com/apple-oss-distributions/libpthread/blob/main/include/pthread/qos.h) warns that earlier incompatible scheduler changes can permanently disable QoS. Returning to `SCHED_OTHER` cannot guarantee recovery. If the QoS call fails, SDL immediately saves `errno` and reports both its number and description.

## Suggested macOS verification

- Start with coalescing both enabled and disabled. Exercise repeated capture, deferred focus clicks, window moves, app switching, release failure and video shutdown. Verify restoration to the original value each time.
- Toggle the delta hint during capture. Compare both axes with system scaling on and off, with GCMouse connected and disconnected, and immediately after a warp. Check for duplicate motion and lost wheel events.
- On fresh threads, check the scheduler and requested QoS through HIGH → NORMAL and TIME_CRITICAL → LOW. Repeat with explicit `"rr"`, `"fifo"` and all hints unset, comparing with unpatched SDL. Test `"current"` on both normal and fixed policies and verify the policy never changes. Force a QoS failure and check that `SDL_GetError()` includes the saved error number and description.
