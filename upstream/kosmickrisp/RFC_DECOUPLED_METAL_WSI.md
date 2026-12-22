# RFC: Decouple KosmicKrisp Metal WSI from drawable acquisition

> **Implementation status (2026-12-12)**
>
> The [three-patch series](README.md#patch-series-apply-in-numeric-order) against Mesa `cad5ef5553` adds [WSI timeline and Metal hooks](patches/0001-vulkan-wsi-add-optional-present-ready-timeline-and-metal-hooks.patch), the [opt-in IMMEDIATE presenter](patches/0002-wsi-metal-add-opt-in-decoupled-async-presenter-for-immediate.patch), and [KosmicKrisp integration](patches/0003-kk-wsi-wire-metal-object-hooks-for-decoupled-presentation.patch). The [build script](build_kosmickrisp_macos.sh) applies all three in order. Enable the presenter with `MESA_VK_WSI_METAL_DECOUPLED=1`. Verified warning-free on Apple M4 (`macOS 27.2.1`, Metal 4), **6/6 PASS** with 0 errors under `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`, and benchmarked head-to-head against Stock KosmicKrisp and MoltenVK in [benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md](../../benchmarks/kosmickrisp_vs_moltenvk_m4_2026-12-12.md) (`120.0 → 1,414.1 FPS` on `hedgehogwsi-bench`, `120.0 → 945.6 FPS` on `vkQuake + LibreQuake`, `7.46×–23.21×` on `SaschaWillems/Vulkan`, FIFO strictly untouched).

Proposed for Mesa's KosmicKrisp hardware path. Start with a disabled-by-default experiment for `VK_PRESENT_MODE_IMMEDIATE_KHR`. Keep FIFO, software WSI and other drivers unchanged. Evaluate MAILBOX separately before advertising it.

## Problem and existing data flow

The application already renders into intermediate swapchain images. A free intermediate image can still be inaccessible while Core Animation has no drawable available. The stall is in a host call during acquire. The final rendering pass also shares the application's GPU queue. Moving only one of these operations leaves the other source of contention in place.

In [src/vulkan/wsi/wsi_common_metal.c](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/vulkan/wsi/wsi_common_metal.c) the hardware path works as follows.

1. The surface advertises FIFO and IMMEDIATE, with minimum and maximum image counts both set to three. `wsi_metal_surface_create_swapchain` passes the image count into layer configuration and sets up Metal 4 queue residency. `wsi_metal_create_image` creates the application image through `wsi_create_image` plus a separate color-attachment image, `image->blit.image`, for the drawable.
2. `wsi_metal_swapchain_acquire_next_image` calls `wsi_metal_layer_acquire_drawable` before selecting a round-robin index. It binds the drawable texture to the blit destination and re-records `wsi_cmd_blit_image_to_image`. The source image persists across acquisitions. The destination backing changes each time.
3. The recorded commands handle image layouts, copy by rendering and encode drawable presentation. `wsi_metal_swapchain_queue_present` attaches a presented handler for present wait when needed and calls the layer helper. Waits use both the common present semaphore and the reference-counted `wsi_metal_present_info` condition variable.

In [src/kosmickrisp/vulkan/kk_wsi.c](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/kosmickrisp/vulkan/kk_wsi.c), `kk_get_blit_queue` returns `&dev->queue.vk` and `kk_get_mtl4_command_queue` returns the same queue's Metal handle when available. `kk_bind_drawable_to_vkimage` replaces the destination texture binding. `kk_wsi_cmd_blit_image` carries opaque-alpha behavior into the meta blit and `kk_encode_drawable_present` retains the drawable on the command buffer. A second CPU thread submitting the same Vulkan blit would still share that single queue.

## Proposed split

Keep logical images, layouts, synchronization and present bookkeeping in Mesa WSI. Add an optional KosmicKrisp backend operation for asynchronous presentation. Keep Objective-C objects, event notifications, residency and rendering behind the Metal bridge. No additional application-visible queue or queue family is required.

| Present mode | Layer sync | Policy |
| --- | --- | --- |
| `VK_PRESENT_MODE_FIFO_KHR` | `displaySyncEnabled = YES` | Existing acquire, blit, pacing and present path. No frame replacement. |
| `VK_PRESENT_MODE_IMMEDIATE_KHR` | `displaySyncEnabled = NO` | Experimental asynchronous latest-completed-frame presenter. Request display as soon as a drawable is available. Validate replacement semantics before enabling by default. |
| `VK_PRESENT_MODE_MAILBOX_KHR` | `displaySyncEnabled = YES` | Future vsync-aligned single pending presentation. Require proof that additional committed drawables cannot form a hidden FIFO. |

The [Vulkan present modes](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentModeKHR.html) impose different visibility and replacement guarantees. A layer sync toggle alone cannot establish mailbox behavior. Keep unsupported modes and dynamic switches out of capability queries. If the device, layer, format, synchronization or queue setup cannot support the experiment, select the existing path at creation for supported modes. Never silently substitute another present mode.

### Resources and acquire

- Retain the existing private intermediate Metal textures. Ensure each supports the required source view and shader reads. Preserve format, color space, HDR metadata, scaling and opaque-alpha semantics. Skip the drawable-backed destination and pre-recorded WSI blit on this path.
- Allocate one state entry per actual swapchain image. Initially keep the advertised count of three. Configure the physical layer pool separately. A later change may expose more logical images after testing memory limits and forward progress. Never pass an arbitrary logical count to `maximumDrawableCount`.
- Give each layer a single drawable-owning worker and a dedicated Metal presentation queue on the same device. Use a private Metal 4 command allocator and independent residency tracking for drawable and source resources. Transfer layer ownership serially across swapchain replacement. Never submit worker commands through `dev->queue.vk`.
- Protect state with a short mutex and monotonic condition waits. `vkAcquireNextImageKHR` chooses a `Free` entry and moves it to `Acquired`. Return `VK_NOT_READY` for an empty pool and zero timeout, or `VK_TIMEOUT` on finite expiry. Recheck loss, retirement and availability after wakeup. Preserve common WSI acquire semaphore and fence handling. Release of an unused acquired image goes directly back to `Free` under the normal release-images rules.

### Submit and completion

The ordinary state sequence is `Free → Acquired → Submitted → ReadyLatest → Presenting → Free`. Track a generation, image index and monotonically increasing submission serial independently of optional application present IDs. Keep a separate reference-counted record for each pending fence, present ID and timing request. A late callback must never resolve a newer use of the same index.

1. In [common WSI submission](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/vulkan/wsi/wsi_common.c), reserve the record before queue submission. Preserve the common wait on application semaphores, including a present containing multiple swapchains. Replace only this image's normal blit with a GPU handoff on the existing queue. Preserve the internal per-image fence and present-ID timeline. Route the client maintenance1 fence to deferred completion instead of adding it to the original per-image signal list.
2. Mark the image `Submitted` before a callback can run. On Metal 4, enqueue `[renderQueue signalEvent:renderFinished value:serial]` on the application's `MTL4CommandQueue` **after** the present waits, rendering and source visibility operations. Use one per-swapchain `MTLSharedEvent` with one ordered signaling queue. Register `notifyListener:atValue:block:` on that event with an `MTLSharedEventListener` backed by a serial dispatch queue. Handle an already reached value and roll back failed submissions without double retirement. No CPU signal may stand in for GPU completion.
3. Return from `vkQueuePresentKHR` after enqueueing. Never wait for a drawable on this path. Backpressure occurs at acquire when no logical image can be reused. A CPU return, a later present request or a resize cannot publish or recycle a `Submitted` image.

**Only the listener after that image's own GPU signal can publish `ReadyLatest`.** Under the mutex, compare its serial with the highest completed serial accepted for the generation, even if the worker already claimed that newer image.

- For a stale generation, shutdown or a late older serial, retire the completed image directly from `Submitted`. A late callback cannot displace newer work.
- Otherwise replace the unclaimed `ReadyLatest` entry, if any, and publish this completion. The replaced entry already passed its own `renderFinished` signal. Never supersede a `Presenting` entry.
- Retirement of a superseded image returns it to `Free`, marks its present fence eligible for ordered signaling and records replacement without a display timestamp. Both reuse and fence signaling require that image's own `renderFinished`. Wake acquirers and the worker. Dispatch notifications and release external references outside the lock.

### Drawable acquisition and rendering

Each worker iteration runs inside an autorelease pool.

1. Wait on the condition variable until at least one **GPU-completed** `ReadyLatest` image exists. Recheck the predicate after spurious wakeups and handle shutdown. With only `Submitted` images the worker must never call `[CAMetalLayer nextDrawable]`. A late GPU cannot pin a drawable.
2. Leave the ready entry replaceable. Release the state mutex and all driver queue locks before calling `nextDrawable`. Enable `allowsNextDrawableTimeout`. If the result is nil, keep the latest ready entry available for replacement or retry. Back off interruptibly to avoid spinning. Persistent surface failure must terminate the retry loop and wake waiters with the appropriate WSI error.
3. After a drawable arrives, lock briefly and recheck shutdown, generation, extent and format. Release an unusable drawable without presenting it. Otherwise claim the **current** newest ready entry and move it to `Presenting`. Completions during the drawable wait can therefore replace the original candidate.
4. On the independent queue, encode the cross-queue wait for the already signaled value and a fullscreen textured triangle into the `framebufferOnly = YES` drawable. Preserve Vulkan's `VK_IMAGE_LAYOUT_PRESENT_SRC_KHR` contract and synchronize all reads before reuse. Install drawable and GPU callbacks before committing the render and presentation operations through the Metal bridge.
5. After submitting the last source read, enqueue `[presentQueue signalEvent:blitFinished value:serial]`. Use a separate shared event so a later render signal cannot release an in-flight blit. Only the `blitFinished` listener returns the `Presenting` image to `Free` and makes its fence eligible.

Both GPU completion points on Metal 4 use `MTL4CommandQueue`'s `signalEvent:value:` with an `MTLSharedEventListener`. A Metal 3 backend could use `MTLCommandBuffer`'s `addCompletedHandler:` for the corresponding completion. In either case, the drawable's `addPresentedHandler:` resolves display feedback separately. Blit completion and display feedback can arrive in either order. Neither callback may access a recycled slot through a bare index. Handle encoding or execution failure explicitly when a presented callback cannot arrive.

### Fences, present wait and timing

These are three separate completion conditions.

- **Resource lifetime.** Honor [maintenance1 present fence rules](https://docs.vulkan.org/refpages/latest/refpages/source/VkSwapchainPresentFenceInfoKHR.html) for `VK_EXT_swapchain_maintenance1` and its KHR equivalent. Retain the required payloads, finish application semaphore waits and consumption, and complete all relevant GPU reads. Signal eligible fences exactly once through driver synchronization in present order for each queue and swapchain. A superseded B behind a still-blitting A may release its image after B's GPU signal, but its fence must wait for A's earlier fence. Keep the ordered records independent of slot reuse. Bound outstanding work and retire the oldest GPU work under pressure.
- **Present progress.** Keep the common semaphore check. Resolve replacement at completed supersession and delivered frames at drawable feedback, including drops. Advance the present-ID condition monotonically without skipping unresolved earlier requests. Wake waiters for replaced IDs no later than for their replacement. Follow [present wait](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresentKHR.html) and [present wait 2](https://docs.vulkan.org/refpages/latest/refpages/source/vkWaitForPresent2KHR.html) for timeouts, retirement and errors. A fence alone supplies no display evidence.
- **Display evidence.** Read [MTLDrawable.presentedTime](https://developer.apple.com/documentation/metal/mtldrawable/presentedtime) in the presented handler. `presentedTime == 0.0` means dropped. Store `presented_time_ns = 0` and a drop reason. Record supersession separately with no display sample. Convert finite positive media times to nanoseconds in a calibrated, advertised time domain. Reject invalid conversions. Never substitute callback time, GPU completion time, a target time or a clamped host timestamp. Exclude unavailable samples and intervals spanning drops from refresh estimates.

The current Metal surface reports `presentTimingSupported = VK_FALSE`. Keep that capability off in the initial change. For a subsequent `VK_EXT_present_timing` implementation, reserve results through the common [timing queue](https://docs.vulkan.org/refpages/latest/refpages/source/VkPresentTimingInfoEXT.html) and preserve queue-full behavior. Retain the request's ID, target, stage mask and time domain. Advertise only stages whose meaning can be established on Metal. Validate compositor timing against actual scanout before claiming first-pixel visibility.

For [VkPastPresentationTimingEXT](https://docs.vulkan.org/refpages/latest/refpages/source/VkPastPresentationTimingEXT.html), report zero for an unavailable display stage on a dropped or superseded request. Preserve any independently measured earlier stages. Set `reportComplete` once all requested results are resolved, including unavailable stages. Keep absolute and relative target scheduling disabled until implemented and tested. Do not infer `VK_GOOGLE_display_timing` support from this internal telemetry.

### Resize, errors and destruction

Increment the generation on replacement. Retire obsolete ready entries immediately because they are already GPU-complete. Old submitted entries must await their own listener. Drain committed reads independently and release mismatched drawables without manufacturing a presented callback. Propagate suboptimal extents, out-of-date swapchains and surface loss through WSI. Preserve any legal outstanding operations on a retired swapchain.

On shutdown stop admission, broadcast to all waiters and exit the timeout-enabled drawable loop. Use finite drain deadlines with diagnostics. Hold worker, layer, queue residency and callback state by reference until their last user releases them. On timeout defer destruction of live resources. On device loss use Mesa's error and lost-device wakeup paths for unreachable signals. Never mark unfinished GPU work successful to make teardown progress.

## Validation and rollout

Keep the experiment opt-in until all applicable checks pass. Compare identical workloads with and without the option, recording logical image pressure, drawable wait time, submit and acquire p50/p99, GPU copy cost, memory, displayed frames, supersessions and Metal drops separately.

| Test | Required observation |
| --- | --- |
| Delayed render signal | Hold A in `Submitted`. No drawable calls, image reuse or fence signal. Release A and observe exactly one publication. |
| Stalled drawable | Block acquisition after A completes. Complete B and C during the stall. The worker claims C on return. A and B retire once each after their own signals. Rendering continues while logical images remain available. |
| Reordered callbacks | Deliver an older completion after C is claimed. It cannot become ready. Delay a preceding blit and verify maintenance fences remain ordered even if later images are superseded. |
| Occlusion and errors | Inject nil drawables, resize during acquisition, failed GPU work, surface loss and shutdown. Verify finite waits, no busy loop, no stale blits, leaks, double signals or dangling callbacks. |
| Feedback | Inject zero and positive timestamps and both callback orders. Verify present waits progress, zero never contributes to refresh, and timing queue exhaustion and partial results follow the extension when enabled. |
| Modes and image quality | Trace an unchanged FIFO path. Check IMMEDIATE without display sync. Gate MAILBOX on vsync, single pending replacement and absence of queued stale frames. Compare supported BGRA8, sRGB, RGBA16F and RGB10A2 outputs, including alpha and HDR, at 60 Hz and high refresh. |
| Conformance | Run applicable `dEQP-VK.wsi.*` acquire, release, present-mode, maintenance1, present-ID, wait and timing tests. Exercise zero and finite timeouts, multiple swapchains, repeated recreation and Metal API validation. Require no regressions before changing defaults. |
