// Capture-scoped macOS input and focus-scoped latency QoS.
// Objective-C++ ARC. Zero game-engine dependencies and no SDL.
// Mouse coalescing is disabled only while captured and restored on
// uncapture, focus loss (set_capture false), and destroy.
// Relative motion uses CGEvent integer deltas. There is no CGEventTap.
// GCMouse is opt-in on a USER_INTERACTIVE queue.

#include "hedgehogwsi/hwsi_input.h"

#import <AppKit/AppKit.h>
#import <GameController/GameController.h>
#import <QuartzCore/QuartzCore.h>
#include <pthread/qos.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

constexpr uint64_t kScrollDuplicateWindowNs = 1000000ull;

struct GcBinding {
    GCMouse *mouse = nil;
    dispatch_queue_t previous_queue = nullptr;
};

struct HwsiInput {
    HwsiMouseMode active = HWSI_MOUSE_MODE_CGEVENT;
    bool disable_coalescing = true;
    bool has_last_scroll = false;
    float last_sx = 0.f;
    float last_sy = 0.f;
    uint64_t last_scroll_ns = 0;
    // 0 while uncaptured. Otherwise the generation published at capture start.
    std::atomic<uint64_t> active_capture_gen{0};
    // Monotonic. Never reused, and never written back to 0 on uncapture.
    std::atomic<uint64_t> next_capture_gen{1};
    std::mutex mu;
    double acc_x = 0;
    double acc_y = 0;
    double acc_sx = 0;
    double acc_sy = 0;
    std::unordered_map<const GcBinding *, uint32_t> held_buttons;
    uint32_t buttons = 0;
    uint32_t changes = 0;
    uint64_t last_event_ns = 0;
};

struct HwsiActivityToken {
    id<NSObject> activity;
};

namespace {

// Keep exception specifications compatible with the public C declarations.
// All potentially throwing entry points and dispatch blocks use this boundary.
template <typename Fn>
static HwsiResult InputBoundary(const Fn &fn) noexcept {
    try {
        @try {
            return fn();
        } @catch (id exception) {
            (void)exception;
            return HWSI_ERROR_INVALID_STATE;
        }
    } catch (const std::bad_alloc &) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return HWSI_ERROR_INVALID_STATE;
    }
}

static uint64_t SteadyNowNs() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

static double ClampMediaDelta(double delta_seconds) {
    if (delta_seconds > 5.0) {
        return 5.0;
    }
    if (delta_seconds < -5.0) {
        return -5.0;
    }
    return delta_seconds;
}

static uint64_t SteadyNsFromMediaTime(double media_seconds) {
    const double delta = ClampMediaDelta(media_seconds - CACurrentMediaTime());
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

static uint64_t EventTimeNs(NSTimeInterval timestamp) {
    if (!std::isfinite(timestamp) || timestamp <= 0.0) {
        return SteadyNowNs();
    }
    return SteadyNsFromMediaTime(timestamp);
}

static HwsiMouseMode ResolveMode(HwsiMouseMode mode) {
    if (mode == HWSI_MOUSE_MODE_AUTO) {
        return HWSI_MOUSE_MODE_CGEVENT;
    }
    return mode;
}

static void UpdateCoalescing(bool capture) {
    static std::mutex mutex;
    static std::size_t clients = 0;
    static BOOL saved = YES;
    std::lock_guard<std::mutex> lock(mutex);
    if (capture) {
        if (clients == 0) {
            saved = [NSEvent isMouseCoalescingEnabled];
            [NSEvent setMouseCoalescingEnabled:NO];
        }
        ++clients;
    } else if (clients && --clients == 0) {
        [NSEvent setMouseCoalescingEnabled:saved];
    }
}

static void ClearMotionLocked(HwsiInput *input) {
    input->acc_x = 0;
    input->acc_y = 0;
    input->acc_sx = 0;
    input->acc_sy = 0;
    input->held_buttons.clear();
    input->buttons = 0;
    input->changes = 0;
    input->has_last_scroll = false;
    input->last_sx = 0.f;
    input->last_sy = 0.f;
    input->last_scroll_ns = 0;
    input->last_event_ns = 0;
}

static uint64_t NextCaptureGeneration(HwsiInput *input) {
    uint64_t generation = input->next_capture_gen.fetch_add(1, std::memory_order_relaxed);
    if (generation == 0) {
        generation = input->next_capture_gen.fetch_add(1, std::memory_order_relaxed);
    }
    return generation;
}

static HwsiResult SetCapture(HwsiInput *input, bool capture) {
    std::lock_guard<std::mutex> lock(input->mu);
    if ((input->active_capture_gen.load(std::memory_order_relaxed) != 0) == capture) {
        return HWSI_OK;
    }
    if (capture && input->disable_coalescing) {
        UpdateCoalescing(true);
    }
    ClearMotionLocked(input);
    input->active_capture_gen.store(capture ? NextCaptureGeneration(input) : 0, std::memory_order_release);
    if (!capture && input->disable_coalescing) {
        UpdateCoalescing(false);
    }
    return HWSI_OK;
}

static bool GenerationActive(const HwsiInput *input, uint64_t generation) {
    if (generation == 0) {
        return false;
    }
    return input->active_capture_gen.load(std::memory_order_relaxed) == generation;
}

static void NoteMove(HwsiInput *input, float dx, float dy, uint64_t generation) {
    if ((dx == 0.f && dy == 0.f) || generation == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(input->mu);
    if (!GenerationActive(input, generation)) {
        return;
    }
    input->acc_x += static_cast<double>(dx);
    input->acc_y += static_cast<double>(dy);
    input->last_event_ns = SteadyNowNs();
}

static bool IsDuplicateScroll(const HwsiInput *input, float x, float y, uint64_t now) {
    if (!input->has_last_scroll) {
        return false;
    }
    if (input->last_sx != x || input->last_sy != y) {
        return false;
    }
    return now - input->last_scroll_ns < kScrollDuplicateWindowNs;
}

static void RememberScroll(HwsiInput *input, float x, float y, uint64_t now) {
    input->has_last_scroll = true;
    input->last_sx = x;
    input->last_sy = y;
    input->last_scroll_ns = now;
}

// Accumulate every accepted notch. Ignore (0,0) resets and immediate
// redelivery of the same sample (SDL #15286) so rapid real notches still sum.
// Capture is checked before RememberScroll so an uncaptured repeat cannot
// suppress the next real notch after capture resumes.
static void NoteScroll(HwsiInput *input, float x, float y, uint64_t generation) {
    if ((x == 0.f && y == 0.f) || generation == 0) {
        return;
    }
    const uint64_t now = SteadyNowNs();
    std::lock_guard<std::mutex> lock(input->mu);
    if (!GenerationActive(input, generation)) {
        return;
    }
    if (IsDuplicateScroll(input, x, y, now)) {
        return;
    }
    RememberScroll(input, x, y, now);
    input->acc_sx += static_cast<double>(x);
    input->acc_sy += static_cast<double>(y);
    input->last_event_ns = now;
}

// Disconnecting a mouse releases only the buttons held by that mouse.
static void UpdateButtonsLocked(HwsiInput *input) {
    uint32_t next = 0;
    for (const auto &held : input->held_buttons) {
        next |= held.second;
    }
    if (next == input->buttons) {
        return;
    }
    input->changes |= input->buttons ^ next;
    input->buttons = next;
    input->last_event_ns = SteadyNowNs();
}

static void NoteButton(HwsiInput *input, const GcBinding *source, uint32_t bit, bool pressed,
                       uint64_t generation) {
    std::lock_guard<std::mutex> lock(input->mu);
    if (!GenerationActive(input, generation)) {
        return;
    }
    auto &held = input->held_buttons[source];
    held = pressed ? (held | bit) : (held & ~bit);
    UpdateButtonsLocked(input);
}

// The serial handler queue owns the registry and the observer tokens. A
// synchronous removal drains earlier callbacks before an input is deleted.
// Blocks retain no input pointers and an old observer cannot affect a new run.
struct GcDispatcher {
    dispatch_queue_t queue = nullptr;
    std::vector<HwsiInput *> clients;
    std::vector<std::shared_ptr<GcBinding>> bound;
    id connect = nil;
    id disconnect = nil;
    uint64_t epoch = 0;

    GcDispatcher() {
        auto attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        queue = dispatch_queue_create("com.hedgehogwsi.input.gcmouse", attr);
        if (queue) {
            dispatch_queue_set_specific(queue, this, this, nullptr);
        }
    }
};

template <typename Fn>
static HwsiResult OnGcQueue(GcDispatcher *dispatcher, const Fn &fn) noexcept {
    if (dispatch_get_specific(dispatcher) == dispatcher) {
        return InputBoundary(fn);
    }
    __block HwsiResult result = HWSI_ERROR_INVALID_STATE;
    dispatch_sync(dispatcher->queue, ^{
        result = InputBoundary(fn);
    });
    return result;
}

template <typename Fn>
static void Deliver(GcDispatcher *dispatcher, const std::weak_ptr<GcBinding> &binding, const Fn &fn) noexcept {
    OnGcQueue(dispatcher, [&] {
        const auto source = binding.lock();
        if (!source) {
            return HWSI_OK;
        }
        for (auto *input : dispatcher->clients) {
            const auto generation = input->active_capture_gen.load(std::memory_order_acquire);
            if (generation) {
                fn(input, generation, source.get());
            }
        }
        return HWSI_OK;
    });
}

static void BindOneButton(GcDispatcher *dispatcher, std::weak_ptr<GcBinding> binding,
                          GCControllerButtonInput *button, uint32_t bit) {
    button.pressedChangedHandler = ^(GCControllerButtonInput *, float, BOOL pressed) {
        Deliver(dispatcher, binding, [&](HwsiInput *input, uint64_t generation, const GcBinding *source) {
            NoteButton(input, source, bit, static_cast<bool>(pressed), generation);
        });
    };
}

static auto FindBinding(GcDispatcher *dispatcher, GCMouse *mouse) {
    auto &bound = dispatcher->bound;
    return std::find_if(bound.begin(), bound.end(), [mouse](const auto &entry) {
        return entry->mouse == mouse;
    });
}

static void BindMouse(GcDispatcher *dispatcher, GCMouse *mouse) {
    GCMouseInput *source = mouse.mouseInput;
    if (!source || FindBinding(dispatcher, mouse) != dispatcher->bound.end()) {
        return;
    }
    auto entry = std::make_shared<GcBinding>();
    entry->mouse = mouse;
    entry->previous_queue = mouse.handlerQueue;
    dispatcher->bound.push_back(entry);
    const std::weak_ptr<GcBinding> binding = entry;
    mouse.handlerQueue = dispatcher->queue;
    source.mouseMovedHandler = ^(GCMouseInput *, float dx, float dy) {
        Deliver(dispatcher, binding, [&](HwsiInput *input, uint64_t generation, const GcBinding *) {
            NoteMove(input, dx, dy, generation);
        });
    };
    source.scroll.valueChangedHandler = ^(GCControllerDirectionPad *, float x, float y) {
        Deliver(dispatcher, binding, [&](HwsiInput *input, uint64_t generation, const GcBinding *) {
            NoteScroll(input, x, y, generation);
        });
    };
    BindOneButton(dispatcher, binding, source.leftButton, 1u);
    BindOneButton(dispatcher, binding, source.rightButton, 2u);
    BindOneButton(dispatcher, binding, source.middleButton, 4u);
}

static void UnbindMouse(GcDispatcher *dispatcher, GCMouse *mouse) {
    auto it = FindBinding(dispatcher, mouse);
    if (it == dispatcher->bound.end()) {
        return;
    }
    for (auto *input : dispatcher->clients) {
        std::lock_guard<std::mutex> lock(input->mu);
        if (input->held_buttons.erase(it->get())) {
            UpdateButtonsLocked(input);
        }
    }
    dispatch_queue_t previous = (*it)->previous_queue;
    dispatcher->bound.erase(it);
    GCMouseInput *source = mouse.mouseInput;
    source.mouseMovedHandler = nil;
    source.scroll.valueChangedHandler = nil;
    source.leftButton.pressedChangedHandler = nil;
    source.rightButton.pressedChangedHandler = nil;
    source.middleButton.pressedChangedHandler = nil;
    mouse.handlerQueue = previous ? previous : dispatch_get_main_queue();
}

static void MouseConnection(GcDispatcher *dispatcher, uint64_t epoch, GCMouse *mouse, bool connected) {
    if (!mouse) {
        return;
    }
    dispatch_async(dispatcher->queue, ^{
        InputBoundary([&] {
            if (epoch != dispatcher->epoch) {
                return HWSI_OK;
            }
            if (connected) {
                BindMouse(dispatcher, mouse);
            } else {
                UnbindMouse(dispatcher, mouse);
            }
            return HWSI_OK;
        });
    });
}

static void StopDispatcher(GcDispatcher *dispatcher) {
    ++dispatcher->epoch;
    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    if (dispatcher->connect) {
        [center removeObserver:dispatcher->connect];
        dispatcher->connect = nil;
    }
    if (dispatcher->disconnect) {
        [center removeObserver:dispatcher->disconnect];
        dispatcher->disconnect = nil;
    }
    while (!dispatcher->bound.empty()) {
        GCMouse *mouse = dispatcher->bound.back()->mouse;
        UnbindMouse(dispatcher, mouse);
    }
}

static HwsiResult StartDispatcher(GcDispatcher *dispatcher) {
    const auto epoch = ++dispatcher->epoch;
    NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
    dispatcher->connect = [center addObserverForName:GCMouseDidConnectNotification
                                             object:nil queue:nil usingBlock:^(NSNotification *note) {
        MouseConnection(dispatcher, epoch, (GCMouse *)note.object, true);
    }];
    dispatcher->disconnect = [center addObserverForName:GCMouseDidDisconnectNotification
                                                object:nil queue:nil usingBlock:^(NSNotification *note) {
        MouseConnection(dispatcher, epoch, (GCMouse *)note.object, false);
    }];
    if (!dispatcher->connect || !dispatcher->disconnect) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    for (GCMouse *mouse in GCMouse.mice) {
        BindMouse(dispatcher, mouse);
    }
    BindMouse(dispatcher, GCMouse.current);
    return HWSI_OK;
}

static HwsiResult RegisterMouse(HwsiInput *input, bool add) {
    // A notification already in flight can outlive the final client.
    static auto *const dispatcher = new GcDispatcher();
    if (!dispatcher->queue) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    return OnGcQueue(dispatcher, [input, add] {
        auto &clients = dispatcher->clients;
        if (add) {
            clients.push_back(input);
            if (clients.size() == 1) {
                const auto result = InputBoundary([] { return StartDispatcher(dispatcher); });
                if (result != HWSI_OK) {
                    clients.pop_back();
                    StopDispatcher(dispatcher);
                }
                return result;
            }
        } else {
            clients.erase(std::remove(clients.begin(), clients.end(), input), clients.end());
            if (clients.empty()) {
                StopDispatcher(dispatcher);
            }
        }
        return HWSI_OK;
    });
}

static bool CopyDeltas(CGEventRef event, HwsiRawMouseSample *out_sample) {
    if (!event) {
        return false;
    }
    out_sample->delta_x = static_cast<double>(CGEventGetIntegerValueField(event, kCGMouseEventDeltaX));
    out_sample->delta_y = static_cast<double>(CGEventGetIntegerValueField(event, kCGMouseEventDeltaY));
    return true;
}

static void CopyScroll(NSEvent *event, HwsiRawMouseSample *out_sample) {
    if (event.type != NSEventTypeScrollWheel) {
        return;
    }
    out_sample->scroll_x = event.scrollingDeltaX;
    out_sample->scroll_y = event.scrollingDeltaY;
}

static uint32_t OtherMouseBit(NSEvent *event, bool *down) {
    const NSInteger number = event.buttonNumber;
    if (number < 0 || number >= 32) {
        return 0;
    }
    *down = event.type == NSEventTypeOtherMouseDown;
    return 1u << static_cast<uint32_t>(number);
}

static uint32_t ButtonBitForType(NSEvent *event, bool *down) {
    switch (event.type) {
    case NSEventTypeLeftMouseDown:
        *down = true;
        return 1u;
    case NSEventTypeLeftMouseUp:
        *down = false;
        return 1u;
    case NSEventTypeRightMouseDown:
        *down = true;
        return 2u;
    case NSEventTypeRightMouseUp:
        *down = false;
        return 2u;
    case NSEventTypeOtherMouseDown:
    case NSEventTypeOtherMouseUp:
        return OtherMouseBit(event, down);
    default:
        return 0u;
    }
}

static void CopyButtons(NSEvent *event, HwsiRawMouseSample *out_sample) {
    out_sample->button_mask = static_cast<uint32_t>(NSEvent.pressedMouseButtons);
    bool down = false;
    const uint32_t bit = ButtonBitForType(event, &down);
    if (bit == 0) {
        return;
    }
    out_sample->button_changes = bit;
    if (down) {
        out_sample->button_mask |= bit;
    } else {
        out_sample->button_mask &= ~bit;
    }
}

static HwsiResult FillSample(NSEvent *event, HwsiRawMouseSample *out_sample) {
    if (!CopyDeltas(event.CGEvent, out_sample)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    CopyScroll(event, out_sample);
    CopyButtons(event, out_sample);
    out_sample->event_time_ns = EventTimeNs(event.timestamp);
    out_sample->valid = true;
    return HWSI_OK;
}

static NSEvent *ResolveEvent(void *ns_event) {
    if (ns_event) {
        return (__bridge NSEvent *)ns_event;
    }
    return [NSApp currentEvent];
}

static bool SamplePending(const HwsiInput *input) {
    if (input->acc_x != 0.0) {
        return true;
    }
    if (input->acc_y != 0.0) {
        return true;
    }
    if (input->acc_sx != 0.0) {
        return true;
    }
    if (input->acc_sy != 0.0) {
        return true;
    }
    return input->changes != 0;
}

static bool KnownMouseMode(HwsiMouseMode mode) {
    if (mode == HWSI_MOUSE_MODE_AUTO) {
        return true;
    }
    if (mode == HWSI_MOUSE_MODE_OFF) {
        return true;
    }
    if (mode == HWSI_MOUSE_MODE_CGEVENT) {
        return true;
    }
    return mode == HWSI_MOUSE_MODE_GCMOUSE;
}

static bool ConfigAccepted(const HwsiInputConfig *cfg) {
    if (!cfg) {
        return false;
    }
    if (cfg->struct_size != 0 && cfg->struct_size < sizeof(HwsiInputConfig)) {
        return false;
    }
    return KnownMouseMode(cfg->mode);
}

static HwsiResult CreateInput(const HwsiInputConfig *cfg, HwsiInput **out_input) {
    auto input = std::make_unique<HwsiInput>();
    input->active = ResolveMode(cfg->mode);
    input->disable_coalescing = cfg->disable_mouse_coalescing_on_capture;
    if (input->active == HWSI_MOUSE_MODE_GCMOUSE) {
        const auto result = RegisterMouse(input.get(), true);
        if (result != HWSI_OK) {
            return result;
        }
    }
    *out_input = input.release();
    return HWSI_OK;
}

static bool IsInteractiveRole(HwsiThreadRole role) {
    if (role == HWSI_THREAD_ROLE_RENDER_WORKER) {
        return true;
    }
    if (role == HWSI_THREAD_ROLE_PRESENTER_WORKER) {
        return true;
    }
    return role == HWSI_THREAD_ROLE_INPUT_WORKER;
}

static qos_class_t QosForRole(HwsiThreadRole role, bool *supported) {
    *supported = true;
    if (IsInteractiveRole(role)) {
        return QOS_CLASS_USER_INTERACTIVE;
    }
    if (role == HWSI_THREAD_ROLE_DEFAULT) {
        return QOS_CLASS_DEFAULT;
    }
    *supported = false;
    return QOS_CLASS_DEFAULT;
}

} // namespace

extern "C" {

void hwsi_input_default_config(HwsiInputConfig *out_cfg) {
    if (!out_cfg) {
        return;
    }
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->struct_size = static_cast<uint32_t>(sizeof(*out_cfg));
    out_cfg->mode = HWSI_MOUSE_MODE_AUTO;
    out_cfg->disable_mouse_coalescing_on_capture = true;
}

HwsiResult hwsi_input_create(const HwsiInputConfig *cfg, HwsiInput **out_input) {
    if (!ConfigAccepted(cfg) || !out_input) {
        if (out_input) {
            *out_input = nullptr;
        }
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    *out_input = nullptr;
    return InputBoundary([&] { return CreateInput(cfg, out_input); });
}

void hwsi_input_destroy(HwsiInput *input) {
    if (!input) {
        return;
    }
    std::unique_ptr<HwsiInput> owner(input);
    if (input->active == HWSI_MOUSE_MODE_GCMOUSE) {
        InputBoundary([&] { return RegisterMouse(input, false); });
    }
    InputBoundary([&] { return SetCapture(input, false); });
}

HwsiResult hwsi_input_set_capture(HwsiInput *input, bool captured) {
    if (!input) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    return InputBoundary([&] { return SetCapture(input, captured); });
}

HwsiResult hwsi_input_read_cgevent_delta(HwsiInput *input, void *ns_event, HwsiRawMouseSample *out_sample) {
    if (!input || !out_sample) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    std::memset(out_sample, 0, sizeof(*out_sample));
    return InputBoundary([&] {
        NSEvent *event = ResolveEvent(ns_event);
        if (!event) {
            return HWSI_ERROR_INVALID_ARGUMENT;
        }
        return FillSample(event, out_sample);
    });
}

HwsiResult hwsi_input_poll_gcmouse(HwsiInput *input, HwsiRawMouseSample *out_sample) {
    if (!input || !out_sample) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    std::memset(out_sample, 0, sizeof(*out_sample));
    if (input->active != HWSI_MOUSE_MODE_GCMOUSE) {
        return HWSI_ERROR_INVALID_STATE;
    }
    return InputBoundary([&] {
        std::lock_guard<std::mutex> lock(input->mu);
        out_sample->delta_x = input->acc_x;
        out_sample->delta_y = input->acc_y;
        out_sample->scroll_x = input->acc_sx;
        out_sample->scroll_y = input->acc_sy;
        out_sample->button_mask = input->buttons;
        out_sample->button_changes = input->changes;
        out_sample->event_time_ns = input->last_event_ns;
        out_sample->valid = SamplePending(input);
        input->acc_x = 0;
        input->acc_y = 0;
        input->acc_sx = 0;
        input->acc_sy = 0;
        input->changes = 0;
        return HWSI_OK;
    });
}

HwsiMouseMode hwsi_input_active_mode(const HwsiInput *input) {
    if (!input) {
        return HWSI_MOUSE_MODE_OFF;
    }
    return input->active;
}

HwsiResult hwsi_qos_set_current_thread(HwsiThreadRole role) {
    bool supported = false;
    const qos_class_t qos = QosForRole(role, &supported);
    if (!supported) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    static thread_local bool qos_eperm_latched = false;
    if (qos_eperm_latched) {
        return HWSI_SUBOPTIMAL;
    }
    errno = 0;
    const int rc = pthread_set_qos_class_self_np(qos, 0);
    if (rc == 0) {
        return HWSI_OK;
    }
    if (rc == EPERM || (rc == -1 && errno == EPERM)) {
        qos_eperm_latched = true;
        return HWSI_SUBOPTIMAL;
    }
    return HWSI_ERROR_UNSUPPORTED;
}

HwsiActivityToken *hwsi_qos_begin_latency_critical(const char *reason) {
    std::unique_ptr<HwsiActivityToken> token;
    const auto result = InputBoundary([&] {
        token = std::make_unique<HwsiActivityToken>();
        const char *text = reason ? reason : "HedgehogWSI latency critical";
        NSString *why = [NSString stringWithUTF8String:text];
        if (!why) {
            why = @"HedgehogWSI latency critical";
        }
        NSActivityOptions options = NSActivityUserInitiated | NSActivityLatencyCritical;
        token->activity = [[NSProcessInfo processInfo] beginActivityWithOptions:options reason:why];
        return token->activity ? HWSI_OK : HWSI_ERROR_INVALID_STATE;
    });
    return result == HWSI_OK ? token.release() : nullptr;
}

void hwsi_qos_end_latency_critical(HwsiActivityToken *token) {
    std::unique_ptr<HwsiActivityToken> owner(token);
    if (token && token->activity) {
        InputBoundary([&] {
            [[NSProcessInfo processInfo] endActivity:token->activity];
            return HWSI_OK;
        });
    }
}

} // extern "C"
