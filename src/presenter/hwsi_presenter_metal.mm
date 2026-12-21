// Standalone asynchronous latest-completed-frame presenter.
// Objective-C++ ARC. Zero game-engine dependencies and no SDL.
//
// FIFO_DIRECT and MAILBOX_VSYNC keep display sync enabled. IMMEDIATE_ASYNC
// sets displaySyncEnabled = NO (uncapped; not vsync MAILBOX). Every mode
// samples private intermediate textures with a fullscreen triangle so
// CAMetalLayer.framebufferOnly can stay YES.

#include "hedgehogwsi/hwsi_input.h"
#include "hedgehogwsi/hwsi_presenter.h"
#include "presenter/hwsi_ring_state.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <pthread/qos.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#ifndef MTLLanguageVersion3_1
#define MTLLanguageVersion3_1 ((MTLLanguageVersion)((3u << 16) + 1u))
#endif
#ifndef MTLLanguageVersion2_4
#define MTLLanguageVersion2_4 ((MTLLanguageVersion)((2u << 16) + 4u))
#endif

using hedgehogwsi::RingState;

constexpr uint64_t kReadyWaitNs = 100000000ull;
constexpr uint64_t kNilSpinFloorNs = 1000000ull;
constexpr double kPresentClampSeconds = 5.0;

struct SlotWait {
    void *event = nullptr;
    uint64_t value = 0;
    uint64_t generation = 0;
};

struct HwsiPresenter {
    id<MTLDevice> device = nil;
    CAMetalLayer *layer = nil;
    id<MTLCommandQueue> presentQueue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    dispatch_queue_t eventQueue = nullptr;
    MTLSharedEventListener *listener = nil;
    std::vector<void *> textures;
    // Superseded slot textures stay alive until drain or destroy so an acquired
    // slot's MTLTexture pointer cannot dangle across resize.
    std::vector<void *> retired;
    std::vector<SlotWait> waits;
    std::mutex texMu;
    std::mutex waitMu;
    std::shared_ptr<RingState> ring;
    std::thread worker;
    std::atomic<HwsiResult> workerQosResult{HWSI_ERROR_INVALID_STATE};
    MTLPixelFormat mtlFormat = MTLPixelFormatBGRA8Unorm;
    bool telemetry = true;
    bool savedDisplaySyncValid = false;
    BOOL savedDisplaySync = YES;
    uint32_t width = 0;
    uint32_t height = 0;
    // Ring generation that owns `textures`. Same-size resizes keep MTLTexture
    // dimensions, so acquire must not pair an old generation with a new texture.
    uint64_t textureGeneration = 0;
};

namespace {

static uint64_t SteadyNowNs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

static uint64_t ElapsedSinceNs(uint64_t start_ns) {
    const uint64_t now = SteadyNowNs();
    if (now < start_ns) {
        return 0;
    }
    return now - start_ns;
}

static double ClampPresentDelta(double delta_seconds) {
    if (delta_seconds > kPresentClampSeconds) {
        return kPresentClampSeconds;
    }
    if (delta_seconds < -kPresentClampSeconds) {
        return -kPresentClampSeconds;
    }
    return delta_seconds;
}

// Map a CACurrentMediaTime() second value onto steady_clock nanoseconds.
// The media-to-steady delta is clamped to ±5s. presentedTime == 0 is not
// passed here; callers treat that as a dropped frame.
static uint64_t SteadyNsFromMediaTime(double media_seconds) {
    const double delta = ClampPresentDelta(media_seconds - CACurrentMediaTime());
    const auto now_count = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    const long long delta_ns = std::llround(delta * 1000000000.0);
    if (delta_ns >= 0) {
        return static_cast<uint64_t>(now_count) + static_cast<uint64_t>(delta_ns);
    }
    const uint64_t now_ns = static_cast<uint64_t>(now_count);
    const uint64_t magnitude = static_cast<uint64_t>(-delta_ns);
    if (now_ns < magnitude) {
        return 0;
    }
    return now_ns - magnitude;
}

static uint64_t GpuDurationNs(id<MTLCommandBuffer> command_buffer) {
    if (!command_buffer) {
        return 0;
    }
    const double start = command_buffer.GPUStartTime;
    const double end = command_buffer.GPUEndTime;
    if (start <= 0.0 || end < start) {
        return 0;
    }
    return static_cast<uint64_t>(std::llround((end - start) * 1000000000.0));
}

static bool MapPixelFormat(HwsiPixelFormat format, MTLPixelFormat *out_format) {
    switch (format) {
    case HWSI_PIXEL_FORMAT_BGRA8_UNORM:
        *out_format = MTLPixelFormatBGRA8Unorm;
        return true;
    case HWSI_PIXEL_FORMAT_BGRA8_UNORM_SRGB:
        *out_format = MTLPixelFormatBGRA8Unorm_sRGB;
        return true;
    case HWSI_PIXEL_FORMAT_RGBA16_FLOAT:
        *out_format = MTLPixelFormatRGBA16Float;
        return true;
    case HWSI_PIXEL_FORMAT_RGB10A2_UNORM:
        *out_format = MTLPixelFormatRGB10A2Unorm;
        return true;
    default:
        return false;
    }
}

static bool KnownPresentMode(HwsiPresentMode mode) {
    if (mode == HWSI_PRESENT_MODE_FIFO_DIRECT) {
        return true;
    }
    if (mode == HWSI_PRESENT_MODE_IMMEDIATE_ASYNC) {
        return true;
    }
    return mode == HWSI_PRESENT_MODE_MAILBOX_VSYNC;
}

static NSUInteger FallbackDrawableCount(HwsiPresentMode mode) {
    if (mode == HWSI_PRESENT_MODE_FIFO_DIRECT) {
        return 2;
    }
    return 3;
}

// A caller-supplied count is honored only inside Apple's useful 2..3 range.
// Anything else keeps the mode default (FIFO 2, async modes 3).
static NSUInteger ResolveDrawableCount(const HwsiPresenterConfig *cfg) {
    const uint32_t requested = cfg->max_drawable_count;
    if (requested >= 2u && requested <= 3u) {
        return requested;
    }
    return FallbackDrawableCount(cfg->mode);
}

static void ApplyPresentMode(CAMetalLayer *layer, const HwsiPresenterConfig *cfg) {
    switch (cfg->mode) {
    case HWSI_PRESENT_MODE_FIFO_DIRECT:
    case HWSI_PRESENT_MODE_MAILBOX_VSYNC:
        layer.displaySyncEnabled = YES;
        break;
    case HWSI_PRESENT_MODE_IMMEDIATE_ASYNC:
    default:
        layer.displaySyncEnabled = NO;
        break;
    }
    layer.maximumDrawableCount = ResolveDrawableCount(cfg);
}

static void ConfigureLayer(HwsiPresenter *presenter, const HwsiPresenterConfig *cfg) {
    presenter->savedDisplaySync = presenter->layer.displaySyncEnabled;
    presenter->savedDisplaySyncValid = true;
    presenter->layer.device = presenter->device;
    presenter->layer.pixelFormat = presenter->mtlFormat;
    presenter->layer.framebufferOnly = cfg->framebuffer_only_drawable ? YES : NO;
    presenter->layer.presentsWithTransaction = NO;
    presenter->layer.drawableSize = CGSizeMake(cfg->width, cfg->height);
    ApplyPresentMode(presenter->layer, cfg);
}

static const char *PresentShaderSource() {
    return R"msl(#include <metal_stdlib>
using namespace metal;

struct HwsiPresentVarying {
    float4 position [[position]];
    float2 uv;
};

vertex HwsiPresentVarying hwsi_present_vertex(uint vid [[vertex_id]]) {
    const float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u));
    HwsiPresentVarying out;
    out.uv = uv;
    out.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    return out;
}

fragment float4 hwsi_present_fragment(HwsiPresentVarying in [[stage_in]],
                                    texture2d<float> src [[texture(0)]]) {
    constexpr sampler samp(mag_filter::nearest, min_filter::nearest, address::clamp_to_edge);
    return src.sample(samp, in.uv);
}
)msl";
}

static id<MTLLibrary> CompileLibrary(id<MTLDevice> device, MTLLanguageVersion version, NSError **error) {
    MTLCompileOptions *options = [MTLCompileOptions new];
    options.languageVersion = version;
    NSString *source = [NSString stringWithUTF8String:PresentShaderSource()];
    return [device newLibraryWithSource:source options:options error:error];
}

static id<MTLLibrary> CompilePresentLibrary(id<MTLDevice> device) {
    NSError *error = nil;
    id<MTLLibrary> library = CompileLibrary(device, MTLLanguageVersion3_1, &error);
    if (library) {
        return library;
    }
    error = nil;
    library = CompileLibrary(device, MTLLanguageVersion2_4, &error);
    if (!library && error) {
        NSLog(@"HedgehogWSI present shader compile failed: %@", error);
    }
    return library;
}

static HwsiResult BuildPipeline(HwsiPresenter *presenter) {
    id<MTLLibrary> library = CompilePresentLibrary(presenter->device);
    if (!library) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    id<MTLFunction> vertex = [library newFunctionWithName:@"hwsi_present_vertex"];
    id<MTLFunction> fragment = [library newFunctionWithName:@"hwsi_present_fragment"];
    if (!vertex || !fragment) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.label = @"hwsi.fullscreen.triangle";
    desc.vertexFunction = vertex;
    desc.fragmentFunction = fragment;
    desc.colorAttachments[0].pixelFormat = presenter->mtlFormat;
    NSError *error = nil;
    presenter->pipeline = [presenter->device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!presenter->pipeline) {
        if (error) {
            NSLog(@"HedgehogWSI present pipeline failed: %@", error);
        }
        return HWSI_ERROR_UNSUPPORTED;
    }
    return HWSI_OK;
}

static void DestroyOwnedTextures(std::vector<void *> &textures) {
    for (void *raw : textures) {
        if (!raw) {
            continue;
        }
        id<MTLTexture> texture = (__bridge_transfer id<MTLTexture>)raw;
        (void)texture;
    }
    textures.clear();
}

static id<MTLTexture> MakePrivateTexture(id<MTLDevice> device, MTLPixelFormat format,
                                        uint32_t width, uint32_t height, uint32_t index) {
    MTLTextureDescriptor *desc =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                           width:width
                                                          height:height
                                                       mipmapped:NO];
    if (!desc) {
        return nil;
    }
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    if (texture) {
        texture.label = [NSString stringWithFormat:@"hwsi.slot.%u", index];
    }
    return texture;
}

static void RetireOwnedTextures(HwsiPresenter *presenter) {
    for (void *raw : presenter->textures) {
        if (!raw) {
            continue;
        }
        presenter->retired.push_back(raw);
    }
    presenter->textures.clear();
}

static HwsiResult RebuildTexturesUnlocked(HwsiPresenter *presenter, uint32_t count,
                                        uint32_t width, uint32_t height) {
    std::vector<void *> fresh;
    fresh.reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
        id<MTLTexture> texture = MakePrivateTexture(presenter->device, presenter->mtlFormat,
                                                    width, height, index);
        if (!texture) {
            DestroyOwnedTextures(fresh);
            return HWSI_ERROR_OUT_OF_MEMORY;
        }
        fresh.push_back((__bridge_retained void *)texture);
    }
    RetireOwnedTextures(presenter);
    presenter->textures.swap(fresh);
    presenter->width = width;
    presenter->height = height;
    return HWSI_OK;
}

static bool ClaimSource(HwsiPresenter *presenter, RingState::ClaimedFrame *frame,
                        id<MTLTexture> __strong *out_texture) {
    std::lock_guard<std::mutex> lock(presenter->texMu);
    if (!presenter->ring->claimFreshestReady(*frame)) {
        return false;
    }
    *out_texture = nil;
    if (frame->slot_index >= presenter->textures.size()) {
        return true;
    }
    void *raw = presenter->textures[frame->slot_index];
    if (!raw) {
        return true;
    }
    *out_texture = (__bridge id<MTLTexture>)raw;
    return true;
}

static void ReleaseWait(SlotWait *wait) {
    if (!wait) {
        return;
    }
    if (wait->event) {
        id<MTLSharedEvent> event = (__bridge_transfer id<MTLSharedEvent>)wait->event;
        (void)event;
    }
    wait->event = nullptr;
    wait->value = 0;
    wait->generation = 0;
}

static void StoreSlotWait(HwsiPresenter *presenter, uint32_t slot, id<MTLSharedEvent> event,
                          uint64_t value, uint64_t generation) {
    std::lock_guard<std::mutex> lock(presenter->waitMu);
    if (slot >= presenter->waits.size()) {
        return;
    }
    ReleaseWait(&presenter->waits[slot]);
    presenter->waits[slot].generation = generation;
    if (!event) {
        return;
    }
    presenter->waits[slot].event = (__bridge_retained void *)event;
    presenter->waits[slot].value = value;
}

static void ClearMatchingWait(HwsiPresenter *presenter, uint32_t slot, uint64_t generation) {
    std::lock_guard<std::mutex> lock(presenter->waitMu);
    if (slot >= presenter->waits.size()) {
        return;
    }
    if (presenter->waits[slot].generation != generation) {
        return;
    }
    ReleaseWait(&presenter->waits[slot]);
}

static void CopySlotEvent(HwsiPresenter *presenter, uint32_t slot, uint64_t generation,
                          id<MTLSharedEvent> __strong *out_event, uint64_t *out_value) {
    *out_event = nil;
    *out_value = 0;
    std::lock_guard<std::mutex> lock(presenter->waitMu);
    if (slot >= presenter->waits.size() || presenter->waits[slot].event == nullptr) {
        return;
    }
    if (presenter->waits[slot].generation != generation) {
        return;
    }
    *out_event = (__bridge id<MTLSharedEvent>)presenter->waits[slot].event;
    *out_value = presenter->waits[slot].value;
}

static void ClearStaleWaits(HwsiPresenter *presenter, uint64_t new_generation) {
    std::lock_guard<std::mutex> lock(presenter->waitMu);
    for (SlotWait &wait : presenter->waits) {
        if (wait.generation != new_generation) {
            ReleaseWait(&wait);
        }
    }
}

static void ScheduleEventReady(HwsiPresenter *presenter, uint32_t slot, uint64_t generation,
                               uint64_t present_id, id<MTLSharedEvent> event, uint64_t value) {
    std::shared_ptr<RingState> ring = presenter->ring;
    MTLSharedEventNotificationBlock notify =
        ^(id<MTLSharedEvent> signaledEvent, uint64_t signaledValue) {
            (void)signaledEvent;
            (void)signaledValue;
            ring->markRenderCompleted(slot, generation, present_id);
        };
    [event notifyListener:presenter->listener atValue:value block:notify];
}

static void ReleaseAllWaits(HwsiPresenter *presenter) {
    std::lock_guard<std::mutex> lock(presenter->waitMu);
    for (SlotWait &wait : presenter->waits) {
        ReleaseWait(&wait);
    }
}

static bool EncodeFullscreen(id<MTLCommandBuffer> command_buffer, id<MTLRenderPipelineState> pipeline,
                             id<MTLTexture> source, id<CAMetalDrawable> drawable) {
    if (!command_buffer || !pipeline || !source || !drawable || !drawable.texture) {
        return false;
    }
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!pass) {
        return false;
    }
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    if (!encoder) {
        return false;
    }
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:source atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    return true;
}

static void AddPresentedReceipt(std::shared_ptr<RingState> ring, id<MTLCommandBuffer> command_buffer,
                                id<CAMetalDrawable> drawable, RingState::ClaimedFrame frame,
                                uint64_t acquire_ns, bool telemetry,
                                std::shared_ptr<std::atomic<bool>> receipt_emitted) {
    [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
        if (receipt_emitted->exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        const bool dropped = presented.presentedTime == 0.0;
        uint64_t presented_ns = 0;
        if (!dropped) {
            presented_ns = SteadyNsFromMediaTime(presented.presentedTime);
        }
        const uint64_t gpu_ns = telemetry ? GpuDurationNs(command_buffer) : 0ull;
        ring->recordPresentReceipt(frame.generation, frame.present_id, presented_ns,
                                   acquire_ns, gpu_ns, dropped);
    }];
}

static bool CommitPresent(HwsiPresenter *presenter, id<CAMetalDrawable> drawable, id<MTLTexture> source,
                          RingState::ClaimedFrame frame, uint64_t acquire_ns,
                          id<MTLSharedEvent> event, uint64_t event_value) {
    id<MTLCommandBuffer> command_buffer = [presenter->presentQueue commandBuffer];
    if (!command_buffer) {
        return false;
    }
    command_buffer.label = @"hwsi.present";
    if (event) {
        [command_buffer encodeWaitForEvent:event value:event_value];
    }
    if (!EncodeFullscreen(command_buffer, presenter->pipeline, source, drawable)) {
        return false;
    }
    const auto ring = presenter->ring;
    const auto receipt_emitted = std::make_shared<std::atomic<bool>>(false);
    AddPresentedReceipt(ring, command_buffer, drawable, frame, acquire_ns, presenter->telemetry, receipt_emitted);
    [command_buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        ring->releasePresentingSlot(frame.slot_index, frame.generation, frame.present_id);
        if (completed.status != MTLCommandBufferStatusCompleted &&
            !receipt_emitted->exchange(true, std::memory_order_acq_rel)) {
            ring->recordPresentReceipt(frame.generation, frame.present_id, 0, acquire_ns, 0, true);
        }
    }];
    [command_buffer presentDrawable:drawable];
    [command_buffer commit];
    return true;
}

static void FinishDropped(const std::shared_ptr<RingState> &ring, const RingState::ClaimedFrame &frame,
                          uint64_t acquire_ns) {
    ring->finishPresenting(frame.slot_index, frame.generation, frame.present_id, 0, acquire_ns, 0, true);
}

static void PublishClaimedFrame(HwsiPresenter *presenter, id<CAMetalDrawable> drawable, uint64_t acquire_ns) {
    RingState::ClaimedFrame frame{};
    id<MTLTexture> source = nil;
    if (!ClaimSource(presenter, &frame, &source)) {
        return;
    }
    id<MTLSharedEvent> event = nil;
    uint64_t event_value = 0;
    CopySlotEvent(presenter, frame.slot_index, frame.generation, &event, &event_value);
    if (!source || !CommitPresent(presenter, drawable, source, frame, acquire_ns, event, event_value)) {
        FinishDropped(presenter->ring, frame, acquire_ns);
    }
}

static void BackoffIfInstantNil(uint64_t acquire_ns) {
    if (acquire_ns >= kNilSpinFloorNs) {
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

// Freshness order: wait until some frame is ready, call nextDrawable with no
// RingState lock held, then claim the freshest completed slot.
static void PumpOnce(HwsiPresenter *presenter) {
    if (presenter->ring->isShuttingDown()) {
        return;
    }
    const HwsiResult ready = presenter->ring->waitForReadyFrame(kReadyWaitNs);
    if (ready != HWSI_OK || presenter->ring->isShuttingDown()) {
        return;
    }
    const uint64_t started = SteadyNowNs();
    id<CAMetalDrawable> drawable = [presenter->layer nextDrawable];
    const uint64_t acquire_ns = ElapsedSinceNs(started);
    if (!drawable) {
        presenter->ring->recordNilDrawable(acquire_ns);
        BackoffIfInstantNil(acquire_ns);
        return;
    }
    PublishClaimedFrame(presenter, drawable, acquire_ns);
}

static void PresenterMain(HwsiPresenter *presenter) {
    presenter->workerQosResult.store(hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_PRESENTER_WORKER));
    while (!presenter->ring->isShuttingDown()) {
        @autoreleasepool {
            PumpOnce(presenter);
        }
    }
}

static bool ValidDimensions(const HwsiPresenterConfig *cfg) {
    return cfg->width > 0 && cfg->height > 0 && cfg->slot_count >= 4u;
}

static bool ValidCreateArgs(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter) {
    if (!cfg || !out_presenter) {
        return false;
    }
    if (cfg->struct_size != 0 && cfg->struct_size < sizeof(HwsiPresenterConfig)) {
        return false;
    }
    if (!cfg->mtl_device || !cfg->ca_metal_layer) {
        return false;
    }
    if (!ValidDimensions(cfg) || !KnownPresentMode(cfg->mode)) {
        return false;
    }
    return true;
}

static HwsiResult InitPresenter(HwsiPresenter *presenter, const HwsiPresenterConfig *cfg) {
    presenter->device = (__bridge id<MTLDevice>)cfg->mtl_device;
    presenter->layer = (__bridge CAMetalLayer *)cfg->ca_metal_layer;
    presenter->telemetry = cfg->enable_presented_telemetry;
    if (!MapPixelFormat(cfg->pixel_format, &presenter->mtlFormat)) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    ConfigureLayer(presenter, cfg);
    presenter->presentQueue = [presenter->device newCommandQueue];
    if (!presenter->presentQueue) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    presenter->presentQueue.label = @"hwsi.present.queue";
    HwsiResult rc = BuildPipeline(presenter);
    if (rc != HWSI_OK) {
        return rc;
    }
    rc = RebuildTexturesUnlocked(presenter, cfg->slot_count, cfg->width, cfg->height);
    if (rc != HWSI_OK) {
        return rc;
    }
    presenter->waits.assign(cfg->slot_count, SlotWait{});
    presenter->ring = std::make_shared<RingState>(cfg->slot_count, cfg->width, cfg->height);
    presenter->textureGeneration = presenter->ring->stats().generation;
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    presenter->eventQueue = dispatch_queue_create("com.hedgehogwsi.presenter.events", attr);
    if (!presenter->eventQueue) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    presenter->listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:presenter->eventQueue];
    if (!presenter->listener) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    presenter->worker = std::thread(PresenterMain, presenter);
    return HWSI_OK;
}

static bool SlotSubmitFailed(HwsiResult submitted) {
    if (submitted == HWSI_OK) {
        return false;
    }
    return submitted != HWSI_ERROR_INVALID_STATE;
}

struct AcquiredIds {
    uint32_t index = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t generation = 0;
};

static bool TextureSizeMatches(id<MTLTexture> texture, uint32_t width, uint32_t height) {
    if (!texture) {
        return false;
    }
    return texture.width == width && texture.height == height;
}

static bool LookupMatchingTexture(HwsiPresenter *presenter, const AcquiredIds &ids, HwsiPresenterSlot *out_slot) {
    std::lock_guard<std::mutex> lock(presenter->texMu);
    if (ids.index >= presenter->textures.size()) {
        return false;
    }
    if (presenter->textureGeneration != ids.generation) {
        return false;
    }
    void *raw = presenter->textures[ids.index];
    id<MTLTexture> texture = raw ? (__bridge id<MTLTexture>)raw : nil;
    if (!TextureSizeMatches(texture, ids.width, ids.height)) {
        return false;
    }
    if (presenter->width != ids.width || presenter->height != ids.height) {
        return false;
    }
    out_slot->slot_index = ids.index;
    out_slot->generation = ids.generation;
    out_slot->width = ids.width;
    out_slot->height = ids.height;
    out_slot->mtl_texture = raw;
    return true;
}

static void DropMismatchedSlot(const std::shared_ptr<RingState> &ring, const AcquiredIds &ids) {
    const HwsiResult submitted = ring->markSubmitted(ids.index, ids.generation, 0);
    if (submitted == HWSI_ERROR_INVALID_ARGUMENT) {
        return;
    }
    (void)ring->markRenderCompleted(ids.index, ids.generation, 0);
}

static uint64_t RemainingTimeout(uint64_t start_ns, uint64_t timeout_ns) {
    const uint64_t elapsed = ElapsedSinceNs(start_ns);
    if (elapsed >= timeout_ns) {
        return 0;
    }
    return timeout_ns - elapsed;
}

static bool TimeoutElapsed(uint64_t start_ns, uint64_t timeout_ns) {
    return ElapsedSinceNs(start_ns) >= timeout_ns;
}

} // namespace

extern "C" {

void hwsi_presenter_default_config(HwsiPresenterConfig *out_cfg) {
    if (!out_cfg) {
        return;
    }
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->struct_size = static_cast<uint32_t>(sizeof(*out_cfg));
    out_cfg->pixel_format = HWSI_PIXEL_FORMAT_BGRA8_UNORM;
    out_cfg->slot_count = 4u;
    out_cfg->max_drawable_count = 3u;
    out_cfg->mode = HWSI_PRESENT_MODE_IMMEDIATE_ASYNC;
    out_cfg->framebuffer_only_drawable = true;
    out_cfg->enable_presented_telemetry = true;
}

HwsiResult hwsi_presenter_create(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter) {
    if (!ValidCreateArgs(cfg, out_presenter)) {
        if (out_presenter) {
            *out_presenter = nullptr;
        }
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    *out_presenter = nullptr;
    HwsiPresenter *presenter = new (std::nothrow) HwsiPresenter();
    if (!presenter) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    const HwsiResult rc = InitPresenter(presenter, cfg);
    if (rc != HWSI_OK) {
        hwsi_presenter_destroy(presenter);
        return rc;
    }
    *out_presenter = presenter;
    return HWSI_OK;
}

void hwsi_presenter_destroy(HwsiPresenter *presenter) {
    if (!presenter) {
        return;
    }
    if (presenter->layer && presenter->savedDisplaySyncValid) {
        // An offscreen synced layer can block inside nextDrawable. Force the
        // worker to observe shutdown, then give the borrowed layer its original sync.
        presenter->layer.displaySyncEnabled = NO;
    }
    if (presenter->ring) {
        presenter->ring->requestShutdown();
    }
    if (presenter->worker.joinable()) {
        presenter->worker.join();
    }
    if (presenter->layer && presenter->savedDisplaySyncValid) {
        presenter->layer.displaySyncEnabled = presenter->savedDisplaySync;
    }
    ReleaseAllWaits(presenter);
    {
        std::lock_guard<std::mutex> lock(presenter->texMu);
        DestroyOwnedTextures(presenter->textures);
        DestroyOwnedTextures(presenter->retired);
    }
    presenter->listener = nil;
    presenter->eventQueue = nil;
    presenter->pipeline = nil;
    presenter->presentQueue = nil;
    presenter->layer = nil;
    presenter->device = nil;
    presenter->ring.reset();
    delete presenter;
}

HwsiResult hwsi_presenter_resize(HwsiPresenter *presenter, uint32_t width, uint32_t height) {
    if (!presenter || width == 0 || height == 0) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    {
        std::lock_guard<std::mutex> lock(presenter->texMu);
        const uint32_t count = static_cast<uint32_t>(presenter->textures.size());
        const HwsiResult rc = RebuildTexturesUnlocked(presenter, count, width, height);
        if (rc != HWSI_OK) {
            return rc;
        }
        const uint64_t new_generation = presenter->ring->resize(width, height);
        presenter->textureGeneration = new_generation;
        ClearStaleWaits(presenter, new_generation);
    }
    presenter->layer.drawableSize = CGSizeMake(width, height);
    return HWSI_OK;
}

HwsiResult hwsi_presenter_acquire_slot(HwsiPresenter *presenter, uint64_t timeout_ns, HwsiPresenterSlot *out_slot) {
    if (!presenter || !out_slot || !presenter->ring) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    std::memset(out_slot, 0, sizeof(*out_slot));
    const uint64_t started = SteadyNowNs();
    for (;;) {
        AcquiredIds ids;
        const HwsiResult rc = presenter->ring->acquireSlot(RemainingTimeout(started, timeout_ns),
                                                          ids.index, ids.generation, ids.width, ids.height);
        if (rc != HWSI_OK) {
            return rc;
        }
        if (LookupMatchingTexture(presenter, ids, out_slot)) {
            return HWSI_OK;
        }
        DropMismatchedSlot(presenter->ring, ids);
        if (TimeoutElapsed(started, timeout_ns)) {
            return HWSI_TIMEOUT;
        }
    }
}

HwsiResult hwsi_presenter_submit_slot(HwsiPresenter *presenter, uint32_t slot_index, uint64_t generation,
                                    void *mtl_shared_event, uint64_t signal_value, uint64_t present_id) {
    if (!presenter) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    const HwsiResult submitted = presenter->ring->markSubmitted(slot_index, generation, present_id);
    if (submitted != HWSI_OK) {
        return submitted;
    }
    id<MTLSharedEvent> event = (__bridge id<MTLSharedEvent>)mtl_shared_event;
    if (!event) {
        ClearMatchingWait(presenter, slot_index, generation);
        return presenter->ring->markRenderCompleted(slot_index, generation, present_id);
    }
    StoreSlotWait(presenter, slot_index, event, signal_value, generation);
    ScheduleEventReady(presenter, slot_index, generation, present_id, event, signal_value);
    return HWSI_OK;
}

HwsiResult hwsi_presenter_notify_slot_ready(HwsiPresenter *presenter, uint32_t slot_index,
                                          uint64_t generation, uint64_t present_id) {
    if (!presenter) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    const HwsiResult submitted = presenter->ring->markSubmitted(slot_index, generation, present_id);
    if (SlotSubmitFailed(submitted)) {
        return submitted;
    }
    const HwsiResult completed = presenter->ring->markRenderCompleted(slot_index, generation, present_id);
    if (completed != HWSI_OK && completed != HWSI_OUT_OF_DATE) {
        return completed;
    }
    ClearMatchingWait(presenter, slot_index, generation);
    return completed;
}

HwsiResult hwsi_presenter_drain(HwsiPresenter *presenter, uint64_t timeout_ns) {
    if (!presenter || !presenter->ring) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    const HwsiResult rc = presenter->ring->drain(timeout_ns);
    if (rc == HWSI_OK) {
        std::lock_guard<std::mutex> lock(presenter->texMu);
        DestroyOwnedTextures(presenter->retired);
    }
    return rc;
}

uint32_t hwsi_presenter_take_receipts(HwsiPresenter *presenter, HwsiPresentReceipt *out_receipts, uint32_t max_count) {
    if (!presenter || !presenter->ring) {
        return 0;
    }
    if (!out_receipts && max_count > 0) {
        return 0;
    }
    return presenter->ring->takeReceipts(out_receipts, max_count);
}

HwsiResult hwsi_presenter_get_stats(const HwsiPresenter *presenter, HwsiPresenterStats *out_stats) {
    if (!presenter || !presenter->ring || !out_stats) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    const uint32_t struct_size = out_stats->struct_size;
    *out_stats = presenter->ring->stats();
    out_stats->struct_size = struct_size != 0 ? struct_size : static_cast<uint32_t>(sizeof(*out_stats));
    return HWSI_OK;
}

} // extern "C"
