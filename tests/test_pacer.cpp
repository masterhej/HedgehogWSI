#include "hedgehogwsi/hwsi_input.h"
#include "hedgehogwsi/hwsi_pacer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>
#include <thread>

namespace {

constexpr double kNsPerMs = 1'000'000.0;
constexpr std::size_t kExtensionSentinelBytes = 16u;
constexpr unsigned char kExtensionSentinelByte = 0xA5u;
int g_failures = 0;

static_assert(HWSI_VERSION_MAJOR == 0u, "HWSI_VERSION_MAJOR must be 0");
static_assert(HWSI_VERSION_MINOR == 6u, "HWSI_VERSION_MINOR must be 6");
static_assert(HWSI_VERSION_PATCH == 2u, "HWSI_VERSION_PATCH must be 2");

struct ExtendedPacerConfig {
    HwsiPacerConfig base;
    unsigned char trailing[kExtensionSentinelBytes];
};

struct ExtendedFrameFeedback {
    HwsiFrameFeedback base;
    unsigned char trailing[kExtensionSentinelBytes];
};

struct ExtendedPacerTelemetry {
    HwsiPacerTelemetry base;
    unsigned char trailing[kExtensionSentinelBytes];
};

struct PacerConfigV1Layout {
    std::uint32_t struct_size;
    HwsiPacerMode mode;
    double target_block_wait_ms;
    double increase_threshold_ms;
    double low_guard_ms;
    double max_step_up_ms;
    double max_delay_ms;
    double min_refresh_ms;
    double max_refresh_ms;
};

struct FrameFeedbackV1Layout {
    std::uint32_t struct_size;
    std::uint64_t frame_id;
    std::uint64_t acquire_wait_ns;
    std::uint64_t submit_block_ns;
    std::uint64_t cpu_build_ns;
    std::uint64_t gpu_exec_ns;
    std::uint64_t presented_time_ns;
    bool present_dropped;
    bool is_fifo;
};

struct PacerTelemetryV1Layout {
    std::uint32_t struct_size;
    HwsiPacerMode mode;
    std::uint64_t current_delay_ns;
    std::uint64_t last_slept_ns;
    std::uint64_t last_wake_overshoot_ns;
    double ema_block_wait_ms;
    double ema_gpu_ms;
    double ema_cpu_build_ms;
    double ema_refresh_period_ms;
    std::uint64_t observed_frames;
    std::uint64_t displayed_frames;
    std::uint64_t dropped_frames;
    std::uint64_t backoff_events;
};

constexpr std::uint32_t kConfigV1MinSize =
    static_cast<std::uint32_t>(sizeof(PacerConfigV1Layout));
constexpr std::uint32_t kFeedbackV1MinSize =
    static_cast<std::uint32_t>(sizeof(FrameFeedbackV1Layout));
constexpr std::uint32_t kTelemetryV1MinSize =
    static_cast<std::uint32_t>(sizeof(PacerTelemetryV1Layout));

static_assert(sizeof(void *) != 8u || kConfigV1MinSize == 64u,
              "64-bit v1 config ABI size changed");
static_assert(sizeof(void *) != 8u || kFeedbackV1MinSize == 64u,
              "64-bit v1 feedback ABI size changed");
static_assert(sizeof(void *) != 8u || kTelemetryV1MinSize == 96u,
              "64-bit v1 telemetry ABI size changed");

void fill_sentinel(unsigned char *bytes) {
    for (std::size_t index = 0; index < kExtensionSentinelBytes; ++index) {
        bytes[index] = kExtensionSentinelByte;
    }
}

bool sentinel_intact(const unsigned char *bytes) {
    for (std::size_t index = 0; index < kExtensionSentinelBytes; ++index) {
        if (bytes[index] != kExtensionSentinelByte) {
            return false;
        }
    }
    return true;
}

void check_condition(bool condition, const char *expression, int line) {
    if (!condition) {
        ++g_failures;
        std::cerr << "line " << line << ": check failed: " << expression << '\n';
    }
}

#define CHECK(expression) check_condition((expression), #expression, __LINE__)

bool near(double actual, double expected, double tolerance) {
    return std::fabs(actual - expected) <= tolerance;
}

std::uint64_t ms_to_ns(double ms) {
    return static_cast<std::uint64_t>(std::llround(ms * kNsPerMs));
}

HwsiFrameFeedback make_feedback() {
    HwsiFrameFeedback feedback{};
    feedback.struct_size = static_cast<std::uint32_t>(sizeof(HwsiFrameFeedback));
    feedback.is_fifo = true;
    return feedback;
}

HwsiPacerConfig default_config() {
    HwsiPacerConfig cfg{};
    hwsi_pacer_default_config(&cfg);
    return cfg;
}

ExtendedPacerConfig make_extended_config(const HwsiPacerConfig &cfg) {
    ExtendedPacerConfig extended{};
    extended.base = cfg;
    extended.base.struct_size = static_cast<std::uint32_t>(sizeof(ExtendedPacerConfig));
    fill_sentinel(extended.trailing);
    return extended;
}

ExtendedFrameFeedback make_extended_feedback(const HwsiFrameFeedback &feedback) {
    ExtendedFrameFeedback extended{};
    extended.base = feedback;
    extended.base.struct_size = static_cast<std::uint32_t>(sizeof(ExtendedFrameFeedback));
    fill_sentinel(extended.trailing);
    return extended;
}

ExtendedPacerTelemetry make_extended_telemetry() {
    ExtendedPacerTelemetry extended{};
    extended.base.struct_size = static_cast<std::uint32_t>(sizeof(ExtendedPacerTelemetry));
    fill_sentinel(extended.trailing);
    return extended;
}

HwsiPacer *create_pacer_or_null(const HwsiPacerConfig &cfg) {
    HwsiPacer *pacer = nullptr;
    if (hwsi_pacer_create(&cfg, &pacer) != HWSI_OK) {
        return nullptr;
    }
    return pacer;
}

void observe_block_ms(HwsiPacer *pacer, double block_ms, bool is_fifo = true) {
    HwsiFrameFeedback feedback = make_feedback();
    feedback.acquire_wait_ns = ms_to_ns(block_ms);
    feedback.submit_block_ns = ms_to_ns(block_ms * 0.5);
    feedback.is_fifo = is_fifo;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
}

void seed_constant_stall(HwsiPacer *pacer, int frames) {
    for (int i = 0; i < frames; ++i) {
        observe_block_ms(pacer, 14.7);
    }
}

bool read_telemetry(HwsiPacer *pacer, HwsiPacerTelemetry &telemetry) {
    telemetry = HwsiPacerTelemetry{};
    telemetry.struct_size = static_cast<std::uint32_t>(sizeof(HwsiPacerTelemetry));
    return hwsi_pacer_get_telemetry(pacer, &telemetry) == HWSI_OK;
}

void test_qos_roles() {
    CHECK(hwsi_qos_set_current_thread(static_cast<HwsiThreadRole>(99)) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_qos_set_current_thread(HWSI_THREAD_ROLE_MAX_ENUM) == HWSI_ERROR_INVALID_ARGUMENT);
#if !defined(__APPLE__)
    for (const auto role : {HWSI_THREAD_ROLE_DEFAULT, HWSI_THREAD_ROLE_RENDER_WORKER,
                            HWSI_THREAD_ROLE_PRESENTER_WORKER, HWSI_THREAD_ROLE_INPUT_WORKER}) {
        CHECK(hwsi_qos_set_current_thread(role) == HWSI_ERROR_UNSUPPORTED);
    }
#endif
}

void test_abi_rejects_null_and_undersized_structs() {
    HwsiPacerConfig zero_cfg = default_config();
    zero_cfg.struct_size = 0u;
    HwsiPacerConfig short_cfg = default_config();
    short_cfg.struct_size = static_cast<std::uint32_t>(kConfigV1MinSize - 1u);

    HwsiPacer *pacer = nullptr;
    CHECK(hwsi_pacer_create(nullptr, &pacer) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(pacer == nullptr);
    CHECK(hwsi_pacer_create(&zero_cfg, &pacer) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(pacer == nullptr);
    CHECK(hwsi_pacer_create(&short_cfg, &pacer) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(pacer == nullptr);

    const HwsiPacerConfig valid_cfg = default_config();
    pacer = create_pacer_or_null(valid_cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    CHECK(hwsi_pacer_reconfigure(pacer, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_reconfigure(pacer, &zero_cfg) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_reconfigure(pacer, &short_cfg) == HWSI_ERROR_INVALID_ARGUMENT);

    HwsiFrameFeedback zero_feedback = make_feedback();
    zero_feedback.struct_size = 0u;
    HwsiFrameFeedback short_feedback = make_feedback();
    short_feedback.struct_size =
        static_cast<std::uint32_t>(kFeedbackV1MinSize - 1u);
    CHECK(hwsi_pacer_observe_frame(pacer, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_observe_frame(pacer, &zero_feedback) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_observe_frame(pacer, &short_feedback) == HWSI_ERROR_INVALID_ARGUMENT);

    HwsiPacerTelemetry zero_telemetry{};
    HwsiPacerTelemetry short_telemetry{};
    short_telemetry.struct_size =
        static_cast<std::uint32_t>(kTelemetryV1MinSize - 1u);
    CHECK(hwsi_pacer_get_telemetry(pacer, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_get_telemetry(pacer, &zero_telemetry) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_get_telemetry(pacer, &short_telemetry) == HWSI_ERROR_INVALID_ARGUMENT);
    hwsi_pacer_destroy(pacer);
}

void test_extended_structs_are_abi_compatible() {
    HwsiPacerConfig low_latency_cfg = default_config();
    low_latency_cfg.mode = HWSI_PACER_MODE_LOW_LATENCY_EMA;
    const ExtendedPacerConfig create_cfg = make_extended_config(low_latency_cfg);

    HwsiPacer *pacer = nullptr;
    CHECK(hwsi_pacer_create(&create_cfg.base, &pacer) == HWSI_OK);
    CHECK(pacer != nullptr);
    CHECK(create_cfg.base.struct_size ==
          static_cast<std::uint32_t>(sizeof(ExtendedPacerConfig)));
    CHECK(sentinel_intact(create_cfg.trailing));
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    feedback.gpu_exec_ns = ms_to_ns(10.0);
    feedback.cpu_build_ns = ms_to_ns(2.0);
    const ExtendedFrameFeedback extended_feedback = make_extended_feedback(feedback);
    CHECK(hwsi_pacer_observe_frame(pacer, &extended_feedback.base) == HWSI_OK);
    CHECK(extended_feedback.base.struct_size ==
          static_cast<std::uint32_t>(sizeof(ExtendedFrameFeedback)));
    CHECK(sentinel_intact(extended_feedback.trailing));

    ExtendedPacerTelemetry telemetry = make_extended_telemetry();
    CHECK(hwsi_pacer_get_telemetry(pacer, &telemetry.base) == HWSI_OK);
    CHECK(telemetry.base.struct_size ==
          static_cast<std::uint32_t>(sizeof(ExtendedPacerTelemetry)));
    CHECK(sentinel_intact(telemetry.trailing));
    CHECK(telemetry.base.mode == HWSI_PACER_MODE_LOW_LATENCY_EMA);
    CHECK(telemetry.base.observed_frames == 1u);
    CHECK(near(telemetry.base.ema_gpu_ms, 10.0, 0.0001));
    CHECK(near(telemetry.base.ema_cpu_build_ms, 2.0, 0.0001));

    HwsiPacerConfig off_cfg = default_config();
    off_cfg.mode = HWSI_PACER_MODE_OFF;
    const ExtendedPacerConfig reconfigure_cfg = make_extended_config(off_cfg);
    CHECK(hwsi_pacer_reconfigure(pacer, &reconfigure_cfg.base) == HWSI_OK);
    CHECK(reconfigure_cfg.base.struct_size ==
          static_cast<std::uint32_t>(sizeof(ExtendedPacerConfig)));
    CHECK(sentinel_intact(reconfigure_cfg.trailing));

    ExtendedPacerTelemetry off_telemetry = make_extended_telemetry();
    CHECK(hwsi_pacer_get_telemetry(pacer, &off_telemetry.base) == HWSI_OK);
    CHECK(off_telemetry.base.struct_size ==
          static_cast<std::uint32_t>(sizeof(ExtendedPacerTelemetry)));
    CHECK(sentinel_intact(off_telemetry.trailing));
    CHECK(off_telemetry.base.mode == HWSI_PACER_MODE_OFF);
    hwsi_pacer_destroy(pacer);
}

void test_default_config_and_struct_size_validation() {
    const HwsiPacerConfig cfg = default_config();
    CHECK(cfg.struct_size == sizeof(HwsiPacerConfig));
    CHECK(cfg.mode == HWSI_PACER_MODE_VSYNC_JIT);
    CHECK(near(cfg.target_block_wait_ms, 2.0, 0.0001));
    CHECK(near(cfg.increase_threshold_ms, 2.25, 0.0001));
    CHECK(near(cfg.low_guard_ms, 1.20, 0.0001));
    CHECK(near(cfg.max_step_up_ms, 1.50, 0.0001));
    CHECK(near(cfg.max_delay_ms, 15.0, 0.0001));
    CHECK(near(cfg.min_refresh_ms, 2.0, 0.0001));
    CHECK(near(cfg.max_refresh_ms, 34.0, 0.0001));
    CHECK(cfg.target_fps == 0.0);
    CHECK(cfg.display_hz == 0.0);
    CHECK(cfg.min_frame_interval_ms == 0.0);

    HwsiPacer *pacer = nullptr;
    HwsiPacerConfig bad_cfg = cfg;
    bad_cfg.struct_size = kConfigV1MinSize - 1u;
    CHECK(hwsi_pacer_create(&bad_cfg, &pacer) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(pacer == nullptr);
    CHECK(hwsi_pacer_create(&cfg, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);

    pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    feedback.struct_size = kFeedbackV1MinSize - 1u;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_ERROR_INVALID_ARGUMENT);
    HwsiPacerTelemetry telemetry{};
    CHECK(hwsi_pacer_get_telemetry(pacer, &telemetry) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_pacer_reconfigure(pacer, &bad_cfg) == HWSI_ERROR_INVALID_ARGUMENT);
    std::uint64_t zero_sleep_ns = 1u;
    CHECK(hwsi_pacer_wait_before_input(pacer, &zero_sleep_ns) == HWSI_OK);
    CHECK(zero_sleep_ns == 0u);
    hwsi_pacer_destroy(pacer);
}

void test_vsync_jit_convergence() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    constexpr double initial_stall_ms = 14.7;
    double residual_stall_ms = initial_stall_ms;
    for (int frame = 0; frame < 160; ++frame) {
        observe_block_ms(pacer, residual_stall_ms);
        const double delay_ms =
            static_cast<double>(hwsi_pacer_recommended_delay_ns(pacer)) / kNsPerMs;
        residual_stall_ms = std::max(0.0, initial_stall_ms - delay_ms);
    }

    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(residual_stall_ms >= 1.8);
    CHECK(residual_stall_ms <= 2.3);
    CHECK(telemetry.current_delay_ns >= ms_to_ns(11.5));
    CHECK(telemetry.current_delay_ns <= ms_to_ns(13.0));
    CHECK(telemetry.backoff_events == 0u);
    CHECK(telemetry.observed_frames == 160u);
    hwsi_pacer_destroy(pacer);
}

void test_low_guard_backoff() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    observe_block_ms(pacer, 14.7);
    observe_block_ms(pacer, 14.7);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) == ms_to_ns(3.0));
    observe_block_ms(pacer, 0.5);

    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(near(static_cast<double>(telemetry.current_delay_ns) / kNsPerMs, 1.95, 0.001));
    CHECK(telemetry.backoff_events == 1u);
    hwsi_pacer_destroy(pacer);
}

void test_cancel_and_clear_cancel() {
    HwsiPacerConfig cfg = default_config();
    cfg.max_delay_ms = 200.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }
    seed_constant_stall(pacer, 100);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) == ms_to_ns(150.0));

    std::atomic<bool> started{false};
    HwsiResult wait_result = HWSI_OK;
    std::uint64_t slept_ns = 0u;
    const std::uint64_t begin_ns = hwsi_now_ns();
    std::thread waiter([&] {
        started.store(true, std::memory_order_release);
        wait_result = hwsi_pacer_wait_before_input(pacer, &slept_ns);
    });
    while (!started.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    hwsi_pacer_cancel_wait(pacer);
    waiter.join();
    const double elapsed_ms = static_cast<double>(hwsi_now_ns() - begin_ns) / kNsPerMs;

    CHECK(wait_result == HWSI_ERROR_CANCELLED);
    CHECK(elapsed_ms < 50.0);
    CHECK(slept_ns < ms_to_ns(140.0));

    hwsi_pacer_clear_cancel(pacer);
    hwsi_pacer_reset(pacer);
    observe_block_ms(pacer, 14.7);
    slept_ns = 0u;
    wait_result = hwsi_pacer_wait_before_input(pacer, &slept_ns);
    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(wait_result == HWSI_OK);
    CHECK(slept_ns >= ms_to_ns(0.5));
    CHECK(telemetry.last_slept_ns == slept_ns);
    CHECK(telemetry.last_wake_overshoot_ns < ms_to_ns(100.0));
    hwsi_pacer_destroy(pacer);
}

void test_low_latency_ema() {
    HwsiPacerConfig cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_LOW_LATENCY_EMA;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    feedback.gpu_exec_ns = ms_to_ns(10.0);
    feedback.cpu_build_ns = ms_to_ns(2.0);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) == ms_to_ns(7.85));

    feedback.gpu_exec_ns = ms_to_ns(20.0);
    feedback.cpu_build_ns = ms_to_ns(4.0);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);

    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(near(telemetry.ema_gpu_ms, 12.0, 0.0001));
    CHECK(near(telemetry.ema_cpu_build_ms, 2.4, 0.0001));
    CHECK(near(static_cast<double>(telemetry.current_delay_ns) / kNsPerMs, 9.45, 0.001));
    hwsi_pacer_destroy(pacer);
}

void test_dropped_presented_time_isolation() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    feedback.presented_time_ns = 1'000'000'000u;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    feedback.presented_time_ns = 1'016'700'000u;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);

    HwsiPacerTelemetry before_drop{};
    CHECK(read_telemetry(pacer, before_drop));
    CHECK(near(before_drop.ema_refresh_period_ms, 16.7, 0.0001));

    feedback.presented_time_ns = 1'050'100'000u;
    feedback.present_dropped = true;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);

    HwsiPacerTelemetry after_drop{};
    CHECK(read_telemetry(pacer, after_drop));
    CHECK(after_drop.dropped_frames == 1u);
    CHECK(after_drop.displayed_frames == 2u);
    CHECK(near(after_drop.ema_refresh_period_ms, before_drop.ema_refresh_period_ms, 0.0001));
    hwsi_pacer_destroy(pacer);
}

void observe_presented(HwsiPacer *pacer, std::uint64_t presented_ns, bool dropped) {
    HwsiFrameFeedback feedback = make_feedback();
    feedback.presented_time_ns = presented_ns;
    feedback.present_dropped = dropped;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
}

void test_zero_presented_time_is_not_a_displayed_frame() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    constexpr std::uint64_t t0 = 1'000'000'000u;
    constexpr std::uint64_t t1 = t0 + 16'700'000u;
    observe_presented(pacer, t0, false);
    observe_presented(pacer, t1, false);

    HwsiPacerTelemetry established{};
    CHECK(read_telemetry(pacer, established));
    CHECK(established.displayed_frames == 2u);
    CHECK(established.dropped_frames == 0u);
    CHECK(near(established.ema_refresh_period_ms, 16.7, 0.0001));

    observe_presented(pacer, 0u, false);
    HwsiPacerTelemetry after_zero{};
    CHECK(read_telemetry(pacer, after_zero));
    CHECK(after_zero.displayed_frames == 2u);
    CHECK(after_zero.dropped_frames == 0u);
    CHECK(near(after_zero.ema_refresh_period_ms, established.ema_refresh_period_ms, 0.0001));

    const std::uint64_t t2 = t1 + 33'400'000u;
    observe_presented(pacer, t2, false);
    HwsiPacerTelemetry after_gap{};
    CHECK(read_telemetry(pacer, after_gap));
    CHECK(after_gap.displayed_frames == 3u);
    CHECK(near(after_gap.ema_refresh_period_ms, 16.7, 0.0001));

    observe_presented(pacer, t2 + 10'000'000u, false);
    HwsiPacerTelemetry resumed{};
    CHECK(read_telemetry(pacer, resumed));
    CHECK(resumed.displayed_frames == 4u);
    CHECK(near(resumed.ema_refresh_period_ms, 15.36, 0.001));
    hwsi_pacer_destroy(pacer);
}

void test_post_drop_gap_does_not_corrupt_refresh_ema() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    constexpr std::uint64_t t0 = 2'000'000'000u;
    constexpr std::uint64_t t1 = t0 + 16'700'000u;
    observe_presented(pacer, t0, false);
    observe_presented(pacer, t1, false);
    observe_presented(pacer, t1 + 33'400'000u, true);

    HwsiPacerTelemetry after_drop{};
    CHECK(read_telemetry(pacer, after_drop));
    CHECK(after_drop.displayed_frames == 2u);
    CHECK(after_drop.dropped_frames == 1u);
    CHECK(near(after_drop.ema_refresh_period_ms, 16.7, 0.0001));

    const std::uint64_t t2 = t1 + 33'400'000u;
    observe_presented(pacer, t2, false);
    HwsiPacerTelemetry after_gap{};
    CHECK(read_telemetry(pacer, after_gap));
    CHECK(after_gap.displayed_frames == 3u);
    CHECK(after_gap.dropped_frames == 1u);
    CHECK(near(after_gap.ema_refresh_period_ms, 16.7, 0.0001));

    observe_presented(pacer, t2 + 10'000'000u, false);
    HwsiPacerTelemetry resumed{};
    CHECK(read_telemetry(pacer, resumed));
    CHECK(resumed.displayed_frames == 4u);
    CHECK(near(resumed.ema_refresh_period_ms, 15.36, 0.001));
    hwsi_pacer_destroy(pacer);
}

void test_reset_clears_cancel_request() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }
    hwsi_pacer_cancel_wait(pacer);
    hwsi_pacer_reset(pacer);
    std::uint64_t slept_ns = 1u;
    CHECK(hwsi_pacer_wait_before_input(pacer, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0u);
    hwsi_pacer_destroy(pacer);
}

bool cancel_then_clear_wakes_waiter(HwsiPacer *pacer) {
    std::atomic<int> phase{0};
    HwsiResult wait_result = HWSI_OK;
    const std::uint64_t begin_ns = hwsi_now_ns();
    std::thread waiter([&] {
        phase.store(1, std::memory_order_release);
        wait_result = hwsi_pacer_wait_before_input(pacer, nullptr);
        phase.store(2, std::memory_order_release);
    });
    while (phase.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    hwsi_pacer_cancel_wait(pacer);
    hwsi_pacer_clear_cancel(pacer);
    waiter.join();
    const double elapsed_ms = static_cast<double>(hwsi_now_ns() - begin_ns) / kNsPerMs;
    return wait_result == HWSI_ERROR_CANCELLED && elapsed_ms < 700.0 && phase.load() == 2;
}

void test_concurrent_cancel_clear_is_not_swallowed() {
    HwsiPacerConfig cfg = default_config();
    cfg.max_delay_ms = 2000.0;
    cfg.max_step_up_ms = 2000.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }
    observe_block_ms(pacer, 16000.0);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) >= ms_to_ns(500.0));
    for (int attempt = 0; attempt < 3; ++attempt) {
        CHECK(cancel_then_clear_wakes_waiter(pacer));
        hwsi_pacer_clear_cancel(pacer);
    }
    hwsi_pacer_destroy(pacer);
}

void test_interrupt_active_wait(bool reconfigure) {
    auto cfg = default_config();
    cfg.target_fps = 1.0;
    cfg.display_hz = 60.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (!pacer) {
        return;
    }
    CHECK(hwsi_pacer_wait_before_input(pacer, nullptr) == HWSI_OK);
    HwsiResult result = HWSI_OK;
    std::uint64_t slept_ns = 0;
    const auto start = hwsi_now_ns();
    std::thread waiter([&] { result = hwsi_pacer_wait_before_input(pacer, &slept_ns); });
    // The second wait consumes the first cadence step under the pacer lock.
    // Seeing it in telemetry proves the waiter has released that lock.
    HwsiPacerTelemetry telemetry{};
    while (read_telemetry(pacer, telemetry) && telemetry.last_quantized_vblanks == 0 &&
           hwsi_now_ns() - start < ms_to_ns(500)) {
        std::this_thread::yield();
    }
    CHECK(telemetry.last_quantized_vblanks == 60);
    if (reconfigure) {
        // Keep the explicit cap. A mode change must discard its old anchor.
        cfg.mode = HWSI_PACER_MODE_OFF;
        CHECK(hwsi_pacer_reconfigure(pacer, &cfg) == HWSI_OK);
    } else {
        hwsi_pacer_reset(pacer);
    }
    waiter.join();
    CHECK(result == HWSI_ERROR_CANCELLED);
    CHECK(hwsi_now_ns() - start < ms_to_ns(750));
    CHECK(slept_ns < ms_to_ns(750));
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(telemetry.mode == cfg.mode);
    CHECK(telemetry.current_delay_ns == 0);
    CHECK(telemetry.last_slept_ns == 0);
    CHECK(telemetry.last_wake_overshoot_ns == 0);
    CHECK(telemetry.last_quantized_vblanks == 0);
    CHECK(hwsi_pacer_wait_before_input(pacer, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0);
    hwsi_pacer_destroy(pacer);
}

void test_absurd_millisecond_config_is_rejected() {
    HwsiPacerConfig cfg = default_config();
    cfg.max_delay_ms = 1.0e9 + 1.0;
    HwsiPacer *pacer = nullptr;
    CHECK(hwsi_pacer_create(&cfg, &pacer) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(pacer == nullptr);

    cfg.max_delay_ms = 1.0e9;
    pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }
    HwsiPacerConfig huge_refresh = cfg;
    huge_refresh.min_refresh_ms = 1.0e9 + 10.0;
    huge_refresh.max_refresh_ms = 1.0e9 + 10.0;
    CHECK(hwsi_pacer_reconfigure(pacer, &huge_refresh) == HWSI_ERROR_INVALID_ARGUMENT);

    HwsiPacerConfig bad_target = cfg;
    bad_target.target_fps = std::numeric_limits<double>::quiet_NaN();
    CHECK(hwsi_pacer_reconfigure(pacer, &bad_target) == HWSI_ERROR_INVALID_ARGUMENT);
    HwsiPacerConfig bad_display = cfg;
    bad_display.display_hz = -1.0;
    CHECK(hwsi_pacer_reconfigure(pacer, &bad_display) == HWSI_ERROR_INVALID_ARGUMENT);
    HwsiPacerConfig bad_interval = cfg;
    bad_interval.min_frame_interval_ms = 1.0e9 + 1.0;
    CHECK(hwsi_pacer_reconfigure(pacer, &bad_interval) == HWSI_ERROR_INVALID_ARGUMENT);
    hwsi_pacer_destroy(pacer);
}

void test_non_fifo_zeroes_vsync_delay_and_deadline_wait() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }
    observe_block_ms(pacer, 14.7);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) == ms_to_ns(1.5));
    observe_block_ms(pacer, 14.7, false);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) == 0u);
    hwsi_pacer_destroy(pacer);

    CHECK(hwsi_now_ns() > 0u);
    CHECK(hwsi_result_string(HWSI_OK) != nullptr);
    const std::uint64_t deadline = hwsi_now_ns() + ms_to_ns(1.0);
    const std::uint64_t wake = hwsi_sleep_until_ns(deadline);
    CHECK(wake + ms_to_ns(0.2) >= deadline);
}

void test_default_config_write_bounds() {
    struct {
        PacerConfigV1Layout cfg;
        unsigned char trailing[sizeof(HwsiPacerConfig) - kConfigV1MinSize];
    } buf{};
    std::fill_n(buf.trailing, sizeof(buf.trailing), kExtensionSentinelByte);
    (hwsi_pacer_default_config)(reinterpret_cast<HwsiPacerConfig *>(&buf.cfg));
    CHECK(buf.cfg.struct_size == kConfigV1MinSize);
    CHECK(buf.cfg.max_refresh_ms == 34.0);
    for (auto byte : buf.trailing) {
        CHECK(byte == kExtensionSentinelByte);
    }

    ExtendedPacerConfig extended{};
    fill_sentinel(extended.trailing);
    auto &cfg = extended.base;
    cfg.target_fps = 60.0;
    hwsi_pacer_default_config_sized(&cfg, kConfigV1MinSize - 1u);
    CHECK(cfg.struct_size == 0u);
    CHECK(cfg.max_refresh_ms == 0.0);
    hwsi_pacer_default_config_sized(&cfg, kConfigV1MinSize);
    CHECK(cfg.struct_size == kConfigV1MinSize);
    CHECK(cfg.max_refresh_ms == 34.0);
    CHECK(cfg.target_fps == 60.0);
    hwsi_pacer_default_config_sized(&cfg, sizeof(cfg));
    CHECK(cfg.struct_size == sizeof(cfg));
    CHECK(cfg.target_fps == 0.0);
    cfg.min_frame_interval_ms = 5.0;
    hwsi_pacer_default_config_sized(&cfg, sizeof(extended));
    CHECK(cfg.struct_size == sizeof(cfg));
    CHECK(cfg.min_frame_interval_ms == 0.0);
    CHECK(sentinel_intact(extended.trailing));
}

void test_v1_sized_h2_structs_are_backward_compatible() {
    HwsiPacerConfig cfg = default_config();
    cfg.struct_size = kConfigV1MinSize;
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = std::numeric_limits<double>::quiet_NaN();
    cfg.display_hz = std::numeric_limits<double>::infinity();
    cfg.min_frame_interval_ms = -1.0;

    HwsiPacer *pacer = nullptr;
    CHECK(hwsi_pacer_create(&cfg, &pacer) == HWSI_OK);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    feedback.struct_size = kFeedbackV1MinSize;
    feedback.cpu_build_ns = ms_to_ns(4.0);
    feedback.pipeline_compile_ns = ms_to_ns(20.0);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);

    HwsiPacerTelemetry full_telemetry{};
    CHECK(read_telemetry(pacer, full_telemetry));
    CHECK(near(full_telemetry.ema_cpu_build_ms, 4.0, 0.0001));
    CHECK(full_telemetry.compile_stall_frames == 0u);
    CHECK(full_telemetry.total_pipeline_compile_ns == 0u);

    HwsiPacerTelemetry prefix_telemetry{};
    prefix_telemetry.struct_size = kTelemetryV1MinSize;
    prefix_telemetry.compile_stall_frames = 111u;
    prefix_telemetry.total_pipeline_compile_ns = 222u;
    prefix_telemetry.last_quantized_vblanks = 33u;
    prefix_telemetry._reserved_pad = 44u;
    CHECK(hwsi_pacer_get_telemetry(pacer, &prefix_telemetry) == HWSI_OK);
    CHECK(prefix_telemetry.struct_size == kTelemetryV1MinSize);
    CHECK(prefix_telemetry.mode == HWSI_PACER_MODE_OFF);
    CHECK(prefix_telemetry.observed_frames == 1u);
    CHECK(prefix_telemetry.compile_stall_frames == 111u);
    CHECK(prefix_telemetry.total_pipeline_compile_ns == 222u);
    CHECK(prefix_telemetry.last_quantized_vblanks == 33u);
    CHECK(prefix_telemetry._reserved_pad == 44u);

    std::uint64_t slept_ns = 1u;
    CHECK(hwsi_pacer_wait_before_input(pacer, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0u);
    hwsi_pacer_destroy(pacer);
}

void test_auto_refresh_jitter_preserves_cadence() {
    auto cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = 60.0;
    cfg.display_hz = 0.0;
    auto *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (!pacer) {
        return;
    }
    std::uint64_t presented_ns = 1;
    observe_presented(pacer, presented_ns, false);
    std::uint64_t total = 0;
    HwsiPacerTelemetry telemetry{};
    for (int i = 0; i < 60000; ++i) {
        presented_ns += i % 2 == 0 ? 6'943'444u : 6'945'444u;
        observe_presented(pacer, presented_ns, false);
        CHECK(read_telemetry(pacer, telemetry));
        total += telemetry.last_quantized_vblanks;
    }
    CHECK(total >= 143998u && total <= 144002u);
    hwsi_pacer_destroy(pacer);
}

void test_wait_only_cadence_preview() {
    auto cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = 60.0;
    cfg.display_hz = 144.0;
    auto *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (!pacer) {
        return;
    }
    HwsiPacerTelemetry telemetry{};
    std::uint64_t slept = 1;
    auto earliest = hwsi_now_ns();
    CHECK(hwsi_pacer_wait_before_input(pacer, &slept) == HWSI_OK);
    auto latest = hwsi_now_ns();
    CHECK(slept == 0u);
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(telemetry.last_quantized_vblanks == 0u);

    // Bound the absolute preview deadline by the timestamps bracketing the anchor.
    for (auto count : {2u, 2u, 3u, 2u, 3u}) {
        const auto interval = ms_to_ns(count * 1000.0 / cfg.display_hz);
        earliest += interval;
        latest += interval;
        for (int i = 0; i < 2; ++i) {
            const auto before = hwsi_now_ns();
            const auto delay = hwsi_pacer_recommended_delay_ns(pacer);
            const auto after = hwsi_now_ns();
            CHECK(before + delay <= std::max(before, latest));
            CHECK(after + delay >= earliest);
        }
        CHECK(hwsi_pacer_wait_before_input(pacer, &slept) == HWSI_OK);
        CHECK(hwsi_now_ns() >= earliest);
        CHECK(read_telemetry(pacer, telemetry));
        CHECK(telemetry.last_quantized_vblanks == count);
    }
    hwsi_pacer_destroy(pacer);
}

void test_non_fifo_compile_stall_clears_delay() {
    auto *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (!pacer) {
        return;
    }
    observe_block_ms(pacer, 10.0);
    CHECK(hwsi_pacer_recommended_delay_ns(pacer) > 0u);
    auto feedback = make_feedback();
    feedback.is_fifo = false;
    feedback.pipeline_compile_ns = ms_to_ns(10.0);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(telemetry.compile_stall_frames == 1u);
    CHECK(telemetry.current_delay_ns == 0u);
    hwsi_pacer_destroy(pacer);
}

void test_bresenham_quantizer_60_at_144_is_exact() {
    HwsiPacerConfig cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = 60.0;
    cfg.display_hz = 144.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    constexpr std::uint32_t expected_pattern[] = {2u, 2u, 3u, 2u, 3u};
    constexpr int frames = 60000;
    bool sequence_ok = true;
    std::uint64_t total_vblanks = 0u;
    for (int frame = 0; frame < frames; ++frame) {
        HwsiFrameFeedback feedback = make_feedback();
        feedback.frame_id = static_cast<std::uint64_t>(frame);
        if (hwsi_pacer_observe_frame(pacer, &feedback) != HWSI_OK) {
            sequence_ok = false;
        }
        HwsiPacerTelemetry telemetry{};
        if (!read_telemetry(pacer, telemetry)) {
            sequence_ok = false;
        }
        if (telemetry.last_quantized_vblanks != expected_pattern[frame % 5]) {
            sequence_ok = false;
        }
        total_vblanks += telemetry.last_quantized_vblanks;
    }

    CHECK(sequence_ok);
    CHECK(total_vblanks == 144000u);
    hwsi_pacer_destroy(pacer);
}

void test_bresenham_quantizer_5994_at_60_has_sub_vblank_drift() {
    HwsiPacerConfig cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = 59.94;
    cfg.display_hz = 60.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    constexpr int frames = 60000;
    std::uint64_t total_vblanks = 0u;
    bool observations_ok = true;
    for (int frame = 0; frame < frames; ++frame) {
        HwsiFrameFeedback feedback = make_feedback();
        feedback.frame_id = static_cast<std::uint64_t>(frame);
        if (hwsi_pacer_observe_frame(pacer, &feedback) != HWSI_OK) {
            observations_ok = false;
        }
        HwsiPacerTelemetry telemetry{};
        if (!read_telemetry(pacer, telemetry)) {
            observations_ok = false;
        }
        total_vblanks += telemetry.last_quantized_vblanks;
    }

    const long double ideal_vblanks =
        static_cast<long double>(frames) * 60.0L / 59.94L;
    const long double drift =
        std::fabs(static_cast<long double>(total_vblanks) - ideal_vblanks);
    CHECK(observations_ok);
    CHECK(total_vblanks == 60060u);
    CHECK(drift < 1.0L);
    hwsi_pacer_destroy(pacer);
}

void test_cadence_reset_and_reconfigure_restart_quantizer() {
    HwsiPacerConfig cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = 60.0;
    cfg.display_hz = 144.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    hwsi_pacer_reset(pacer);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(telemetry.last_quantized_vblanks == 2u);

    HwsiPacerConfig low_latency_cfg = cfg;
    low_latency_cfg.mode = HWSI_PACER_MODE_LOW_LATENCY_EMA;
    CHECK(hwsi_pacer_reconfigure(pacer, &low_latency_cfg) == HWSI_OK);
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(telemetry.last_quantized_vblanks == 2u);
    hwsi_pacer_destroy(pacer);
}

void test_unstable_vrr_bypasses_fixed_quantization() {
    HwsiPacerConfig cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.target_fps = 60.0;
    cfg.display_hz = 0.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    std::uint64_t presented_ns = 1'000'000'000u;
    HwsiFrameFeedback feedback = make_feedback();
    feedback.presented_time_ns = presented_ns;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    for (int frame = 0; frame < 80; ++frame) {
        presented_ns += ms_to_ns(frame % 2 == 0 ? 10.0 : 20.0);
        feedback.presented_time_ns = presented_ns;
        CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);
    }

    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(telemetry.ema_refresh_period_ms > 0.0);
    CHECK(1000.0 / telemetry.ema_refresh_period_ms > cfg.target_fps);
    CHECK(telemetry.last_quantized_vblanks == 0u);
    hwsi_pacer_destroy(pacer);
}

void test_min_frame_interval_cap_composes_and_clamps_burst() {
    HwsiPacerConfig composed_cfg = default_config();
    composed_cfg.mode = HWSI_PACER_MODE_OFF;
    composed_cfg.target_fps = 60.0;
    composed_cfg.min_frame_interval_ms = 30.0;
    HwsiPacer *composed = create_pacer_or_null(composed_cfg);
    CHECK(composed != nullptr);
    if (composed == nullptr) {
        return;
    }
    std::uint64_t slept_ns = 1u;
    CHECK(hwsi_pacer_wait_before_input(composed, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0u);
    const std::uint64_t composed_delay_ns = hwsi_pacer_recommended_delay_ns(composed);
    CHECK(composed_delay_ns >= ms_to_ns(25.0));
    CHECK(composed_delay_ns <= ms_to_ns(30.0));
    hwsi_pacer_destroy(composed);

    HwsiPacerConfig burst_cfg = default_config();
    burst_cfg.mode = HWSI_PACER_MODE_OFF;
    burst_cfg.min_frame_interval_ms = 5.0;
    HwsiPacer *burst = create_pacer_or_null(burst_cfg);
    CHECK(burst != nullptr);
    if (burst == nullptr) {
        return;
    }
    CHECK(hwsi_pacer_wait_before_input(burst, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0u);
    (void)hwsi_sleep_until_ns(hwsi_now_ns() + ms_to_ns(12.0));
    slept_ns = 1u;
    CHECK(hwsi_pacer_wait_before_input(burst, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0u);
    CHECK(hwsi_pacer_recommended_delay_ns(burst) >= ms_to_ns(3.0));
    hwsi_pacer_destroy(burst);
}

void test_precision_tail_wait_is_bounded_and_accurate() {
    HwsiPacerConfig cfg = default_config();
    cfg.mode = HWSI_PACER_MODE_OFF;
    cfg.min_frame_interval_ms = 2.0;
    HwsiPacer *pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    std::uint64_t slept_ns = 0u;
    CHECK(hwsi_pacer_wait_before_input(pacer, &slept_ns) == HWSI_OK);
    CHECK(slept_ns == 0u);
    CHECK(hwsi_pacer_wait_before_input(pacer, &slept_ns) == HWSI_OK);

    HwsiPacerTelemetry telemetry{};
    CHECK(read_telemetry(pacer, telemetry));
    CHECK(slept_ns >= ms_to_ns(1.0));
    CHECK(slept_ns <= ms_to_ns(20.0));
    CHECK(telemetry.last_slept_ns == slept_ns);
    CHECK(telemetry.last_wake_overshoot_ns <= ms_to_ns(5.0));
    hwsi_pacer_destroy(pacer);
}

void test_pipeline_compile_stall_outlier_immunity() {
    HwsiPacer *pacer = create_pacer_or_null(default_config());
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    std::uint64_t presented_ns = 1'000'000'000u;
    HwsiFrameFeedback feedback = make_feedback();
    feedback.acquire_wait_ns = ms_to_ns(14.7);
    feedback.submit_block_ns = 0u;
    feedback.cpu_build_ns = ms_to_ns(2.0);
    feedback.presented_time_ns = presented_ns;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);

    presented_ns += ms_to_ns(16.7);
    feedback.presented_time_ns = presented_ns;
    CHECK(hwsi_pacer_observe_frame(pacer, &feedback) == HWSI_OK);

    HwsiPacerTelemetry before{};
    CHECK(read_telemetry(pacer, before));
    CHECK(near(before.ema_block_wait_ms, 14.7, 0.0001));
    CHECK(near(before.ema_cpu_build_ms, 2.0, 0.0001));
    CHECK(near(before.ema_refresh_period_ms, 16.7, 0.0001));
    CHECK(before.current_delay_ns == ms_to_ns(3.0));

    HwsiFrameFeedback compile_frame = feedback;
    compile_frame.acquire_wait_ns = 0u;
    compile_frame.submit_block_ns = 0u;
    compile_frame.cpu_build_ns = ms_to_ns(20.0);
    compile_frame.pipeline_compile_ns = ms_to_ns(10.0);
    compile_frame.presented_time_ns = presented_ns + ms_to_ns(40.0);
    CHECK(hwsi_pacer_observe_frame(pacer, &compile_frame) == HWSI_OK);

    HwsiPacerTelemetry stalled{};
    CHECK(read_telemetry(pacer, stalled));
    CHECK(stalled.compile_stall_frames == 1u);
    CHECK(stalled.total_pipeline_compile_ns == ms_to_ns(10.0));
    CHECK(near(stalled.ema_block_wait_ms, before.ema_block_wait_ms, 0.0001));
    CHECK(near(stalled.ema_cpu_build_ms, before.ema_cpu_build_ms, 0.0001));
    CHECK(near(stalled.ema_refresh_period_ms, before.ema_refresh_period_ms, 0.0001));
    CHECK(stalled.current_delay_ns == before.current_delay_ns);
    CHECK(stalled.backoff_events == 0u);

    HwsiFrameFeedback small_compile = feedback;
    small_compile.cpu_build_ns = ms_to_ns(4.0);
    small_compile.pipeline_compile_ns = ms_to_ns(1.0);
    small_compile.presented_time_ns = compile_frame.presented_time_ns + ms_to_ns(16.7);
    CHECK(hwsi_pacer_observe_frame(pacer, &small_compile) == HWSI_OK);

    HwsiPacerTelemetry resumed{};
    CHECK(read_telemetry(pacer, resumed));
    CHECK(resumed.compile_stall_frames == 1u);
    CHECK(resumed.total_pipeline_compile_ns == ms_to_ns(11.0));
    CHECK(near(resumed.ema_cpu_build_ms, 2.4, 0.0001));
    hwsi_pacer_destroy(pacer);
}

} // namespace

int main() {
    test_qos_roles();
    test_default_config_write_bounds();
    test_auto_refresh_jitter_preserves_cadence();
    test_wait_only_cadence_preview();
    test_non_fifo_compile_stall_clears_delay();
    test_abi_rejects_null_and_undersized_structs();
    test_extended_structs_are_abi_compatible();
    test_default_config_and_struct_size_validation();
    test_vsync_jit_convergence();
    test_low_guard_backoff();
    test_cancel_and_clear_cancel();
    test_low_latency_ema();
    test_dropped_presented_time_isolation();
    test_zero_presented_time_is_not_a_displayed_frame();
    test_post_drop_gap_does_not_corrupt_refresh_ema();
    test_reset_clears_cancel_request();
    test_concurrent_cancel_clear_is_not_swallowed();
    test_interrupt_active_wait(false);
    test_interrupt_active_wait(true);
    test_absurd_millisecond_config_is_rejected();
    test_non_fifo_zeroes_vsync_delay_and_deadline_wait();
    test_v1_sized_h2_structs_are_backward_compatible();
    test_bresenham_quantizer_60_at_144_is_exact();
    test_bresenham_quantizer_5994_at_60_has_sub_vblank_drift();
    test_cadence_reset_and_reconfigure_restart_quantizer();
    test_unstable_vrr_bypasses_fixed_quantization();
    test_min_frame_interval_cap_composes_and_clamps_burst();
    test_precision_tail_wait_is_bounded_and_accurate();
    test_pipeline_compile_stall_outlier_immunity();

    if (g_failures != 0) {
        std::cerr << g_failures << " pacer test failure(s)\n";
        return 1;
    }
    std::cout << "test_pacer: all tests passed\n";
    return 0;
}
