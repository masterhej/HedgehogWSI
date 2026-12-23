// Native Metal comparison of direct presentation and the asynchronous
// latest-completed-frame presenter. Run each mode with the same workload.
#include "hedgehogwsi/hwsi_pacer.h"
#include "hedgehogwsi/hwsi_presenter.h"

#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

struct Mode {
    const char *name;
    bool async;
    bool vsync;
    bool paced = false;
};

constexpr Mode kModes[] = {
    {"direct-vsync", false, true},
    {"direct-vsync-paced", false, true, true},
    {"direct-immediate", false, false},
    {"async-immediate", true, false},
    {"async-mailbox", true, true},
};

struct Format {
    const char *name;
    HwsiPixelFormat hwsi;
    MTLPixelFormat metal;
};

constexpr Format kFormats[] = {
    {"bgra8", HWSI_PIXEL_FORMAT_BGRA8_UNORM, MTLPixelFormatBGRA8Unorm},
    {"bgra8_srgb", HWSI_PIXEL_FORMAT_BGRA8_UNORM_SRGB, MTLPixelFormatBGRA8Unorm_sRGB},
    {"rgba16f", HWSI_PIXEL_FORMAT_RGBA16_FLOAT, MTLPixelFormatRGBA16Float},
    {"rgb10a2", HWSI_PIXEL_FORMAT_RGB10A2_UNORM, MTLPixelFormatRGB10A2Unorm},
};

struct Options {
    const Mode *mode = &kModes[0];
    const Format *format = &kFormats[0];
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t passes = 1;
    uint32_t slots = 4;
    uint32_t drawables = 2;
    double seconds = 5;
    double warmup = 1;
    const char *json = nullptr;
};

void Usage() {
    std::puts("hedgehogwsi-metal-bench [options]\n"
              "  --mode direct-vsync|direct-vsync-paced|direct-immediate|async-immediate|async-mailbox\n"
              "  --width N --height N (1..16384) --fill-passes N (1..4096)\n"
              "  --seconds S (0 < S <= 3600) --warmup S (0..3600)\n"
              "  --slots N (4..256) --max-drawables 2|3\n"
              "  --pixel-format bgra8|bgra8_srgb|rgba16f|rgb10a2\n"
              "  --json <path>\n"
              "  -h, --help\n"
              "Defaults: direct-vsync, 1280x720 bgra8, 1 pass, 4 slots, 2 drawables, 1s warmup, 5s run.");
}

template <typename T, size_t N>
const T *Lookup(const T (&choices)[N], std::string_view name) {
    for (const auto &choice : choices) {
        if (choice.name == name) {
            return &choice;
        }
    }
    throw std::invalid_argument("Unknown option value " + std::string(name));
}

uint32_t Integer(std::string_view text, uint32_t minimum, uint32_t maximum) {
    uint32_t value = 0;
    const char *end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end || value < minimum || value > maximum) {
        throw std::invalid_argument("Invalid integer " + std::string(text));
    }
    return value;
}

double Seconds(const char *text, bool allow_zero) {
    char *end = nullptr;
    errno = 0;
    const double value = std::strtod(text, &end);
    if (errno || end == text || *end || !std::isfinite(value) || value < 0 || value > 3600 ||
        (!allow_zero && value < 1e-9)) {
        throw std::invalid_argument(std::string("Invalid duration ") + text);
    }
    return value;
}

void SetOption(Options &opt, std::string_view key, const char *value) {
    if (key == "--mode") {
        opt.mode = Lookup(kModes, value);
    } else if (key == "--pixel-format") {
        opt.format = Lookup(kFormats, value);
    } else if (key == "--width") {
        opt.width = Integer(value, 1, 16384);
    } else if (key == "--height") {
        opt.height = Integer(value, 1, 16384);
    } else if (key == "--fill-passes") {
        opt.passes = Integer(value, 1, 4096);
    } else if (key == "--slots") {
        opt.slots = Integer(value, 4, 256);
    } else if (key == "--max-drawables") {
        opt.drawables = Integer(value, 2, 3);
    } else if (key == "--seconds") {
        opt.seconds = Seconds(value, false);
    } else if (key == "--warmup") {
        opt.warmup = Seconds(value, true);
    } else if (key == "--json") {
        opt.json = value;
    } else {
        throw std::invalid_argument("Unknown option " + std::string(key));
    }
}

void Check(HwsiResult result, const char *operation) {
    if (result != HWSI_OK) {
        throw std::runtime_error(std::string(operation) + " failed with " + hwsi_result_string(result));
    }
}

double MediaToSteadyOffsetNs() {
    const uint64_t before = hwsi_now_ns();
    const double media_ns = CACurrentMediaTime() * 1e9;
    return static_cast<double>(before) + (hwsi_now_ns() - before) * 0.5 - media_ns;
}

struct Session {
    Options opt;
    id<MTLDevice> device = nil;
    NSWindow *window = nil;
    CAMetalLayer *layer = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLRenderPipelineState> pipeline = nil;
    id<MTLSharedEvent> event = nil;
    HwsiPresenter *presenter = nullptr;
    HwsiPacer *pacer = nullptr;
    // Only direct drawables need conversion. Async receipts already use
    // hwsi_now_ns()'s steady clock, including across warmup and measurement.
    double media_to_steady_ns = 0;
    NSInteger display_refresh_hz = 0;
    uint64_t next_id = 1;

    explicit Session(Options options) : opt(options) {}
    Session(const Session &) = delete;
    Session &operator=(const Session &) = delete;
    ~Session() {
        hwsi_pacer_destroy(pacer);
        hwsi_presenter_destroy(presenter);
        if (window.isVisible) {
            [window close];
        }
    }
};

void ActivateApp() {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
    if (@available(macOS 14.0, *)) {
        [NSApp activate];
        return;
    }
#endif
#if __MAC_OS_X_VERSION_MIN_REQUIRED < 140000
    [NSApp activateIgnoringOtherApps:YES];
#endif
}

void OpenWindow(Session &s) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    const auto &opt = s.opt;
    NSScreen *screen = [NSScreen mainScreen];
    if (!screen) {
        screen = NSScreen.screens.firstObject;
    }
    if (!screen) {
        throw std::runtime_error("A display is required for the presentation benchmark");
    }
    if (@available(macOS 12.0, *)) {
        s.display_refresh_hz = screen.maximumFramesPerSecond;
    }
    const CGFloat scale = std::max(CGFloat(1), screen.backingScaleFactor);
    const NSRect bounds = NSMakeRect(0, 0, opt.width / scale, opt.height / scale);
    s.window = [[NSWindow alloc] initWithContentRect:bounds
                                          styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                            backing:NSBackingStoreBuffered
                                              defer:NO
                                             screen:screen];
    s.layer = [CAMetalLayer layer];
    if (!s.window.contentView || !s.layer) {
        throw std::runtime_error("Could not create a Cocoa window and Metal layer");
    }
    s.window.releasedWhenClosed = NO;
    s.window.title = [NSString stringWithFormat:@"HedgehogWSI - %s", opt.mode->name];
    s.layer.frame = s.window.contentView.bounds;
    s.layer.opaque = YES;
    s.window.contentView.layer = s.layer;
    s.window.contentView.wantsLayer = YES;
    s.layer.device = s.device;
    s.layer.pixelFormat = opt.format->metal;
    s.layer.framebufferOnly = YES;
    s.layer.presentsWithTransaction = NO;
    s.layer.displaySyncEnabled = opt.mode->vsync ? YES : NO;
    s.layer.allowsNextDrawableTimeout = YES;
    s.layer.maximumDrawableCount = opt.drawables;
    s.layer.contentsScale = scale;
    s.layer.drawableSize = CGSizeMake(opt.width, opt.height);
    [s.window center];
    [s.window makeKeyAndOrderFront:nil];
    ActivateApp();
    [CATransaction flush];
}

constexpr char kShader[] = R"msl(
#include <metal_stdlib>
using namespace metal;

struct VertexOut {
    float4 position [[position]];
    float2 uv;
};

vertex VertexOut bench_vertex(uint vid [[vertex_id]]) {
    float2 uv = float2(float((vid << 1) & 2u), float(vid & 2u));
    return {float4(uv * float2(2, -2) + float2(-1, 1), 0, 1), uv};
}

fragment float4 bench_fragment(VertexOut in [[stage_in]], constant float &phase [[buffer(0)]]) {
    float2 p = in.uv - 0.5;
    float wave = length(p) * 34.0 - phase * 3.0 + sin(p.x * 15.0 + phase);
    return float4(0.5 + 0.45 * cos(wave + float3(0, 2, 4)), 0.75);
}
)msl";

id<MTLRenderPipelineState> BuildPipeline(id<MTLDevice> device, MTLPixelFormat format) {
    NSError *error = nil;
    NSString *source = [NSString stringWithUTF8String:kShader];
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [library newFunctionWithName:@"bench_vertex"];
    desc.fragmentFunction = [library newFunctionWithName:@"bench_fragment"];
    if (!desc.vertexFunction || !desc.fragmentFunction) {
        NSLog(@"Metal shader compilation failed %@", error);
        throw std::runtime_error("Missing Metal shader functions");
    }
    // Blending makes each full-screen draw contribute to the result.
    MTLRenderPipelineColorAttachmentDescriptor *color = desc.colorAttachments[0];
    color.pixelFormat = format;
    color.blendingEnabled = YES;
    color.sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
    color.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    color.sourceAlphaBlendFactor = MTLBlendFactorZero;
    color.destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) {
        NSLog(@"Metal pipeline creation failed %@", error);
        throw std::runtime_error("Cannot create render pipeline");
    }
    return pipeline;
}

void MapWindow(Session &s);

void Initialize(Session &s) {
    s.device = MTLCreateSystemDefaultDevice();
    s.queue = [s.device newCommandQueue];
    if (!s.device || !s.queue) {
        throw std::runtime_error("No Metal device or command queue");
    }
    OpenWindow(s);
    s.pipeline = BuildPipeline(s.device, s.opt.format->metal);
    MapWindow(s);
    if (!s.opt.mode->async) {
        s.media_to_steady_ns = MediaToSteadyOffsetNs();
        if (s.opt.mode->paced) {
            HwsiPacerConfig cfg{};
            hwsi_pacer_default_config(&cfg);
            cfg.mode = HWSI_PACER_MODE_VSYNC_JIT;
            Check(hwsi_pacer_create(&cfg, &s.pacer), "Pacer creation");
        }
        return;
    }
    s.event = [s.device newSharedEvent];
    if (!s.event) {
        throw std::runtime_error("Cannot create Metal shared event");
    }
    HwsiPresenterConfig cfg{};
    hwsi_presenter_default_config(&cfg);
    cfg.mtl_device = (__bridge void *)s.device;
    cfg.ca_metal_layer = (__bridge void *)s.layer;
    cfg.width = s.opt.width;
    cfg.height = s.opt.height;
    cfg.pixel_format = s.opt.format->hwsi;
    cfg.slot_count = s.opt.slots;
    cfg.max_drawable_count = s.opt.drawables;
    cfg.mode = s.opt.mode->vsync ? HWSI_PRESENT_MODE_MAILBOX_VSYNC : HWSI_PRESENT_MODE_IMMEDIATE_ASYNC;
    cfg.enable_presented_telemetry = true;
    Check(hwsi_presenter_create(&cfg, &s.presenter), "Presenter creation");
}

void Encode(const Session &s, id<MTLCommandBuffer> buffer, id<MTLTexture> texture, float time, uint32_t passes) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (!buffer || !texture || !pass) {
        throw std::runtime_error("Missing Metal render resources");
    }
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
    if (!encoder) {
        throw std::runtime_error("Cannot create render encoder");
    }
    [encoder setRenderPipelineState:s.pipeline];
    for (uint32_t i = 0; i < passes; ++i) {
        const float phase = time + i * 0.31f;
        [encoder setFragmentBytes:&phase length:sizeof(phase) atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [encoder endEncoding];
}

constexpr uint64_t kDrainBudgetNs = 5'000'000'000ull;
constexpr uint64_t kPollNs = 1'000'000ull;

struct Frame {
    uint64_t input_ns = 0;
    uint64_t submit_ns = 0;
    double submit_ms = 0;
    double render_ms = 0;
    HwsiPresentReceipt receipt{};
};

// A deque keeps frame addresses stable across appends. Callbacks retain the
// storage even on early exit, write disjoint fields and publish completion
// through the counters. Only the main thread touches the container itself.
struct Samples {
    std::deque<Frame> frames;
    std::atomic<size_t> rendered{0};
    std::atomic<size_t> feedback{0};
    std::atomic<bool> failed{false};
};

struct Phase {
    std::shared_ptr<Samples> samples = std::make_shared<Samples>();
    uint64_t first_id = 0;
    uint64_t start_ns = 0;
    uint64_t previous_submit_ns = 0;
    uint64_t last_pump_ns = 0;
    uint64_t max_gap_ns = 0;
    uint64_t nil_drawables = 0;
    uint64_t jit_sleep_ns = 0;
    uint64_t jit_waits = 0;
    double elapsed = 0;
    HwsiPresenterStats before{};
    HwsiPresenterStats after{};
};

uint64_t PresentedNs(double time, double media_to_steady_ns) {
    if (!std::isfinite(time) || time <= 0) {
        return 0;
    }
    const double ns = time * 1e9 + media_to_steady_ns;
    return ns > 0 && ns < static_cast<double>(UINT64_MAX) ? static_cast<uint64_t>(ns) : 0;
}

void TrackRender(id<MTLCommandBuffer> buffer, std::shared_ptr<Samples> samples, Frame *frame) {
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        if (completed.status != MTLCommandBufferStatusCompleted) {
            samples->failed = true;
        } else {
            const double start = completed.GPUStartTime;
            const double end = completed.GPUEndTime;
            if (start > 0 && end > start && std::isfinite(end)) {
                frame->render_ms = (end - start) * 1000.0;
            }
        }
        ++samples->rendered;
    }];
}

void TrackDirect(id<CAMetalDrawable> drawable, std::shared_ptr<Samples> samples, Frame *frame,
                 double media_to_steady_ns) {
    [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
        const auto timestamp = PresentedNs(presented.presentedTime, media_to_steady_ns);
        frame->receipt.presented_time_ns = timestamp;
        frame->receipt.was_dropped = timestamp == 0;
        ++samples->feedback;
    }];
}

HwsiPresenterStats Stats(HwsiPresenter *presenter) {
    HwsiPresenterStats stats{};
    stats.struct_size = sizeof(stats);
    if (presenter) {
        Check(hwsi_presenter_get_stats(presenter, &stats), "Presenter stats");
    }
    return stats;
}

void Collect(HwsiPresenter *presenter, Phase &phase) {
    if (!presenter) {
        return;
    }
    HwsiPresentReceipt receipts[64];
    auto &samples = *phase.samples;
    while (const uint32_t count = hwsi_presenter_take_receipts(presenter, receipts, 64)) {
        for (uint32_t i = 0; i < count; ++i) {
            const auto index = receipts[i].present_id - phase.first_id;
            if (index >= samples.frames.size() || samples.frames[index].receipt.present_id) {
                throw std::runtime_error("Unexpected or duplicate presentation receipt");
            }
            samples.frames[index].receipt = receipts[i];
        }
        samples.feedback += count;
    }
}

uint64_t PumpEvents(const Session &s, uint64_t deadline = 0) {
    while (NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                              untilDate:[NSDate distantPast]
                                                 inMode:NSDefaultRunLoopMode
                                                dequeue:YES]) {
        if (event.type == NSEventTypeKeyDown && event.keyCode == 53) {
            throw std::runtime_error("Benchmark cancelled");
        }
        [NSApp sendEvent:event];
        if (deadline && hwsi_now_ns() >= deadline) {
            break;
        }
    }
    const uint64_t input_ns = hwsi_now_ns();
    [NSApp updateWindows];
    if (!s.window.isVisible) {
        throw std::runtime_error("Benchmark window closed");
    }
    return input_ns;
}

void PresentMappingFrame(const Session &s, id<CAMetalDrawable> drawable,
                         std::shared_ptr<std::atomic<bool>> displayed, std::shared_ptr<std::atomic<bool>> retry) {
    id<MTLCommandBuffer> buffer = [s.queue commandBuffer];
    Encode(s, buffer, drawable.texture, 0, 1);
    // An expired attempt can still confirm display, but its failure must
    // never force a retry of a newer frame.
    [drawable addPresentedHandler:^(id<MTLDrawable> presented) {
        const double time = presented.presentedTime;
        if (std::isfinite(time) && time > 0.0) {
            displayed->store(true);
        } else {
            retry->store(true);
        }
    }];
    [buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        if (completed.status != MTLCommandBufferStatusCompleted) {
            retry->store(true);
        }
    }];
    [buffer presentDrawable:drawable];
    [buffer commit];
    [CATransaction flush];
}

void MapWindow(Session &s) {
    const auto displayed = std::make_shared<std::atomic<bool>>(false);
    constexpr uint64_t slice_ns = 8'000'000ull;
    constexpr uint64_t retry_ns = 150'000'000ull;
    const uint64_t deadline = hwsi_now_ns() + 1'000'000'000ull;
    @try {
        s.layer.displaySyncEnabled = YES;
        [CATransaction flush];
        while (!displayed->load() && hwsi_now_ns() < deadline) {
            const auto retry = std::make_shared<std::atomic<bool>>(false);
            @autoreleasepool {
                PumpEvents(s, std::min(deadline, hwsi_now_ns() + slice_ns));
                if (displayed->load() || hwsi_now_ns() >= deadline) {
                    break;
                }
                // Keep acquisition on the main thread so layer restoration cannot
                // race nextDrawable. Its own timeout may outlast the deadline.
                id<CAMetalDrawable> drawable = [s.layer nextDrawable];
                if (!drawable || displayed->load() || hwsi_now_ns() >= deadline) {
                    break;
                }
                PresentMappingFrame(s, drawable, displayed, retry);
            }
            // Release the drawable before waiting, even if feedback never arrives.
            const uint64_t retry_at = std::min(deadline, hwsi_now_ns() + retry_ns);
            do {
                @autoreleasepool {
                    const uint64_t wake = std::min(retry_at, hwsi_now_ns() + slice_ns);
                    PumpEvents(s, wake);
                    hwsi_sleep_until_ns(wake);
                }
            } while (!displayed->load() && !retry->load() && hwsi_now_ns() < retry_at);
        }
    } @finally {
        s.layer.displaySyncEnabled = s.opt.mode->vsync ? YES : NO;
        [CATransaction flush];
    }
    if (!displayed->load()) {
        std::fprintf(stderr, "No display feedback during window mapping (locked or headless), continuing.\n");
    }
}

uint64_t Pump(const Session &s, Phase &phase) {
    const uint64_t now = hwsi_now_ns();
    phase.max_gap_ns = std::max(phase.max_gap_ns, now - phase.last_pump_ns);
    phase.last_pump_ns = now;
    const uint64_t input_ns = PumpEvents(s);
    if (phase.samples->failed) {
        throw std::runtime_error("Render command buffer failed");
    }
    Collect(s.presenter, phase);
    return input_ns;
}

void SubmitAsync(const Session &s, Phase &phase, const HwsiPresenterSlot &slot, Frame &frame) {
    const uint64_t deadline = hwsi_now_ns() + kDrainBudgetNs;
    for (;;) {
        frame.submit_ns = hwsi_now_ns();
        const auto result = hwsi_presenter_submit_slot(s.presenter, slot.slot_index, slot.generation,
                                                       (__bridge void *)s.event, s.next_id, s.next_id);
        if (result != HWSI_TIMEOUT) {
            Check(result, "Slot submission");
            return;
        }
        // Keep the same acquisition and signal value while freeing receipt capacity.
        @autoreleasepool {
            Pump(s, phase);
        }
        if (hwsi_now_ns() >= deadline) {
            throw std::runtime_error("Timed out waiting for receipt capacity");
        }
        hwsi_sleep_until_ns(hwsi_now_ns() + kPollNs);
    }
}

struct Target {
    HwsiPresenterSlot slot{};
    id<CAMetalDrawable> drawable = nil;
    id<MTLTexture> texture = nil;
    uint64_t wait_ns = 0;
};

bool Acquire(const Session &s, Phase &phase, Target &target) {
    if (s.presenter) {
        const auto result = hwsi_presenter_acquire_slot(s.presenter, kPollNs, &target.slot);
        if (result == HWSI_TIMEOUT) {
            return false;
        }
        Check(result, "Slot acquisition");
        target.texture = (__bridge id<MTLTexture>)target.slot.mtl_texture;
    } else {
        const uint64_t start = hwsi_now_ns();
        target.drawable = [s.layer nextDrawable];
        target.wait_ns = hwsi_now_ns() - start;
        if (!target.drawable) {
            ++phase.nil_drawables;
            hwsi_sleep_until_ns(hwsi_now_ns() + kPollNs);
            return false;
        }
        target.texture = target.drawable.texture;
    }
    return true;
}

void ObserveSubmission(const Session &s, uint64_t acquire_ns, uint64_t submit_ns) {
    HwsiFrameFeedback feedback{};
    feedback.struct_size = sizeof(feedback);
    feedback.frame_id = s.next_id;
    feedback.acquire_wait_ns = acquire_ns;
    feedback.submit_block_ns = submit_ns;
    feedback.is_fifo = true;
    Check(hwsi_pacer_observe_frame(s.pacer, &feedback), "Pacer feedback");
}

void Draw(Session &s, Phase &phase, uint64_t input_ns) {
    Target target;
    if (!Acquire(s, phase, target)) {
        return;
    }
    id<MTLCommandBuffer> buffer = [s.queue commandBuffer];
    const float time = static_cast<float>((input_ns - phase.start_ns) * 1e-9);
    Encode(s, buffer, target.texture, time, s.opt.passes);
    auto &frame = phase.samples->frames.emplace_back();
    frame.input_ns = input_ns;
    TrackRender(buffer, phase.samples, &frame);
    if (s.presenter) {
        [buffer encodeSignalEvent:s.event value:s.next_id];
        SubmitAsync(s, phase, target.slot, frame);
    } else {
        frame.receipt.acquire_wait_ns = target.wait_ns;
        TrackDirect(target.drawable, phase.samples, &frame, s.media_to_steady_ns);
        [buffer presentDrawable:target.drawable];
        frame.submit_ns = hwsi_now_ns();
    }
    [buffer commit];
    const uint64_t now = hwsi_now_ns();
    if (s.pacer) {
        ObserveSubmission(s, target.wait_ns, now - frame.submit_ns);
    }
    ++s.next_id;
    frame.submit_ms = (now - phase.previous_submit_ns) * 1e-6;
    phase.previous_submit_ns = now;
}

bool Settled(const Session &s, const Samples &samples) {
    const size_t count = samples.frames.size();
    if (samples.rendered != count || samples.feedback != count) {
        return false;
    }
    if (s.presenter) {
        const auto result = hwsi_presenter_drain(s.presenter, 0);
        if (result == HWSI_TIMEOUT) {
            return false;
        }
        Check(result, "Presenter drain");
    }
    return true;
}

void Drain(const Session &s, Phase &phase) {
    const uint64_t deadline = hwsi_now_ns() + kDrainBudgetNs;
    while (!Settled(s, *phase.samples)) {
        @autoreleasepool {
            Pump(s, phase);
            if (hwsi_now_ns() >= deadline) {
                throw std::runtime_error("Timed out waiting for GPU completion and display feedback");
            }
            hwsi_sleep_until_ns(hwsi_now_ns() + kPollNs);
        }
    }
    if (phase.samples->failed) {
        throw std::runtime_error("Render command buffer failed");
    }
}

Phase RunPhase(Session &s, double seconds) {
    Phase phase;
    phase.first_id = s.next_id;
    phase.before = Stats(s.presenter);
    phase.start_ns = hwsi_now_ns();
    phase.previous_submit_ns = phase.start_ns;
    phase.last_pump_ns = phase.start_ns;
    const uint64_t deadline = phase.start_ns + static_cast<uint64_t>(seconds * 1e9);
    do {
        @autoreleasepool {
            if (s.pacer) {
                uint64_t slept_ns = 0;
                Check(hwsi_pacer_wait_before_input(s.pacer, &slept_ns), "Pre-input wait");
                phase.jit_sleep_ns += slept_ns;
                ++phase.jit_waits;
            }
            const uint64_t input_ns = Pump(s, phase);
            Draw(s, phase, input_ns);
        }
    } while (hwsi_now_ns() < deadline);
    const uint64_t stop = hwsi_now_ns();
    phase.elapsed = (stop - phase.start_ns) * 1e-9;
    const auto gap = std::max(phase.max_gap_ns, stop - phase.last_pump_ns);
    Drain(s, phase);
    phase.max_gap_ns = gap;
    phase.after = Stats(s.presenter);
    phase.nil_drawables += phase.after.nil_drawables - phase.before.nil_drawables;
    return phase;
}

struct Distribution {
    std::vector<double> ms;

    void Sort() { std::sort(ms.begin(), ms.end()); }

    double Mean() const {
        return ms.empty() ? 0 : std::accumulate(ms.begin(), ms.end(), 0.0) / ms.size();
    }

    double Percentile(double fraction) const {
        if (ms.empty()) {
            return 0;
        }
        const size_t index = static_cast<size_t>(fraction * (ms.size() - 1) + 0.5);
        return ms[index];
    }

    double LowOneFps() const {
        if (ms.empty()) {
            return 0;
        }
        const size_t tail = (ms.size() + 99) / 100;
        const double sum = std::accumulate(ms.end() - tail, ms.end(), 0.0);
        return sum > 0 ? 1000.0 * tail / sum : 0;
    }
};

struct Summary {
    Distribution submit;
    Distribution intervals;
    Distribution input_to_display;
    Distribution submit_to_display;
    Distribution render;
    Distribution copy;
    Distribution wait;
    std::vector<uint64_t> displayed;
    size_t dropped = 0;
    size_t superseded = 0;

    void Add(const Frame &frame) {
        submit.ms.push_back(frame.submit_ms);
        if (frame.render_ms > 0) {
            render.ms.push_back(frame.render_ms);
        }
        const auto &receipt = frame.receipt;
        if (receipt.present_gpu_ns) {
            copy.ms.push_back(receipt.present_gpu_ns * 1e-6);
        }
        if (receipt.was_superseded) {
            ++superseded;
            return;
        }
        wait.ms.push_back(receipt.acquire_wait_ns * 1e-6);
        if (receipt.was_dropped || !receipt.presented_time_ns) {
            ++dropped;
            return;
        }
        displayed.push_back(receipt.presented_time_ns);
        if (frame.input_ns && receipt.presented_time_ns >= frame.input_ns) {
            input_to_display.ms.push_back((receipt.presented_time_ns - frame.input_ns) * 1e-6);
        }
        if (frame.submit_ns && receipt.presented_time_ns >= frame.submit_ns) {
            submit_to_display.ms.push_back((receipt.presented_time_ns - frame.submit_ns) * 1e-6);
        }
    }

    explicit Summary(const Samples &samples) {
        for (const auto &frame : samples.frames) {
            Add(frame);
        }
        // Display order can differ from submission and callback order.
        std::sort(displayed.begin(), displayed.end());
        for (size_t i = 1; i < displayed.size(); ++i) {
            if (displayed[i] > displayed[i - 1]) {
                intervals.ms.push_back((displayed[i] - displayed[i - 1]) * 1e-6);
            }
        }
        submit.Sort();
        intervals.Sort();
        input_to_display.Sort();
        submit_to_display.Sort();
        render.Sort();
        copy.Sort();
    }
};

NSDictionary *Report(const Session &s, const Phase &phase) {
    const Summary data(*phase.samples);
    const auto &opt = s.opt;
    const double mean_interval = data.intervals.Mean();
    const uint64_t bytes = phase.after.ring_vram_bytes;
    const auto gpu_samples = phase.after.present_gpu_samples - phase.before.present_gpu_samples;
    if (gpu_samples != data.copy.ms.size()) {
        throw std::runtime_error("Copy timing samples disagree with drained receipts");
    }
    const double copy_ms = (phase.after.total_present_gpu_ns - phase.before.total_present_gpu_ns) * 1e-6;
    const size_t copies = s.presenter ? data.submit.ms.size() - data.superseded : 0;
    NSString *device = s.device.name;
    return @{
        @"mode": [NSString stringWithUTF8String:opt.mode->name],
        @"device_name": device ? device : @"Unknown",
        @"pixel_format": [NSString stringWithUTF8String:opt.format->name],
        @"width": @(opt.width),
        @"height": @(opt.height),
        @"fill_passes": @(opt.passes),
        @"slots": @(opt.slots),
        @"max_drawables": @(opt.drawables),
        @"display_refresh_hz": @(s.display_refresh_hz),
        @"seconds": @(phase.elapsed),
        @"warmup": @(opt.warmup),
        @"submitted_frames": @(data.submit.ms.size()),
        @"submit_fps": @(data.submit.ms.size() / phase.elapsed),
        @"submit_low1_fps": @(data.submit.LowOneFps()),
        @"submit_p50_ms": @(data.submit.Percentile(0.50)),
        @"submit_p95_ms": @(data.submit.Percentile(0.95)),
        @"submit_p99_ms": @(data.submit.Percentile(0.99)),
        @"submit_max_ms": @(data.submit.Percentile(1)),
        @"displayed_frames": @(data.displayed.size()),
        @"displayed_fps": @(mean_interval > 0 ? 1000.0 / mean_interval : 0),
        @"displayed_interval_mean_ms": @(mean_interval),
        @"displayed_interval_p50_ms": @(data.intervals.Percentile(0.50)),
        @"displayed_interval_p95_ms": @(data.intervals.Percentile(0.95)),
        @"displayed_interval_p99_ms": @(data.intervals.Percentile(0.99)),
        @"displayed_interval_max_ms": @(data.intervals.Percentile(1)),
        @"input_to_display_mean_ms": @(data.input_to_display.Mean()),
        @"input_to_display_p50_ms": @(data.input_to_display.Percentile(0.50)),
        @"input_to_display_p95_ms": @(data.input_to_display.Percentile(0.95)),
        @"input_to_display_p99_ms": @(data.input_to_display.Percentile(0.99)),
        @"submit_to_display_mean_ms": @(data.submit_to_display.Mean()),
        @"submit_to_display_p50_ms": @(data.submit_to_display.Percentile(0.50)),
        @"submit_to_display_p95_ms": @(data.submit_to_display.Percentile(0.95)),
        @"submit_to_display_p99_ms": @(data.submit_to_display.Percentile(0.99)),
        @"jit_sleep_mean_ms": @(phase.jit_waits ? phase.jit_sleep_ns * 1e-6 / phase.jit_waits : 0),
        @"dropped_frames": @(data.dropped),
        @"superseded_frames": @(data.superseded),
        @"nil_drawables": @(phase.nil_drawables),
        @"render_gpu_mean_ms": @(data.render.Mean()),
        @"render_gpu_p95_ms": @(data.render.Percentile(0.95)),
        @"copy_passes": @(copies),
        @"copy_gpu_samples": @(gpu_samples),
        @"copy_gpu_mean_ms": @(gpu_samples ? copy_ms / gpu_samples : 0),
        @"copy_gpu_p95_ms": @(data.copy.Percentile(0.95)),
        @"copy_gpu_p99_ms": @(data.copy.Percentile(0.99)),
        @"copy_gpu_total_ms": @(copy_ms),
        @"copy_gpu_duty_pct": @(copy_ms / (phase.elapsed * 10.0)),
        @"ring_vram_bytes": @(bytes),
        @"ring_vram_mb": @(bytes / (1024.0 * 1024.0)),
        @"next_drawable_wait_mean_ms": @(data.wait.Mean()),
        @"event_pump_max_gap_ms": @(phase.max_gap_ns * 1e-6)
    };
}

void WriteReport(NSDictionary *report, const char *path) {
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:report
                                                   options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys
                                                     error:&error];
    if (!data) {
        NSLog(@"JSON serialization failed %@", error);
        throw std::runtime_error("Cannot serialize benchmark results");
    }
    std::fwrite(data.bytes, 1, data.length, stdout);
    std::putchar('\n');
    if (path) {
        NSString *file = [NSString stringWithUTF8String:path];
        NSString *parent = file.stringByDeletingLastPathComponent;
        if (parent.length && ![[NSFileManager defaultManager] createDirectoryAtPath:parent
                                                        withIntermediateDirectories:YES
                                                                         attributes:nil
                                                                              error:&error]) {
            NSLog(@"Could not create JSON output directory %@ (%@)", parent, error);
            throw std::runtime_error("Cannot create JSON output directory");
        }
        if (!file || ![data writeToFile:file options:NSDataWritingAtomic error:&error]) {
            NSLog(@"Could not write benchmark results %@", error);
            throw std::runtime_error("Invalid JSON output path or write failure");
        }
    }
}

int Run(int argc, char **argv) {
    Options opt;
    for (int i = 1; i < argc; i += 2) {
        const std::string_view key(argv[i]);
        if (key == "--help" || key == "-h") {
            Usage();
            return 0;
        }
        const std::string_view value = i + 1 < argc ? argv[i + 1] : "";
        if (value.empty() || value.starts_with("--") || value == "-h") {
            throw std::invalid_argument("Missing value for " + std::string(key));
        }
        SetOption(opt, key, value.data());
    }
    Session session(opt);
    Initialize(session);
    if (opt.warmup > 0) {
        RunPhase(session, opt.warmup);
    }
    const Phase measured = RunPhase(session, opt.seconds);
    WriteReport(Report(session, measured), opt.json);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        @try {
            try {
                return Run(argc, argv);
            } catch (const std::exception &error) {
                std::fprintf(stderr, "hedgehogwsi-metal-bench: %s\n", error.what());
            }
        } @catch (NSException *exception) {
            NSLog(@"Metal benchmark exception %@", exception);
        }
    }
    return 1;
}
