// Standalone asynchronous latest-completed-frame presenter.
// Objective-C++ ARC. Zero game-engine dependencies and no SDL.
//
// MAILBOX_VSYNC enables display sync. IMMEDIATE_ASYNC disables it.
// Both sample private intermediate textures with a fullscreen triangle
// so CAMetalLayer.framebufferOnly can stay YES.

#include "hedgehogwsi/hwsi_input.h"
#include "hedgehogwsi/hwsi_presenter.h"
#include "presenter/hwsi_ring_state.hpp"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread/qos.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#ifndef MTLLanguageVersion3_1
#define MTLLanguageVersion3_1 ((MTLLanguageVersion)((3u << 16) + 1u))
#endif
#ifndef MTLLanguageVersion2_4
#define MTLLanguageVersion2_4 ((MTLLanguageVersion)((2u << 16) + 4u))
#endif

using hedgehogwsi::hwsiGuarded;
using hedgehogwsi::RingState;
using hedgehogwsi::SubmissionKey;

constexpr uint64_t kReadyWaitNs = 100000000ull;
constexpr uint64_t kNilSpinFloorNs = 1000000ull;
constexpr auto kTeardownBudget = std::chrono::milliseconds(250);
// A worker can still be in nextDrawable for up to one second after shutdown.
constexpr auto kWorkerExitBudget = std::chrono::milliseconds(1200);

#if defined(HWSI_METAL_PRESENTER_TESTS)
void HwsiTestBeforeCommit(CAMetalLayer *layer, id<MTLCommandBuffer> buffer, std::mutex &commit_mu);
#endif

namespace hedgehogwsi {
struct SlotWait {
    id<MTLSharedEvent> event = nil;
    uint64_t value = 0;
};
} // namespace hedgehogwsi

struct MetalTextures final : hedgehogwsi::TextureGeneration {
    std::vector<id<MTLTexture>> slots;

    void *texture(uint32_t index) const noexcept override { return (__bridge void *)slots[index]; }
};

// A driver call may outlast the shutdown deadline. The worker holds only
// shared state and never references the caller's presenter handle.
struct PresenterState {
    id<MTLDevice> device = nil;
    CAMetalLayer *layer = nil;
    id<MTLCommandQueue> presentQueue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    dispatch_queue_t eventQueue = nullptr;
    MTLSharedEventListener *listener = nil;
    std::shared_ptr<RingState> ring;
    MTLPixelFormat mtlFormat = MTLPixelFormatBGRA8Unorm;
    bool telemetry = true;
    double mediaToSteadyNs = 0;
    // Lock order is resizeMu, commitMu, then the ring mutex.
    std::recursive_mutex resizeMu;
    bool resizing = false;
    std::mutex commitMu;
    std::mutex exitMu;
    std::condition_variable exitCv;
    bool exited = false;
};

struct SavedLayer {
    bool valid = false;
    BOOL displaySync = YES;
    BOOL allowsTimeout = YES;
    id<MTLDevice> device = nil;
    MTLPixelFormat format = MTLPixelFormatInvalid;
    BOOL framebufferOnly = YES;
    BOOL presentsWithTransaction = NO;
    CGSize size{};
    NSUInteger drawableCount = 0;
};

struct HwsiPresenter {
    std::shared_ptr<PresenterState> state = std::make_shared<PresenterState>();
    std::thread worker;
    SavedLayer saved;
    ~HwsiPresenter();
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

// Use one offset per presenter so callback jitter cannot turn equal Metal
// timestamps into a positive display interval.
static double MediaToSteadyOffsetNs() {
    const auto start = SteadyNowNs();
    const double media_ns = CACurrentMediaTime() * 1e9;
    return static_cast<double>(start) + ElapsedSinceNs(start) * 0.5 - media_ns;
}

static uint64_t SteadyNsFromMediaTime(double media_seconds, double offset_ns) {
    const double timestamp = media_seconds * 1e9 + offset_ns;
    return timestamp > 0 && timestamp < static_cast<double>(UINT64_MAX) ? static_cast<uint64_t>(timestamp) : 0;
}

static bool ValidMetalTime(double seconds) {
    return std::isfinite(seconds) && seconds > 0.0;
}

static uint64_t GpuDurationNs(id<MTLCommandBuffer> command_buffer) {
    if (!command_buffer) {
        return 0;
    }
    const double start = command_buffer.GPUStartTime;
    const double end = command_buffer.GPUEndTime;
    if (!ValidMetalTime(start) || !ValidMetalTime(end) || end <= start) {
        return 0;
    }
    const double duration_ns = (end - start) * 1e9 + 0.5;
    return duration_ns < static_cast<double>(UINT64_MAX) ? static_cast<uint64_t>(duration_ns) : 0;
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

static void ConfigureLayer(HwsiPresenter &handle, const HwsiPresenterConfig *cfg) {
    auto &state = *handle.state;
    CAMetalLayer *layer = state.layer;
    auto &saved = handle.saved;
    saved.displaySync = layer.displaySyncEnabled;
    saved.allowsTimeout = layer.allowsNextDrawableTimeout;
    saved.device = layer.device;
    saved.format = layer.pixelFormat;
    saved.framebufferOnly = layer.framebufferOnly;
    saved.presentsWithTransaction = layer.presentsWithTransaction;
    saved.size = layer.drawableSize;
    saved.drawableCount = layer.maximumDrawableCount;
    saved.valid = true;

    layer.allowsNextDrawableTimeout = YES;
    layer.device = state.device;
    layer.pixelFormat = state.mtlFormat;
    layer.framebufferOnly = cfg->framebuffer_only_drawable ? YES : NO;
    layer.presentsWithTransaction = NO;
    layer.drawableSize = CGSizeMake(cfg->width, cfg->height);
    layer.displaySyncEnabled = cfg->mode == HWSI_PRESENT_MODE_MAILBOX_VSYNC ? YES : NO;
    layer.maximumDrawableCount = cfg->max_drawable_count == 3 ? 3 : 2;
}

static void RestoreLayer(CAMetalLayer *layer, const SavedLayer &saved, bool rollback) {
    if (!saved.valid) {
        return;
    }
    hwsiGuarded([&] {
        layer.displaySyncEnabled = saved.displaySync;
        return HWSI_OK;
    });
    hwsiGuarded([&] {
        layer.allowsNextDrawableTimeout = saved.allowsTimeout;
        return HWSI_OK;
    });
    if (rollback) {
        hwsiGuarded([&] {
            layer.device = saved.device;
            return HWSI_OK;
        });
        hwsiGuarded([&] {
            layer.pixelFormat = saved.format;
            return HWSI_OK;
        });
        hwsiGuarded([&] {
            layer.framebufferOnly = saved.framebufferOnly;
            return HWSI_OK;
        });
        hwsiGuarded([&] {
            layer.presentsWithTransaction = saved.presentsWithTransaction;
            return HWSI_OK;
        });
        hwsiGuarded([&] {
            layer.drawableSize = saved.size;
            return HWSI_OK;
        });
        hwsiGuarded([&] {
            layer.maximumDrawableCount = saved.drawableCount;
            return HWSI_OK;
        });
    }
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

static HwsiResult BuildPipeline(PresenterState *presenter) {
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

static id<MTLTexture> MakePrivateTexture(id<MTLDevice> device, MTLPixelFormat format, uint32_t width,
                                         uint32_t height, uint32_t index) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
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

static std::shared_ptr<MetalTextures> MakeTextures(const PresenterState &state, uint32_t count, uint32_t width,
                                                   uint32_t height) {
    auto textures = std::make_shared<MetalTextures>();
    textures->slots.reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
        id<MTLTexture> texture = MakePrivateTexture(state.device, state.mtlFormat, width, height, index);
        if (!texture) {
            return nullptr;
        }
        textures->slots.push_back(texture);
    }
    return textures;
}

static HwsiResult ResizePresenter(PresenterState &state, uint32_t width, uint32_t height) {
    auto textures = MakeTextures(state, state.ring->slotCount(), width, height);
    if (!textures) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    std::lock_guard commit(state.commitMu);
    if (state.ring->isShuttingDown()) {
        return HWSI_ERROR_CANCELLED;
    }
    const CGSize previous = state.layer.drawableSize;
    const auto result = hwsiGuarded([&] {
        state.layer.drawableSize = CGSizeMake(width, height);
        return state.ring->resize(width, height, std::move(textures)) ? HWSI_OK : HWSI_ERROR_CANCELLED;
    });
    if (result != HWSI_OK) {
        hwsiGuarded([&] {
            state.layer.drawableSize = previous;
            return HWSI_OK;
        });
    }
    return result;
}

static HwsiResult ScheduleEventReady(const PresenterState &state, SubmissionKey key,
                                     const hedgehogwsi::SlotWait &wait) {
    const std::weak_ptr<RingState> weak = state.ring;
    MTLSharedEventNotificationBlock notify = ^(id<MTLSharedEvent> event, uint64_t value) {
        (void)event;
        (void)value;
        hwsiGuarded([&] {
            if (auto ring = weak.lock()) {
                return ring->markRenderCompleted(key);
            }
            return HWSI_ERROR_CANCELLED;
        });
    };
    [wait.event notifyListener:state.listener atValue:wait.value block:notify];
    return HWSI_OK;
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

static void RecordDisplayFeedback(RingState &ring, SubmissionKey key, id<MTLDrawable> presented,
                                  uint64_t acquire_ns, double offset_ns,
                                  const std::shared_ptr<std::atomic<uint64_t>> &gpu_ns) {
    const double time = presented.presentedTime;
    const bool dropped = !ValidMetalTime(time);
    const uint64_t timestamp = gpu_ns && !dropped ? SteadyNsFromMediaTime(time, offset_ns) : 0;
    const uint64_t duration = gpu_ns ? gpu_ns->load(std::memory_order_acquire) : 0;
    ring.recordPresentReceipt(key, timestamp, acquire_ns, duration, dropped);
}

static void AddPresentHandlers(const PresenterState &state, id<MTLCommandBuffer> buffer,
                               id<CAMetalDrawable> drawable, SubmissionKey key, uint64_t acquire_ns) {
    const std::weak_ptr<RingState> weak = state.ring;
    const double offset_ns = state.mediaToSteadyNs;
    // Keep timing independent of the command buffer's lifetime. The drawable
    // handler must still report displayed vs dropped when timing is disabled.
    const auto gpu_ns = state.telemetry ? std::make_shared<std::atomic<uint64_t>>(0) : nullptr;
    [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
        auto ring = weak.lock();
        if (!ring || !ring->callbacksValid()) {
            return;
        }
        const auto result = hwsiGuarded([&] {
            RecordDisplayFeedback(*ring, key, presented, acquire_ns, offset_ns, gpu_ns);
            return HWSI_OK;
        });
        if (result != HWSI_OK) {
            ring->recordPresentReceipt(key, 0, acquire_ns, 0, true);
        }
    }];
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        auto ring = weak.lock();
        if (!ring || !ring->callbacksValid()) {
            return;
        }
        const auto result = hwsiGuarded([&] {
            if (completed.status != MTLCommandBufferStatusCompleted) {
                return HWSI_ERROR_DEVICE_LOST;
            }
            const uint64_t duration = gpu_ns ? GpuDurationNs(completed) : 0;
            if (gpu_ns) {
                gpu_ns->store(duration, std::memory_order_release);
            }
            ring->releasePresentingSlot(key, duration);
            return HWSI_OK;
        });
        if (result != HWSI_OK) {
            ring->finishPresenting(key, 0, acquire_ns, 0, true);
        }
    }];
}

static HwsiResult CommitPresent(PresenterState &state, id<CAMetalDrawable> drawable,
                                const RingState::ClaimedFrame &frame, uint64_t acquire_ns) {
    id<MTLTexture> source = (__bridge id<MTLTexture>)frame.textures->texture(frame.key.slot);
    id<MTLCommandBuffer> buffer = [state.presentQueue commandBuffer];
    if (!buffer) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    buffer.label = @"hwsi.present";
    if (frame.wait) {
        [buffer encodeWaitForEvent:frame.wait->event value:frame.wait->value];
    }
    if (!EncodeFullscreen(buffer, state.pipeline, source, drawable)) {
        return HWSI_ERROR_INTERNAL;
    }
    AddPresentHandlers(state, buffer, drawable, frame.key, acquire_ns);
#if defined(HWSI_METAL_PRESENTER_TESTS)
    HwsiTestBeforeCommit(state.layer, buffer, state.commitMu);
#endif
    std::lock_guard commit(state.commitMu);
    if (!state.ring->prepareForCommit(frame.key)) {
        return HWSI_ERROR_CANCELLED;
    }
    [buffer presentDrawable:drawable];
    [buffer commit];
    return HWSI_OK;
}

static void PumpOnce(PresenterState &state) {
    uint64_t generation = 0;
    if (state.ring->waitForReadyFrame(kReadyWaitNs, &generation) != HWSI_OK) {
        return;
    }
    // Let nextDrawable pace the worker. Waiting for the previous display
    // callback can miss WindowServer's deadline for the next refresh.
    const uint64_t started = state.telemetry ? SteadyNowNs() : 0;
    id<CAMetalDrawable> drawable = [state.layer nextDrawable];
    const uint64_t acquire_ns = state.telemetry ? ElapsedSinceNs(started) : 0;
    if (!drawable) {
        state.ring->recordNilDrawable(acquire_ns);
        if (acquire_ns < kNilSpinFloorNs) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return;
    }

    RingState::ClaimedFrame frame{};
    if (!state.ring->claimFreshestReady(frame, generation)) {
        return;
    }
    const auto result = hwsiGuarded([&] { return CommitPresent(state, drawable, frame, acquire_ns); });
    if (result != HWSI_OK && result != HWSI_ERROR_CANCELLED) {
        state.ring->finishPresenting(frame.key, 0, acquire_ns, 0, true);
    }
}

static void PresenterMain(std::shared_ptr<PresenterState> state) {
    const auto result = hwsiGuarded([&] {
        (void)hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_PRESENTER_WORKER);
        while (!state->ring->isShuttingDown()) {
            @autoreleasepool {
                PumpOnce(*state);
            }
        }
        return HWSI_OK;
    });
    if (result != HWSI_OK) {
        state->ring->requestShutdown();
    }
    std::lock_guard lock(state->exitMu);
    state->exited = true;
    state->exitCv.notify_all();
}

static HwsiResult InitPresenter(HwsiPresenter &handle, const HwsiPresenterConfig *cfg) {
    auto &state = *handle.state;
    if (!MapPixelFormat(cfg->pixel_format, &state.mtlFormat)) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    state.device = (__bridge id<MTLDevice>)cfg->mtl_device;
    const uint32_t bytes_per_pixel = cfg->pixel_format == HWSI_PIXEL_FORMAT_RGBA16_FLOAT ? 8u : 4u;
    const auto slot_count = hedgehogwsi::chooseBudgetedSlotCount(
        cfg->slot_count, cfg->width, cfg->height, bytes_per_pixel, state.device.recommendedMaxWorkingSetSize);
    if (!slot_count) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    state.layer = (__bridge CAMetalLayer *)cfg->ca_metal_layer;
    state.telemetry = cfg->enable_presented_telemetry;
    state.mediaToSteadyNs = state.telemetry ? MediaToSteadyOffsetNs() : 0;
    state.presentQueue = [state.device newCommandQueue];
    if (!state.presentQueue) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    state.presentQueue.label = @"hwsi.present.queue";
    const auto result = BuildPipeline(&state);
    if (result != HWSI_OK) {
        return result;
    }
    auto textures = MakeTextures(state, slot_count, cfg->width, cfg->height);
    if (!textures) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    state.ring = std::make_shared<RingState>(slot_count, cfg->width, cfg->height, std::move(textures),
                                             state.telemetry, bytes_per_pixel);
    dispatch_queue_attr_t attr =
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    state.eventQueue = dispatch_queue_create("com.hedgehogwsi.presenter.events", attr);
    if (!state.eventQueue) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    state.listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:state.eventQueue];
    if (!state.listener) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    ConfigureLayer(handle, cfg);
    handle.worker = std::thread(PresenterMain, handle.state);
    return HWSI_OK;
}

} // namespace

HwsiPresenter::~HwsiPresenter() {
    const bool rollback = !worker.joinable();
    const auto deadline = std::chrono::steady_clock::now() + kTeardownBudget;
    hwsiGuarded([&] {
        if (state->ring) {
            state->ring->requestShutdown(deadline);
        }
        if (worker.joinable() && worker.get_id() != std::this_thread::get_id()) {
            std::unique_lock lock(state->exitMu);
            if (state->exitCv.wait_for(lock, kWorkerExitBudget, [this] { return state->exited; })) {
                lock.unlock();
                worker.join();
            }
        }
        return HWSI_OK;
    });
    if (worker.joinable()) {
        worker.detach();
        // The worker still owns the layer and may be inside a driver call.
        return;
    }
    RestoreLayer(state->layer, saved, rollback);
}

extern "C" {

void hwsi_presenter_default_config(HwsiPresenterConfig *out_cfg) {
    hwsiGuarded([&] { return hedgehogwsi::defaultPresenterConfig(out_cfg); });
}

HwsiResult hwsi_presenter_create(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter) {
    return hwsiGuarded([&] {
        const auto validation = hedgehogwsi::validatePresenterCreate(cfg, out_presenter);
        if (validation != HWSI_OK) {
            return validation;
        }
        if (!cfg->mtl_device || !cfg->ca_metal_layer || !cfg->width || !cfg->height) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        auto presenter = std::make_unique<HwsiPresenter>();
        const auto result = InitPresenter(*presenter, cfg);
        if (result == HWSI_OK) {
            *out_presenter = presenter.release();
        }
        return result;
    });
}

void hwsi_presenter_destroy(HwsiPresenter *presenter) {
    hwsiGuarded([&] {
        delete presenter;
        return HWSI_OK;
    });
}

HwsiResult hwsi_presenter_resize(HwsiPresenter *presenter, uint32_t width, uint32_t height) {
    return hwsiGuarded([&] {
        if (!presenter || !width || !height) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        const auto state = presenter->state;
        std::lock_guard lock(state->resizeMu);
        // A layer observer can re-enter synchronously from setDrawableSize:.
        if (state->resizing) {
            return HWSI_ERROR_INVALID_STATE;
        }
        state->resizing = true;
        const auto result = hwsiGuarded([&] { return ResizePresenter(*state, width, height); });
        state->resizing = false;
        return result;
    });
}

HwsiResult hwsi_presenter_acquire_slot(HwsiPresenter *presenter, uint64_t timeout_ns,
                                       HwsiPresenterSlot *out_slot) {
    return hwsiGuarded([&] {
        if (!presenter || !out_slot) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        *out_slot = {};
        const auto ring = presenter->state->ring;
        return ring->acquireSlot(timeout_ns, *out_slot);
    });
}

HwsiResult hwsi_presenter_submit_slot(HwsiPresenter *presenter, uint32_t slot_index, uint64_t generation,
                                      void *mtl_shared_event, uint64_t signal_value, uint64_t present_id) {
    return hwsiGuarded([&] {
        if (!presenter) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        const auto state = presenter->state;
        std::shared_ptr<hedgehogwsi::SlotWait> wait;
        if (mtl_shared_event) {
            wait = std::make_shared<hedgehogwsi::SlotWait>();
            wait->event = (__bridge id<MTLSharedEvent>)mtl_shared_event;
            wait->value = signal_value;
        }
        SubmissionKey key{};
        const auto result = state->ring->markSubmitted(slot_index, generation, present_id, key, wait);
        if (result != HWSI_OK) {
            return result;
        }
        if (!wait) {
            return state->ring->markRenderCompleted(key);
        }
        const auto scheduled = hwsiGuarded([&] { return ScheduleEventReady(*state, key, *wait); });
        if (scheduled != HWSI_OK) {
            state->ring->cancelSubmission(key);
        }
        return scheduled;
    });
}

HwsiResult hwsi_presenter_notify_slot_ready(HwsiPresenter *presenter, uint32_t slot_index, uint64_t generation,
                                            uint64_t present_id) {
    return hwsiGuarded([&] {
        if (!presenter) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        const auto ring = presenter->state->ring;
        return ring->notifySlotReady(slot_index, generation, present_id);
    });
}

HwsiResult hwsi_presenter_drain(HwsiPresenter *presenter, uint64_t timeout_ns) {
    return hwsiGuarded([&] {
        if (!presenter) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        const auto ring = presenter->state->ring;
        return ring->drain(timeout_ns);
    });
}

uint32_t hwsi_presenter_take_receipts(HwsiPresenter *presenter, HwsiPresentReceipt *out_receipts,
                                      uint32_t max_count) {
    uint32_t count = 0;
    hwsiGuarded([&] {
        if (presenter) {
            count = presenter->state->ring->takeReceipts(out_receipts, max_count);
        }
        return HWSI_OK;
    });
    return count;
}

HwsiResult hwsi_presenter_get_stats(const HwsiPresenter *presenter, HwsiPresenterStats *out_stats) {
    return hwsiGuarded([&] {
        if (!presenter) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        const auto stats = presenter->state->ring->stats();
        return hedgehogwsi::copyPresenterStats(&stats, out_stats);
    });
}

} // extern "C"
