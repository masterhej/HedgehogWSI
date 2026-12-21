// macOS tests for capture-scoped coalescing, CGEvent deltas, GCMouse polling,
// thread QoS, and latency-critical activity tokens.

#include "hedgehogwsi/hwsi_input.h"

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sched.h>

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

static HwsiInput *MakeInput(HwsiMouseMode mode, bool disable_coalescing) {
    HwsiInputConfig cfg{};
    hwsi_input_default_config(&cfg);
    cfg.mode = mode;
    cfg.disable_mouse_coalescing_on_capture = disable_coalescing;
    HwsiInput *input = nullptr;
    CHECK(hwsi_input_create(&cfg, &input) == HWSI_OK);
    return input;
}

static void TestDefaultAndInvalid() {
    HwsiInputConfig cfg{};
    hwsi_input_default_config(nullptr);
    hwsi_input_default_config(&cfg);
    CHECK(cfg.struct_size == sizeof(cfg));
    CHECK(cfg.mode == HWSI_MOUSE_MODE_AUTO);
    CHECK(cfg.disable_mouse_coalescing_on_capture);
    HwsiInput *input = nullptr;
    CHECK(hwsi_input_create(nullptr, &input) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(input == nullptr);
    cfg.struct_size = 4;
    CHECK(hwsi_input_create(&cfg, &input) == HWSI_ERROR_INVALID_ARGUMENT);
    cfg.struct_size = static_cast<uint32_t>(sizeof(cfg));
    cfg.mode = static_cast<HwsiMouseMode>(99);
    CHECK(hwsi_input_create(&cfg, &input) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(input == nullptr);
    CHECK(hwsi_input_set_capture(nullptr, true) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_input_active_mode(nullptr) == HWSI_MOUSE_MODE_OFF);
    HwsiRawMouseSample sample{};
    CHECK(hwsi_input_read_cgevent_delta(nullptr, nullptr, &sample) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_input_poll_gcmouse(nullptr, &sample) == HWSI_ERROR_INVALID_ARGUMENT);
    hwsi_input_destroy(nullptr);
    hwsi_qos_end_latency_critical(nullptr);
}

static void TestOneMode(HwsiMouseMode mode, HwsiMouseMode expected, bool poll_rejected) {
    HwsiInput *input = MakeInput(mode, true);
    if (!input) {
        return;
    }
    CHECK(hwsi_input_active_mode(input) == expected);
    if (poll_rejected) {
        HwsiRawMouseSample sample{};
        CHECK(hwsi_input_poll_gcmouse(input, &sample) == HWSI_ERROR_INVALID_STATE);
    }
    hwsi_input_destroy(input);
}

static void TestModes() {
    TestOneMode(HWSI_MOUSE_MODE_AUTO, HWSI_MOUSE_MODE_CGEVENT, true);
    TestOneMode(HWSI_MOUSE_MODE_OFF, HWSI_MOUSE_MODE_OFF, false);
    TestOneMode(HWSI_MOUSE_MODE_CGEVENT, HWSI_MOUSE_MODE_CGEVENT, false);
}

static void TestCoalescingSaveRestore() {
    [NSEvent setMouseCoalescingEnabled:YES];
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_CGEVENT, true);
    if (!input) {
        return;
    }
    CHECK(hwsi_input_set_capture(input, true) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == NO);
    CHECK(hwsi_input_set_capture(input, true) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == NO);
    CHECK(hwsi_input_set_capture(input, false) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == YES);
    hwsi_input_destroy(input);
}

static void TestCoalescingRestoreOnDestroy() {
    [NSEvent setMouseCoalescingEnabled:YES];
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_CGEVENT, true);
    if (!input) {
        return;
    }
    CHECK(hwsi_input_set_capture(input, true) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == NO);
    hwsi_input_destroy(input);
    CHECK([NSEvent isMouseCoalescingEnabled] == YES);
}

static void TestCoalescingPreservesDisabled() {
    [NSEvent setMouseCoalescingEnabled:NO];
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_CGEVENT, true);
    if (!input) {
        return;
    }
    CHECK(hwsi_input_set_capture(input, true) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == NO);
    CHECK(hwsi_input_set_capture(input, false) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == NO);
    hwsi_input_destroy(input);
}

static void TestCoalescingOptOut() {
    [NSEvent setMouseCoalescingEnabled:YES];
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_CGEVENT, false);
    if (!input) {
        return;
    }
    CHECK(hwsi_input_set_capture(input, true) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == YES);
    CHECK(hwsi_input_set_capture(input, false) == HWSI_OK);
    CHECK([NSEvent isMouseCoalescingEnabled] == YES);
    hwsi_input_destroy(input);
}

static NSEvent *MakeDeltaEvent(int64_t dx, int64_t dy) {
    CGEventRef raw = CGEventCreateMouseEvent(nullptr, kCGEventMouseMoved, CGPointMake(0, 0), kCGMouseButtonLeft);
    if (!raw) {
        return nil;
    }
    CGEventSetIntegerValueField(raw, kCGMouseEventDeltaX, dx);
    CGEventSetIntegerValueField(raw, kCGMouseEventDeltaY, dy);
    NSEvent *event = [NSEvent eventWithCGEvent:raw];
    CFRelease(raw);
    return event;
}

static void TestCgEventDeltas() {
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_CGEVENT, true);
    if (!input) {
        return;
    }
    NSEvent *event = MakeDeltaEvent(12, -5);
    CHECK(event != nil);
    HwsiRawMouseSample sample{};
    if (event) {
        CHECK(hwsi_input_read_cgevent_delta(input, (__bridge void *)event, &sample) == HWSI_OK);
        CHECK(sample.valid);
        CHECK(sample.delta_x == 12.0);
        CHECK(sample.delta_y == -5.0);
    }
    CHECK(hwsi_input_read_cgevent_delta(input, nullptr, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    hwsi_input_destroy(input);
}

static void TestGcMousePoll() {
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_GCMOUSE, true);
    if (!input) {
        return;
    }
    CHECK(hwsi_input_active_mode(input) == HWSI_MOUSE_MODE_GCMOUSE);
    CHECK(hwsi_input_set_capture(input, true) == HWSI_OK);
    HwsiRawMouseSample sample{};
    CHECK(hwsi_input_poll_gcmouse(input, &sample) == HWSI_OK);
    CHECK(hwsi_input_set_capture(input, false) == HWSI_OK);
    sample.delta_x = 4;
    sample.scroll_y = 2;
    sample.valid = true;
    CHECK(hwsi_input_poll_gcmouse(input, &sample) == HWSI_OK);
    CHECK(sample.delta_x == 0);
    CHECK(sample.delta_y == 0);
    CHECK(sample.scroll_x == 0);
    CHECK(sample.scroll_y == 0);
    CHECK(sample.button_changes == 0u);
    CHECK(sample.button_mask == 0u);
    CHECK(sample.valid == false);
    hwsi_input_destroy(input);
}

static qos_class_t CurrentQos() {
    qos_class_t qos = QOS_CLASS_UNSPECIFIED;
    int relative = 0;
    (void)pthread_get_qos_class_np(pthread_self(), &qos, &relative);
    return qos;
}

static void TestQos() {
    CHECK(hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_PRESENTER_WORKER) == HWSI_OK);
    CHECK(CurrentQos() == QOS_CLASS_USER_INTERACTIVE);
    CHECK(hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_INPUT_WORKER) == HWSI_OK);
    CHECK(hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_RENDER_WORKER) == HWSI_OK);
    CHECK(CurrentQos() == QOS_CLASS_USER_INTERACTIVE);
    CHECK(hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_DEFAULT) == HWSI_OK);
    CHECK(CurrentQos() == QOS_CLASS_DEFAULT);
    CHECK(hwsi_qos_set_current_thread(static_cast<HwsiThreadRole>(99)) == HWSI_ERROR_INVALID_ARGUMENT);
}

struct QosEpermResults {
    bool opt_out_applied = false;
    HwsiResult first = HWSI_ERROR_UNSUPPORTED;
    HwsiResult invalid_after_latch = HWSI_ERROR_UNSUPPORTED;
    HwsiResult second = HWSI_ERROR_UNSUPPORTED;
    HwsiResult third = HWSI_ERROR_UNSUPPORTED;
};

static void RunQosEpermWorker(QosEpermResults *results) {
    const int priority = sched_get_priority_min(SCHED_OTHER);
    if (priority < 0) {
        return;
    }
    struct sched_param param {};
    param.sched_priority = priority;
    if (pthread_setschedparam(pthread_self(), SCHED_OTHER, &param) != 0) {
        return;
    }
    results->opt_out_applied = true;
    results->first = hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_PRESENTER_WORKER);
    results->invalid_after_latch = hwsi_qos_set_current_thread(static_cast<HwsiThreadRole>(99));
    results->second = hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_INPUT_WORKER);
    results->third = hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_RENDER_WORKER);
}

static void TestQosEpermLatch() {
    QosEpermResults results{};
    std::thread worker(RunQosEpermWorker, &results);
    worker.join();
    if (!results.opt_out_applied) {
        return;
    }
    CHECK(results.first == HWSI_SUBOPTIMAL);
    CHECK(results.invalid_after_latch == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(results.second == HWSI_SUBOPTIMAL);
    CHECK(results.third == HWSI_SUBOPTIMAL);
}

static NSEvent *MakeMouse(CGEventType type, int64_t button_number) {
    CGEventRef raw = CGEventCreateMouseEvent(nullptr, type, CGPointMake(1, 1), kCGMouseButtonLeft);
    if (!raw) {
        return nil;
    }
    CGEventSetIntegerValueField(raw, kCGMouseEventButtonNumber, button_number);
    NSEvent *event = [NSEvent eventWithCGEvent:raw];
    CFRelease(raw);
    return event;
}

static void TestOtherMouseButtons() {
    HwsiInput *input = MakeInput(HWSI_MOUSE_MODE_CGEVENT, true);
    if (!input) {
        return;
    }
    NSEvent *other = MakeMouse(kCGEventOtherMouseDown, 3);
    CHECK(other != nil);
    if (other != nil) {
        CHECK(other.type == NSEventTypeOtherMouseDown);
        CHECK(other.buttonNumber == 3);
        HwsiRawMouseSample sample{};
        CHECK(hwsi_input_read_cgevent_delta(input, (__bridge void *)other, &sample) == HWSI_OK);
        CHECK(sample.button_changes == (1u << 3));
        CHECK((sample.button_mask & (1u << 3)) != 0u);
    }
    NSEvent *high = MakeMouse(kCGEventOtherMouseDown, 40);
    if (high != nil && high.buttonNumber >= 32) {
        HwsiRawMouseSample sample{};
        CHECK(hwsi_input_read_cgevent_delta(input, (__bridge void *)high, &sample) == HWSI_OK);
        CHECK(sample.button_changes == 0u);
    }
    NSEvent *left = MakeMouse(kCGEventLeftMouseDown, 0);
    if (left != nil && left.type == NSEventTypeLeftMouseDown) {
        HwsiRawMouseSample sample{};
        CHECK(hwsi_input_read_cgevent_delta(input, (__bridge void *)left, &sample) == HWSI_OK);
        CHECK(sample.button_changes == 1u);
    }
    hwsi_input_destroy(input);
}

static void TestActivityToken() {
    HwsiActivityToken *token = hwsi_qos_begin_latency_critical("hedgehogwsi-test");
    CHECK(token != nullptr);
    hwsi_qos_end_latency_critical(token);
    HwsiActivityToken *again = hwsi_qos_begin_latency_critical(nullptr);
    CHECK(again != nullptr);
    hwsi_qos_end_latency_critical(again);
    hwsi_qos_end_latency_critical(nullptr);
}

int main() {
    @autoreleasepool {
        const BOOL original = [NSEvent isMouseCoalescingEnabled];
        TestDefaultAndInvalid();
        TestModes();
        TestCoalescingSaveRestore();
        TestCoalescingRestoreOnDestroy();
        TestCoalescingPreservesDisabled();
        TestCoalescingOptOut();
        TestCgEventDeltas();
        TestOtherMouseButtons();
        TestGcMousePoll();
        TestQos();
        TestQosEpermLatch();
        TestActivityToken();
        [NSEvent setMouseCoalescingEnabled:original];
        if (g_fails != 0) {
            std::fprintf(stderr, "%d input failure(s)\n", g_fails);
            return 1;
        }
        std::printf("test_input_macos ok\n");
        return 0;
    }
}
