// macOS integration tests for the asynchronous latest-completed-frame presenter.
// Builds a real MTLDevice and CAMetalLayer. Safe under MTL_DEBUG_LAYER and
// MTL_SHADER_VALIDATION.

#include "hedgehogwsi/hwsi_presenter.h"

#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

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

static HwsiPresenterConfig MakeCfg(id<MTLDevice> device, CAMetalLayer *layer,
                                  HwsiPresentMode mode, HwsiPixelFormat format) {
    HwsiPresenterConfig cfg{};
    hwsi_presenter_default_config(&cfg);
    cfg.mtl_device = (__bridge void *)device;
    cfg.ca_metal_layer = (__bridge void *)layer;
    cfg.width = 128;
    cfg.height = 128;
    cfg.pixel_format = format;
    cfg.mode = mode;
    cfg.slot_count = 4;
    cfg.max_drawable_count = mode == HWSI_PRESENT_MODE_FIFO_DIRECT ? 2u : 3u;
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
    CHECK(cfg.max_drawable_count == 3u);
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
    HwsiPresenterConfig cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.slot_count = 2;
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(presenter == nullptr);
    hwsi_presenter_destroy(presenter);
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
    CHECK(layer.maximumDrawableCount == 3u);
    if (presenter) {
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

static bool ClearTexture(id<MTLDevice> device, id<MTLTexture> texture, id<MTLSharedEvent> event,
                         uint64_t value, bool wait_done) {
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

static void TestAcquireNotifyResizeDrain(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    if (!presenter) {
        return;
    }
    CHECK(layer.displaySyncEnabled == NO);
    CHECK(layer.maximumDrawableCount == 3u);

    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.struct_size == sizeof(stats));

    HwsiPresenterSlot slot{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot) == HWSI_OK);
    CheckPrivateTexture(slot);

    id<MTLTexture> texture = (__bridge id<MTLTexture>)slot.mtl_texture;
    id<MTLSharedEvent> event = [device newSharedEvent];
    CHECK(event != nil);
    CHECK(ClearTexture(device, texture, event, 1, false));
    CHECK(hwsi_presenter_submit_slot(presenter, slot.slot_index, slot.generation,
                                    (__bridge void *)event, 1, 1) == HWSI_OK);

    HwsiPresenterSlot slot2{};
    CHECK(hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot2) == HWSI_OK);
    id<MTLTexture> texture2 = (__bridge id<MTLTexture>)slot2.mtl_texture;
    CHECK(ClearTexture(device, texture2, nil, 0, true));
    CHECK(hwsi_presenter_notify_slot_ready(presenter, slot2.slot_index, slot2.generation, 2) == HWSI_OK);
    void *raw_before_resize = slot2.mtl_texture;

    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    HwsiPresentReceipt receipts[8];
    std::memset(receipts, 0, sizeof(receipts));
    const uint32_t count = hwsi_presenter_take_receipts(presenter, receipts, 8);
    CHECK(count <= 8u);

    texture2 = nil;
    CHECK(hwsi_presenter_resize(presenter, 160, 96) == HWSI_OK);
    CHECK(static_cast<NSUInteger>(layer.drawableSize.width) == 160u);
    CHECK(static_cast<NSUInteger>(layer.drawableSize.height) == 96u);
    id<MTLTexture> survived = (__bridge id<MTLTexture>)raw_before_resize;
    CHECK(survived != nil);
    CHECK(survived.width == 128u);
    CHECK(survived.height == 128u);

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

static void TestOffscreenRapidSubmissionDrain(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC,
                                      HWSI_PIXEL_FORMAT_BGRA8_UNORM);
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
        CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, ++id_value) == HWSI_OK);
    }
    while (id_value < 64ull) {
        HwsiPresenterSlot slot{};
        const auto result = hwsi_presenter_acquire_slot(presenter, 1000000000ull, &slot);
        CHECK(result == HWSI_OK);
        if (result != HWSI_OK) {
            break;
        }
        CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, ++id_value) == HWSI_OK);
    }
    // An unattached layer may never report scanout. GPU completion must suffice.
    CHECK(hwsi_presenter_drain(presenter, 2000000000ull) == HWSI_OK);
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    CHECK(hwsi_presenter_get_stats(presenter, &stats) == HWSI_OK);
    CHECK(stats.frames_submitted == 64ull);
    CHECK(stats.frames_superseded < stats.frames_submitted);
    hwsi_presenter_destroy(presenter);
}

static void CheckSupersededReceipt(const HwsiPresentReceipt *receipts, uint32_t count,
                                   uint64_t present_id, uint64_t generation) {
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
    CHECK(matches >= 1u);
}

// submit_slot(shared event) -> same-size resize -> notify of the old generation.
// The pre-resize texture must stay alive, the next acquire must not reuse it,
// and the stale present must be a superseded receipt with no display timestamp.
static void TestSharedEventResizeNotify(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    HwsiPresenterConfig cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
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
    CHECK(hwsi_presenter_submit_slot(presenter, slot.slot_index, slot.generation,
                                    (__bridge void *)event, 1, 41) == HWSI_OK);

    CHECK(hwsi_presenter_resize(presenter, 128, 128) == HWSI_OK);
    HwsiPresenterStats after{};
    after.struct_size = sizeof(after);
    CHECK(hwsi_presenter_get_stats(presenter, &after) == HWSI_OK);
    CHECK(after.generation != before.generation);
    CHECK(after.generation != slot.generation);
    CHECK(retired != nil);
    CHECK(retired.width == 128u);
    CHECK(retired.height == 128u);

    CHECK(hwsi_presenter_notify_slot_ready(presenter, slot.slot_index, slot.generation, 41) == HWSI_OUT_OF_DATE);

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

    const HwsiResult drained = hwsi_presenter_drain(presenter, 1000000000ull);
    CHECK(drained == HWSI_OK || drained == HWSI_TIMEOUT);
    hwsi_presenter_destroy(presenter);
}

static void TestDrawableCountAndSyncRestore(id<MTLDevice> device) {
    CAMetalLayer *layer = MakeTestLayer(device);
    layer.displaySyncEnabled = YES;
    HwsiPresenterConfig cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
    cfg.max_drawable_count = 2;
    HwsiPresenter *presenter = nullptr;
    CHECK(hwsi_presenter_create(&cfg, &presenter) == HWSI_OK);
    CHECK(layer.displaySyncEnabled == NO);
    CHECK(layer.maximumDrawableCount == 2u);
    CHECK(layer.framebufferOnly == YES);
    hwsi_presenter_destroy(presenter);
    CHECK(layer.displaySyncEnabled == YES);

    layer.displaySyncEnabled = NO;
    cfg = MakeCfg(device, layer, HWSI_PRESENT_MODE_FIFO_DIRECT, HWSI_PIXEL_FORMAT_BGRA8_UNORM);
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
    CHECK(layer.maximumDrawableCount == 3u);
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
        TestPresentMode(device, HWSI_PRESENT_MODE_FIFO_DIRECT, YES, 2);
        TestPresentMode(device, HWSI_PRESENT_MODE_IMMEDIATE_ASYNC, NO, 3);
        TestPresentMode(device, HWSI_PRESENT_MODE_MAILBOX_VSYNC, YES, 3);
        TestAllFormats(device);
        TestDrawableCountAndSyncRestore(device);
        TestAcquireNotifyResizeDrain(device);
        TestOffscreenRapidSubmissionDrain(device);
        TestSharedEventResizeNotify(device);
        if (g_fails != 0) {
            std::fprintf(stderr, "%d presenter failure(s)\n", g_fails);
            return 1;
        }
        std::printf("test_metal_presenter_macos ok\n");
        return 0;
    }
}
