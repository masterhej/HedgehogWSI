// macOS integration tests for the asynchronous latest-completed-frame presenter.
// Builds a real MTLDevice and CAMetalLayer. Safe under MTL_DEBUG_LAYER and
// MTL_SHADER_VALIDATION.

#include "hedgehogwsi/hwsi_presenter.h"

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <dispatch/dispatch.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

@interface FailingPresenterLayer : CAMetalLayer
@property(nonatomic) BOOL failNextCountChange;
@property(nonatomic) BOOL failDeviceRestore;
@property(nonatomic) BOOL failNextDeviceChange;
@property(nonatomic) BOOL failCommit;
@property(nonatomic, assign) HwsiPresenter *resizeOnChange;
@property(nonatomic) HwsiResult nestedResult;
@end

@implementation FailingPresenterLayer
- (void)setDevice:(id<MTLDevice>)device {
    if (self.failNextDeviceChange) {
        self.failNextDeviceChange = NO;
        [NSException raise:NSInternalInconsistencyException format:@"Test device restore failed"];
    }
    [super setDevice:device];
}
- (void)setMaximumDrawableCount:(NSUInteger)count {
    [super setMaximumDrawableCount:count];
    if (self.failNextCountChange) {
        self.failNextCountChange = NO;
        self.failNextDeviceChange = self.failDeviceRestore;
        [NSException raise:NSInternalInconsistencyException format:@"Test layer configuration failed"];
    }
}
- (void)setDrawableSize:(CGSize)size {
    [super setDrawableSize:size];
    HwsiPresenter *presenter = self.resizeOnChange;
    if (presenter) {
        self.resizeOnChange = nullptr;
        self.nestedResult = hwsi_presenter_resize(presenter, 32, 32);
        [NSException raise:NSInternalInconsistencyException format:@"Test resize failed after mutation"];
    }
}
@end

static bool WaitForSignal(dispatch_semaphore_t signal) {
    return dispatch_semaphore_wait(signal, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0;
}

@interface RendezvousLayer : CAMetalLayer
@property(nonatomic, strong) dispatch_semaphore_t entered;
@property(nonatomic, strong) dispatch_semaphore_t resumeWorker;
@property(nonatomic, strong) dispatch_semaphore_t leaving;
@property(nonatomic) BOOL blockDrawable;
@property(nonatomic, strong) id<MTLCommandBuffer> pendingBuffer;
@property(nonatomic) BOOL resizeExcludedCommit;
@end

@implementation RendezvousLayer
- (id<CAMetalDrawable>)nextDrawable {
    if (!self.blockDrawable) {
        return [super nextDrawable];
    }
    dispatch_semaphore_signal(self.entered);
    WaitForSignal(self.resumeWorker);
    dispatch_semaphore_signal(self.leaving);
    return nil;
}
- (void)setDrawableSize:(CGSize)size {
    [super setDrawableSize:size];
    if (self.pendingBuffer) {
        // The layer has changed but the ring still has the old generation.
        dispatch_semaphore_signal(self.resumeWorker);
        if (!WaitForSignal(self.leaving)) {
            [NSException raise:NSInternalInconsistencyException format:@"Commit rendezvous timed out"];
        }
    }
}
@end

static RendezvousLayer *MakeRendezvousLayer(BOOL block_drawable) {
    RendezvousLayer *layer = [RendezvousLayer layer];
    layer.entered = dispatch_semaphore_create(0);
    layer.resumeWorker = dispatch_semaphore_create(0);
    layer.leaving = dispatch_semaphore_create(0);
    layer.blockDrawable = block_drawable;
    return layer;
}

#if defined(HWSI_METAL_PRESENTER_TESTS)
void HwsiTestBeforeCommit(CAMetalLayer *layer, id<MTLCommandBuffer> buffer, std::mutex &commit_mu) {
    if ([layer isKindOfClass:[FailingPresenterLayer class]] && ((FailingPresenterLayer *)layer).failCommit) {
        [NSException raise:NSInternalInconsistencyException format:@"Test presentation failed"];
    }
    if (![layer isKindOfClass:[RendezvousLayer class]]) {
        return;
    }
    RendezvousLayer *gate = (RendezvousLayer *)layer;
    gate.pendingBuffer = buffer;
    dispatch_semaphore_signal(gate.entered);
    if (WaitForSignal(gate.resumeWorker)) {
        std::unique_lock probe(commit_mu, std::try_to_lock);
        gate.resizeExcludedCommit = !probe.owns_lock();
    }
    dispatch_semaphore_signal(gate.leaving);
}
#endif

static int g_fails = 0;

static void Check(bool cond, const char *expr, int line) {
    if (cond) {
        return;
    }
    std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, line, expr);
    g_fails += 1;
}

#define CHECK(cond) Check((cond), #cond, __LINE__)

static CAMetalLayer *MakeTestLayer(id<MTLDevice> device) {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.drawableSize = CGSizeMake(128, 128);
    layer.frame = CGRectMake(0, 0, 128, 128);
    layer.framebufferOnly = YES;
    return layer;
}

static HwsiPresenterConfig MakeCfg(id<MTLDevice> device, CAMetalLayer *layer, HwsiPresentMode mode,
                                   HwsiPixelFormat format) {
    HwsiPresenterConfig cfg{};
    hwsi_presenter_default_config(&cfg);
    cfg.mtl_device = (__bridge void *)device;
    cfg.ca_metal_layer = (__bridge void *)layer;
    cfg.width = 128;
    cfg.height = 128;
    cfg.pixel_format = format;
    cfg.mode = mode;
    cfg.slot_count = 4;
    cfg.framebuffer_only_drawable = true;
    cfg.enable_presented_telemetry = true;
    return cfg;
}

static void TestDefaultConfig() {
    HwsiPresenterConfig cfg{};
    hwsi_presenter_default_config(nullptr);
    hwsi_presenter_default_config(&cfg);
    CHECK(cfg.struct_size == sizeof(cfg));
    CHECK(cfg.slot_count == 4u);
    CHECK(cfg.mode == HWSI_PRESENT_MODE_IMMEDIATE_ASYNC);
    CHECK(cfg.max_drawable_count == 2u);
    CHECK(cfg.pixel_format == HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    CHECK(cfg.framebuffer_only_drawable);
    CHECK(cfg.enable_presented_telemetry);
}

static void TestInvalidArgs() {
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(nullptr, &presenter) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(presenter == nullptr);
    HwsiPresenterConfig cfg{};
    hwsi_presenter_default_config(&cfg);
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_INVALID_ARGUMENT);
    cfg.struct_size = 4;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_acquire_slot(nullptr, 0, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_resize(nullptr, 1, 1) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_drain(nullptr, 0) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_submit_slot(nullptr, 0, 0, nullptr, 0, 0) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_notify_slot_ready(nullptr, 0, 0, 0) == HWSI_ERROR_INVALID_ARGUMENT);
    HwsiPresenterStats stats{};
    CHECK(hwsi_presenter_get_stats(nullptr, &stats) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_take_receipts(nullptr, nullptr, 1) == 0u);
    hwsi_presenter_destroy(nullptr);
}

static void TestRejectsSmallRing(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg =
        MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    for (cfg.slot_count = 1; cfg.slot_count <= 3; ++cfg.slot_count) {
        HwsiPresenter *presenter = nullptr;
        CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_INVALID_ARGUMENT);
        CHECK(presenter == nullptr);
        hwsi_presenter_destroy(presenter);
    }
}

static void CheckRingAllocation(const HwsiPresenterConfig &cfg, uint32_t expected) {
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    const uint64_t bpp = cfg.pixel_format == HWSI_PIXEL_FORMAT_RGBA16_FLOAT ? 8u : 4u;
    CHECK(stats.ring_vram_bytes == bpp * cfg.width * cfg.height * expected);
    HwsiPresenterSlot slot{};
    for (uint32_t i = 0; i < expected; ++i) {
        CHECK(hwsi_presenter_acquire_slot(presenter, 0, &slot) == HWSI_OK);
        CHECK(slot.mtl_texture != nullptr);
    }
    CHECK(hwsi_presenter_acquire_slot(presenter, 0, &slot) == HWSI_TIMEOUT);
    hwsi_presenter_destroy(presenter);
}

static void TestBudgetedRing(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.slot_count = 0;
    CheckRingAllocation(cfg, 4);

    const uint64_t working_set = device.recommendedMaxWorkingSetSize;
    if (!working_set) {
        return;
    }
    // Use 128 MiB slots to limit the number of textures on high-memory devices.
    cfg.width = 4096;
    cfg.height = 4096;
    cfg.pixel_format = HWSI_PIXEL_FORMAT_RGBA16_FLOAT;
    const uint64_t capacity = working_set / 32 / (8ull * cfg.width * cfg.height);
    CHECK(capacity < UINT32_MAX);
    if (capacity < UINT32_MAX) {
        const uint32_t expected = capacity < 4 ? 4u : static_cast<uint32_t>(capacity);
        cfg.slot_count = expected + 1;
        CheckRingAllocation(cfg, expected);
    }
}

static void TestRejectedModes(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    layer.displaySyncEnabled = NO;
    layer.allowsNextDrawableTimeout = NO;
    layer.maximumDrawableCount = 2;
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_FIFO_DIRECT, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.width = 64;
    auto *sentinel = reinterpret_cast<HwsiPresenter *>(&cfg);
    HwsiPresenter *presenter = sentinel;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_UNSUPPORTED);
    CHECK(presenter == nullptr);
    presenter = sentinel;
    cfg.mode = HWSI_PRESENT_MODE_MAX_ENUM;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(presenter == nullptr);
    CHECK(layer.displaySyncEnabled == NO);
    CHECK(layer.allowsNextDrawableTimeout == NO);
    CHECK(layer.maximumDrawableCount == 2);
    CHECK(layer.drawableSize.width == 128);
}

static void TestLayerRollback(id<MTLDevice> device, bool fail_device_restore) {
    FailingPresenterLayer *layer = [FailingPresenterLayer layer];
    layer.device = device;
    layer.displaySyncEnabled = YES;
    layer.allowsNextDrawableTimeout = NO;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
    layer.framebufferOnly = NO;
    layer.presentsWithTransaction = YES;
    layer.drawableSize = CGSizeMake(32, 32);
    layer.maximumDrawableCount = 2;
    layer.failDeviceRestore = fail_device_restore;
    layer.failNextCountChange = YES;
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.max_drawable_count = 3;
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_INTERNAL);
    CHECK(presenter == nullptr);
    CHECK(!layer.failNextCountChange && !layer.failNextDeviceChange);
    CHECK(layer.displaySyncEnabled == YES);
    CHECK(layer.allowsNextDrawableTimeout == NO);
    CHECK(layer.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB);
    CHECK(layer.framebufferOnly == NO);
    CHECK(layer.presentsWithTransaction == YES);
    CHECK(layer.drawableSize.width == 32);
    CHECK(layer.maximumDrawableCount == 2);
    hwsi_presenter_destroy(presenter);
}

static void TestResizeRollback(id<MTLDevice> device) {
    FailingPresenterLayer *layer = [FailingPresenterLayer layer];
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    layer.resizeOnChange = presenter;
    CHECK(hwsi_presenter_resize(presenter, 64, 64) == HWSI_ERROR_INTERNAL);
    CHECK(layer.nestedResult == HWSI_ERROR_INVALID_STATE);
    CHECK(layer.drawableSize.width == 128);
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.generation == 1);
    CHECK(stats.ring_vram_bytes == 4ull * 128 * 128 * 4);
    CHECK(hwsi_presenter_resize(presenter, 64, 64) == HWSI_OK);
    CHECK(layer.drawableSize.width == 64);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.generation == 2);
    CHECK(stats.ring_vram_bytes == 4ull * 64 * 64 * 4);
    hwsi_presenter_destroy(presenter);
}

static void CheckStatsBounds(HwsiPresenter *presenter) {
    struct Guarded {
        HwsiPresenterStats stats;
        uint64_t sentinel;
    };
    Guarded out{};
    std::memset(&out, 0xa5, sizeof(out));
    CHECK(hwsi_presenter_get_stats(presenter, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    constexpr uint32_t prefix = offsetof(HwsiPresenterStats, last_acquire_wait_ns) + sizeof(uint64_t);
    for (uint32_t size = 0; size < prefix; ++size) {
        out.stats.struct_size = size;
        Guarded before{};
        std::memcpy(&before, &out, sizeof(out));
        CHECK(hwsi_presenter_get_stats(presenter, &out.stats) == HWSI_ERROR_INVALID_ARGUMENT);
        CHECK(std::memcmp(&out, &before, sizeof(out)) == 0);
    }
    out.stats.struct_size = prefix;
    CHECK(hwsi_presenter_get_stats(presenter, &out.stats) == HWSI_OK);
    CHECK(out.stats.struct_size == prefix);
    CHECK(out.stats.last_acquire_wait_ns == 0);
    CHECK(out.stats.last_presented_time_ns == 0xa5a5a5a5a5a5a5a5ull);
    out.stats.struct_size = sizeof(out.stats);
    CHECK(hwsi_presenter_get_stats(presenter, &out.stats) == HWSI_OK);
    CHECK(out.stats.last_presented_time_ns == 0);
    CHECK(out.stats.present_gpu_samples == 0);
    CHECK(out.stats.ring_vram_bytes == 4ull * 128 * 128 * 4);
    out.stats.struct_size = sizeof(out);
    CHECK(hwsi_presenter_get_stats(presenter, &out.stats) == HWSI_OK);
    CHECK(out.stats.struct_size == sizeof(out));
    CHECK(out.sentinel == 0xa5a5a5a5a5a5a5a5ull);
}

static void TestPresentMode(id<MTLDevice> device, HwsiPresentMode mode, BOOL sync, NSUInteger drawables) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg = MakeCfg(device, layer, mode, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    CHECK(layer.displaySyncEnabled == sync);
    CHECK(layer.maximumDrawableCount == drawables);
    CHECK(layer.framebufferOnly == YES);
    CHECK(layer.pixelFormat == MTLPixelFormatBGRA8Unorm);
    if (presenter) {
        hwsi_presenter_destroy(presenter);
    }
}

static void TestFormatCreates(id<MTLDevice> device, HwsiPixelFormat format, MTLPixelFormat metal_format) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_MAILBOX_VSYNC, format);
    cfg.width = 64;
    cfg.height = 64;
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    CHECK(layer.pixelFormat == metal_format);
    CHECK(layer.displaySyncEnabled == YES);
    CHECK(layer.maximumDrawableCount == 2u);
    if (presenter) {
        const uint64_t bpp = format == HWSI_PIXEL_FORMAT_RGBA16_FLOAT ? 8u : 4u;
        HwsiPresenterStats stats{};
        stats.struct_size = sizeof(stats);
        CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
        CHECK(stats.ring_vram_bytes == 4 * 64 * 64 * bpp);
        CHECK(hwsi_presenter_resize(presenter, 96, 80) == HWSI_OK);
        CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
        CHECK(stats.ring_vram_bytes == 4 * 96 * 80 * bpp);
        hwsi_presenter_destroy(presenter);
    }
}

static bool EncodeClear(id<MTLCommandBuffer> command_buffer, id<MTLTexture> texture) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!command_buffer || !texture || !pass) {
        return false;
    }
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.15, 0.35, 0.55, 1.0);
    id<MTLRenderCommandEncoder> encoder = [command_buffer renderCommandEncoderWithDescriptor:pass];
    if (!encoder) {
        return false;
    }
    [encoder endEncoding];
    return true;
}

static bool ClearTexture(id<MTLDevice> device, id<MTLTexture> texture, id<MTLSharedEvent> event, uint64_t value,
                         bool wait_done) {
    if (!device || !texture) {
        return false;
    }
    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> command_buffer = queue ? [queue commandBuffer] : nil;
    if (!command_buffer || !EncodeClear(command_buffer, texture)) {
        return false;
    }
    if (event) {
        [command_buffer encodeSignalEvent:event value:value];
    }
    [command_buffer commit];
    if (!wait_done) {
        return true;
    }
    [command_buffer waitUntilCompleted];
    return command_buffer.status == MTLCommandBufferStatusCompleted;
}

static void CheckPrivateTexture(const HwsiPresenterSlot &slot) {
    id<MTLTexture> texture = (__bridge id<MTLTexture>)slot.mtl_texture;
    CHECK(texture != nil);
    CHECK(texture.storageMode == MTLStorageModePrivate);
    CHECK((texture.usage & MTLTextureUsageRenderTarget) != 0);
    CHECK((texture.usage & MTLTextureUsageShaderRead) != 0);
    CHECK(texture.pixelFormat == MTLPixelFormatBGRA8Unorm);
    CHECK(texture.width == 128u);
    CHECK(texture.height == 128u);
    CHECK(slot.generation != 0u);
    CHECK(slot.width == 128u);
    CHECK(slot.height == 128u);
}

static void CheckTimedReceipts(HwsiPresenter *presenter, const HwsiPresentReceipt *receipts, uint32_t count) {
    uint64_t samples = 0;
    uint64_t gpu_ns = 0;
    uint64_t displayed = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &receipt = receipts[i];
        CHECK((receipt.presented_time_ns > 0) == (!receipt.was_dropped && !receipt.was_superseded));
        displayed += receipt.presented_time_ns > 0;
        samples += receipt.present_gpu_ns > 0;
        gpu_ns += receipt.present_gpu_ns;
    }
    // An unattached layer can release the GPU slot without reporting scanout.
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.frames_presented >= displayed);
    CHECK((stats.last_presented_time_ns > 0) == (stats.frames_presented > 0));
    CHECK(stats.displayed_interval_count == 0 || stats.displayed_interval_count < stats.frames_presented);
    CHECK((stats.last_displayed_interval_ns > 0) == (stats.displayed_interval_count > 0));
    CHECK(stats.last_displayed_interval_ns <= stats.max_displayed_interval_ns);
    CHECK(stats.max_displayed_interval_ns <= stats.total_displayed_interval_ns);
    CHECK(stats.present_gpu_samples >= samples);
    CHECK(stats.present_gpu_samples <= stats.frames_submitted);
    CHECK(stats.total_present_gpu_ns >= gpu_ns);
    CHECK((stats.last_present_gpu_ns > 0) == (stats.present_gpu_samples > 0));
    if (count == stats.frames_submitted) {
        CHECK(stats.frames_presented == displayed);
        CHECK(stats.present_gpu_samples == samples);
        CHECK(stats.total_present_gpu_ns == gpu_ns);
    }
}

static void TestAcquireNotifyResizeDrain(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg =
        MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    CHECK(layer.displaySyncEnabled == NO);
    CHECK(layer.maximumDrawableCount == 2u);

    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.struct_size == sizeof(stats));
    CheckStatsBounds(presenter);

    HwsiPresenterSlot slot{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot) == HWSI_OK);
    CheckPrivateTexture(slot);

    id<MTLTexture> texture = (__bridge id<MTLTexture>)slot.mtl_texture;
    id<MTLSharedEvent> event = [device newSharedEvent];
    CHECK(event != nil);
    CHECK(ClearTexture(device, texture, event, 1, false));
    CHECK(hwsi_presenter_submit_slot(presenter, slot.slot_index, slot.generation, (__bridge void *)event, 1,
                                     1) == HWSI_OK);

    HwsiPresenterSlot slot2{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot2) == HWSI_OK);
    id<MTLTexture> texture2 = (__bridge id<MTLTexture>)slot2.mtl_texture;
    CHECK(ClearTexture(device, texture2, nil, 0, true));
    CHECK(hwsi_presenter_notify_slot_ready(presenter, slot2.slot_index, slot2.generation, 2) == HWSI_OK);
    HwsiPresenterSlot held{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 0, &held) == HWSI_OK);

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    HwsiPresentReceipt receipts[8];
    std::memset(receipts, 0, sizeof(receipts));
    const uint32_t count = hwsi_presenter_take_receipts(presenter, receipts, 8);
    CHECK(count <= 8u);
    CheckTimedReceipts(presenter, receipts, count);

    CHECK(hwsi_presenter_resize(presenter, 160, 96) == HWSI_OK);
    CHECK(static_cast<NSUInteger>(layer.drawableSize.width) == 160u);
    CHECK(static_cast<NSUInteger>(layer.drawableSize.height) == 96u);
    id<MTLTexture> survived = (__bridge id<MTLTexture>)held.mtl_texture;
    CHECK(survived != nil);
    CHECK(survived.width == 128u);
    CHECK(survived.height == 128u);
    CHECK(hwsi_presenter_notify_slot_ready(presenter, held.slot_index, held.generation, 0) == HWSI_OUT_OF_DATE);

    HwsiPresenterSlot slot3{};
    const HwsiResult acquired = hwsi_presenter_acquire_slot(presenter, 200000000ull, &slot3);
    CHECK(acquired == HWSI_OK);
    if (acquired == HWSI_OK) {
        CHECK(slot3.width == 160u);
        CHECK(slot3.height == 96u);
        CHECK(slot3.generation != slot2.generation);
        id<MTLTexture> resized = (__bridge id<MTLTexture>)slot3.mtl_texture;
        CHECK(resized != nil);
        CHECK(resized.width == 160u);
        CHECK(resized.height == 96u);
        CHECK(resized != survived);
        CHECK(hwsi_presenter_notify_slot_ready(presenter, slot3.slot_index, slot3.generation, 3) == HWSI_OK);
    }

    const HwsiResult drained = hwsi_presenter_drain(presenter, 1000000000ull);
    CHECK(drained == HWSI_OK || drained == HWSI_TIMEOUT);
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    hwsi_presenter_destroy(presenter);
}

constexpr uint32_t kRapidFrames = 300;

static HwsiResult NotifyWithDrain(HwsiPresenter *presenter, const HwsiPresenterSlot &slot, uint64_t present_id,
                                  HwsiPresentReceipt *receipts, uint32_t &count) {
    const auto result = hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, present_id);
    if (result != HWSI_TIMEOUT) {
        return result;
    }
    count += hwsi_presenter_take_receipts(presenter, receipts + count, kRapidFrames - count);
    return hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, present_id);
}

static void TestOffscreenRapidSubmissionDrain(id<MTLDevice> device, HwsiPresentMode mode) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg = MakeCfg(device, layer, mode, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.enable_presented_telemetry = false;
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }

    // Initialize every texture once so the burst needs no producer-side GPU waits.
    HwsiPresenterSlot slots[4]{};
    for (auto &slot : slots) {
        CHECK(hwsi_presenter_acquire_slot(presenter, 0, &slot) == HWSI_OK);
        CHECK(ClearTexture(device, (__bridge id<MTLTexture>)slot.mtl_texture, nil, 0, true));
    }
    uint64_t id_value = 0;
    for (const auto &slot : slots) {
        CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, ++id_value) ==
              HWSI_OK);
    }
    HwsiPresentReceipt receipts[kRapidFrames]{};
    uint32_t count = 0;
    while (id_value < kRapidFrames) {
        HwsiPresenterSlot slot{};
        const auto result = hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot);
        CHECK(result == HWSI_OK);
        if (result != HWSI_OK) {
            break;
        }
        CHECK(hwsi_presenter_notify_slot_ready(presenter, slots[0].slot_index, slots[0].generation, 1) !=
              HWSI_OK);
        CHECK(NotifyWithDrain(presenter, slot, ++id_value, receipts, count) == HWSI_OK);
    }
    // An unattached layer may never report scanout. GPU completion must suffice.
    CHECK(hwsi_presenter_drain(presenter, 2000000000ull) == HWSI_OK);
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.frames_submitted == kRapidFrames);
    CHECK(stats.frames_superseded < stats.frames_submitted);
    CHECK(stats.last_presented_time_ns == 0);
    CHECK(stats.displayed_interval_count == 0);
    CHECK(stats.present_gpu_samples == 0);
    CHECK(count > 0);
    count += hwsi_presenter_take_receipts(presenter, receipts + count, kRapidFrames - count);
    CHECK(count >= stats.frames_superseded);
    for (uint32_t i = 0; i < count; ++i) {
        CHECK(receipts[i].presented_time_ns == 0);
        CHECK(receipts[i].present_gpu_ns == 0);
        CHECK(receipts[i].acquire_wait_ns == 0);
    }
    hwsi_presenter_destroy(presenter);
}

static void CheckSupersededReceipt(const HwsiPresentReceipt *receipts, uint32_t count, uint64_t present_id,
                                   uint64_t generation) {
    uint32_t matches = 0;
    for (uint32_t index = 0; index < count; ++index) {
        if (receipts[index].present_id != present_id) {
            continue;
        }
        matches += 1;
        CHECK(receipts[index].generation == generation);
        CHECK(receipts[index].was_superseded);
        CHECK(receipts[index].presented_time_ns == 0u);
    }
    CHECK(matches == 1u);
}

static void SubmitClearedFrame(id<MTLDevice> device, HwsiPresenter *presenter, uint64_t present_id) {
    HwsiPresenterSlot slot{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot) == HWSI_OK);
    CHECK(ClearTexture(device, (__bridge id<MTLTexture>)slot.mtl_texture, nil, 0, true));
    CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, present_id) == HWSI_OK);
}

static void TestRapidResizeWhilePresenting(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    constexpr uint32_t frames = 32;
    constexpr uint64_t base = 1ull << 48;
    for (uint32_t i = 0; i < frames; ++i) {
        @autoreleasepool {
            SubmitClearedFrame(device, presenter, base + 17 * (i + 1));
            const uint32_t width = i % 2 == 0 ? 96 : 128;
            CHECK(hwsi_presenter_resize(presenter, width, 128) == HWSI_OK);
            CHECK(layer.drawableSize.width == width);
        }
    }
    CHECK(hwsi_presenter_drain(presenter, 3000000000ull) == HWSI_OK);
    HwsiPresentReceipt receipts[frames]{};
    const auto count = hwsi_presenter_take_receipts(presenter, receipts, frames);
    CHECK(count == frames);
    CheckTimedReceipts(presenter, receipts, count);
    bool seen[frames]{};
    for (uint32_t i = 0; i < count; ++i) {
        const auto generation = receipts[i].generation;
        CHECK(generation >= 1 && generation <= frames);
        if (generation >= 1 && generation <= frames) {
            CHECK(!seen[generation - 1]);
            seen[generation - 1] = true;
        }
        CHECK(receipts[i].present_id == base + 17 * generation);
    }
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.generation == frames + 1);
    CHECK(stats.frames_submitted == frames);
    CHECK(stats.frames_superseded + stats.frames_presented + stats.frames_dropped == frames);
    hwsi_presenter_destroy(presenter);
}

#if defined(HWSI_METAL_PRESENTER_TESTS)
static void TestFailedCommitReceipt(id<MTLDevice> device) {
    FailingPresenterLayer *layer = [FailingPresenterLayer layer];
    layer.failCommit = YES;
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    constexpr uint64_t present_id = UINT64_MAX - 13;
    SubmitClearedFrame(device, presenter, present_id);
    CHECK(hwsi_presenter_drain(presenter, 2'000'000'000ull) == HWSI_OK);
    HwsiPresentReceipt receipts[2]{};
    CHECK(hwsi_presenter_take_receipts(presenter, receipts, 2) == 1);
    CHECK(receipts[0].present_id == present_id);
    CHECK(receipts[0].generation == 1);
    CHECK(receipts[0].was_dropped && !receipts[0].was_superseded);
    CHECK(receipts[0].presented_time_ns == 0);
    hwsi_presenter_destroy(presenter);
}

static void TestDrawableTimeoutReceipt(id<MTLDevice> device) {
    RendezvousLayer *layer = MakeRendezvousLayer(YES);
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    constexpr uint64_t present_id = 0x100000017ull;
    SubmitClearedFrame(device, presenter, present_id);
    CHECK(WaitForSignal(layer.entered));
    dispatch_semaphore_signal(layer.resumeWorker);
    CHECK(WaitForSignal(layer.leaving));
    // The second acquisition starts only after PumpOnce has handled nil.
    CHECK(WaitForSignal(layer.entered));
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.nil_drawables == 1);
    CHECK(hwsi_presenter_drain(presenter, 0) == HWSI_TIMEOUT);
    HwsiPresentReceipt receipts[2]{};
    CHECK(hwsi_presenter_take_receipts(presenter, receipts, 2) == 0);
    // A timeout alone cannot retire a frame. Resize supersedes the pending ID.
    CHECK(hwsi_presenter_resize(presenter, 96, 96) == HWSI_OK);
    dispatch_semaphore_signal(layer.resumeWorker);
    CHECK(WaitForSignal(layer.leaving));
    CHECK(hwsi_presenter_drain(presenter, 0) == HWSI_OK);
    const auto count = hwsi_presenter_take_receipts(presenter, receipts, 2);
    CHECK(count == 1);
    CheckSupersededReceipt(receipts, count, present_id, 1);
    CHECK(!receipts[0].was_dropped);
    hwsi_presenter_destroy(presenter);
}

static void TestResizeBeforeCommit(id<MTLDevice> device) {
    RendezvousLayer *layer = MakeRendezvousLayer(NO);
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    SubmitClearedFrame(device, presenter, 1);
    const bool encoded = WaitForSignal(layer.entered);
    CHECK(encoded);
    if (encoded) {
        CHECK(hwsi_presenter_resize(presenter, 64, 64) == HWSI_OK);
        CHECK(layer.drawableSize.width == 64);
        CHECK(layer.resizeExcludedCommit);
        CHECK(hwsi_presenter_drain(presenter, 2000000000ull) == HWSI_OK);
        CHECK(layer.pendingBuffer != nil);
        CHECK(layer.pendingBuffer.status == MTLCommandBufferStatusNotEnqueued);
        HwsiPresentReceipt receipts[2]{};
        const auto count = hwsi_presenter_take_receipts(presenter, receipts, 2);
        CHECK(count == 1);
        CheckSupersededReceipt(receipts, count, 1, 1);
        CHECK(receipts[0].present_gpu_ns == 0);
    }
    dispatch_semaphore_signal(layer.resumeWorker);
    hwsi_presenter_destroy(presenter);
    layer.pendingBuffer = nil;
}
#endif

// submit_slot(shared event) -> same-size resize -> notify of the old generation.
// The pre-resize texture must stay alive, the next acquire must not reuse it,
// and the stale present must be a superseded receipt with no display timestamp.
static void TestSharedEventResizeNotify(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg =
        MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    HwsiPresenterStats before{};
    before.struct_size = sizeof(before);
    CHECK(hwsi_presenter_get_stats(presenter, &before) == HWSI_OK);

    HwsiPresenterSlot slot{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot) == HWSI_OK);
    id<MTLTexture> retired = (__bridge id<MTLTexture>)slot.mtl_texture;
    id<MTLSharedEvent> event = [device newSharedEvent];
    CHECK(event != nil);
    CHECK(event.signaledValue == 0u);
    CHECK(hwsi_presenter_submit_slot(presenter, slot.slot_index, slot.generation, (__bridge void *)event, 1,
                                     41) == HWSI_OK);

    CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, 42) ==
          HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_resize(presenter, 128, 128) == HWSI_OK);
    HwsiPresenterStats after{};
    after.struct_size = sizeof(after);
    CHECK(hwsi_presenter_get_stats(presenter, &after) == HWSI_OK);
    CHECK(after.generation != before.generation);
    CHECK(after.generation != slot.generation);
    CHECK(retired != nil);
    CHECK(retired.width == 128u);
    CHECK(retired.height == 128u);

    CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, 41) ==
          HWSI_OUT_OF_DATE);

    HwsiPresenterSlot fresh{};
    const HwsiResult acquired = hwsi_presenter_acquire_slot(presenter, 1000000000ull, &fresh);
    CHECK(acquired == HWSI_OK);
    if (acquired == HWSI_OK) {
        CHECK(fresh.generation == after.generation);
        CHECK(fresh.generation != slot.generation);
        CHECK(fresh.width == 128u);
        CHECK(fresh.height == 128u);
        id<MTLTexture> current = (__bridge id<MTLTexture>)fresh.mtl_texture;
        CHECK(current != nil);
        CHECK(current != retired);
        CHECK(current.width == 128u);
        CHECK(current.height == 128u);
        CHECK(hwsi_presenter_notify_slot_ready(presenter, fresh.slot_index, fresh.generation, 42) == HWSI_OK);
    }

    HwsiPresentReceipt receipts[8];
    std::memset(receipts, 0, sizeof(receipts));
    const uint32_t count = hwsi_presenter_take_receipts(presenter, receipts, 8);
    CheckSupersededReceipt(receipts, count, 41, slot.generation);
    event.signaledValue = 1;

    const HwsiResult drained = hwsi_presenter_drain(presenter, 1000000000ull);
    CHECK(drained == HWSI_OK || drained == HWSI_TIMEOUT);
    hwsi_presenter_destroy(presenter);
}

static void TestShutdownDuringDrawableWait(id<MTLDevice> device, bool force_detach) {
    RendezvousLayer *layer = MakeRendezvousLayer(YES);
    layer.displaySyncEnabled = YES;
    layer.allowsNextDrawableTimeout = NO;
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    SubmitClearedFrame(device, presenter, 1);
    CHECK(WaitForSignal(layer.entered));
    if (!force_detach) {
        // Outlast the ring's 250 ms shutdown budget, within nextDrawable's timeout.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC),
                       dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            dispatch_semaphore_signal(layer.resumeWorker);
        });
    }
    hwsi_presenter_destroy(presenter);
    const bool returned = dispatch_semaphore_wait(layer.leaving, DISPATCH_TIME_NOW) == 0;
    CHECK(returned == !force_detach);
    CHECK(layer.displaySyncEnabled == (force_detach ? NO : YES));
    CHECK(layer.allowsNextDrawableTimeout == (force_detach ? YES : NO));
    if (!returned) {
        dispatch_semaphore_signal(layer.resumeWorker);
        CHECK(WaitForSignal(layer.leaving));
    }
}

static void TestShutdownWithPendingEvent(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    layer.allowsNextDrawableTimeout = NO;
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_MAILBOX_VSYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    HwsiPresenterSlot slot{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 0, &slot) == HWSI_OK);
    id<MTLSharedEvent> event = [device newSharedEvent];
    CHECK(event != nil);
    CHECK(hwsi_presenter_submit_slot(presenter, slot.slot_index, slot.generation, (__bridge void *)event, 1,
                                     0) == HWSI_OK);
    CHECK(hwsi_presenter_drain(presenter, 0) == HWSI_TIMEOUT);
    const auto start = std::chrono::steady_clock::now();
    hwsi_presenter_destroy(presenter);
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
    CHECK(layer.allowsNextDrawableTimeout == NO);
    event.signaledValue = 1;
}

static void TestTextureReclamation(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    auto cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    @autoreleasepool {
        CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    }
    if (!presenter) {
        return;
    }
    HwsiPresenterSlot held{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 0, &held) == HWSI_OK);
    __weak id<MTLTexture> old = (__bridge id<MTLTexture>)held.mtl_texture;
    for (unsigned i = 0; i < 1000; ++i) {
        @autoreleasepool {
            CHECK(hwsi_presenter_resize(presenter, 16, 16) == HWSI_OK);
        }
    }
    @autoreleasepool {
        CHECK(old != nil);
        CHECK(hwsi_presenter_notify_slot_ready(presenter, held.slot_index, held.generation, 0) ==
              HWSI_OUT_OF_DATE);
    }
    CHECK(old == nil);
    hwsi_presenter_destroy(presenter);
}

static void TestDrawableCountAndSyncRestore(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    layer.displaySyncEnabled = YES;
    layer.allowsNextDrawableTimeout = NO;
    HwsiPresenterConfig cfg =
        MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.max_drawable_count = 2;
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    CHECK(layer.displaySyncEnabled == NO);
    CHECK(layer.allowsNextDrawableTimeout == YES);
    CHECK(layer.maximumDrawableCount == 2u);
    CHECK(layer.framebufferOnly == YES);
    hwsi_presenter_destroy(presenter);
    CHECK(layer.displaySyncEnabled == YES);
    CHECK(layer.allowsNextDrawableTimeout == NO);

    layer.displaySyncEnabled = NO;
    cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_MAILBOX_VSYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.max_drawable_count = 3;
    presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    CHECK(layer.displaySyncEnabled == YES);
    CHECK(layer.maximumDrawableCount == 3u);
    hwsi_presenter_destroy(presenter);
    CHECK(layer.displaySyncEnabled == NO);

    layer.displaySyncEnabled = YES;
    cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_MAILBOX_VSYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.max_drawable_count = 0;
    presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    CHECK(layer.displaySyncEnabled == YES);
    CHECK(layer.maximumDrawableCount == 2u);
    hwsi_presenter_destroy(presenter);
    CHECK(layer.displaySyncEnabled == YES);
}

static void TestAllFormats(id<MTLDevice> device) {
    TestFormatCreates(device, HWSI_PIXEL_FORMAT_BGRA8_UNORM, MTLPixelFormatBGRA8Unorm);
    TestFormatCreates(device, HWSI_PIXEL_FORMAT_BGRA8_UNORM_SRGB, MTLPixelFormatBGRA8Unorm_sRGB);
    TestFormatCreates(device, HWSI_PIXEL_FORMAT_RGBA16_FLOAT, MTLPixelFormatRGBA16Float);
    TestFormatCreates(device, HWSI_PIXEL_FORMAT_RGB10A2_UNORM, MTLPixelFormatRGB10A2Unorm);
}

int main() {
    @autoreleasepool {
        TestDefaultConfig();
        TestInvalidArgs();
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            std::fprintf(stderr, "No Metal device; skipping presenter integration checks\n");
            return g_fails == 0 ? 0 : 1;
        }
        TestRejectsSmallRing(device);
        @autoreleasepool {
            TestBudgetedRing(device);
        }
        TestRejectedModes(device);
        TestLayerRollback(device, false);
        TestLayerRollback(device, true);
        TestResizeRollback(device);
        TestShutdownDuringDrawableWait(device, false);
        TestShutdownDuringDrawableWait(device, true);
        TestShutdownWithPendingEvent(device);
        TestTextureReclamation(device);
        TestPresentMode(device, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, NO, 2);
        TestPresentMode(device, HWSI_PRESENT_MODE_MAILBOX_VSYNC, YES, 2);
        TestAllFormats(device);
        TestDrawableCountAndSyncRestore(device);
        TestAcquireNotifyResizeDrain(device);
        TestOffscreenRapidSubmissionDrain(device, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC);
        TestOffscreenRapidSubmissionDrain(device, HWSI_PRESENT_MODE_MAILBOX_VSYNC);
        TestRapidResizeWhilePresenting(device);
#if defined(HWSI_METAL_PRESENTER_TESTS)
        TestFailedCommitReceipt(device);
        TestDrawableTimeoutReceipt(device);
        TestResizeBeforeCommit(device);
#endif
        TestSharedEventResizeNotify(device);
        if (g_fails != 0) {
            std::fprintf(stderr, "%d presenter failure(s)\n", g_fails);
            return 1;
        }
        std::printf("test_metal_presenter_macos ok\n");
        return 0;
    }
}
