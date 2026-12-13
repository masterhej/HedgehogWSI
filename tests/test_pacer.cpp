#include "hedgehogwsi/hwsi_pacer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <thread>

namespace {

constexpr double kNsPerMs = 1'000'000.0;
int g_failures = 0;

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

    HwsiPacer *pacer = nullptr;
    HwsiPacerConfig bad_cfg = cfg;
    bad_cfg.struct_size -= 1u;
    CHECK(hwsi_pacer_create(&bad_cfg, &pacer) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(pacer == nullptr);
    CHECK(hwsi_pacer_create(&cfg, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);

    pacer = create_pacer_or_null(cfg);
    CHECK(pacer != nullptr);
    if (pacer == nullptr) {
        return;
    }

    HwsiFrameFeedback feedback = make_feedback();
    feedback.struct_size -= 1u;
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
    CHECK(elapsed_ms < 100.0);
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

} // namespace

int main() {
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
    test_absurd_millisecond_config_is_rejected();
    test_non_fifo_zeroes_vsync_delay_and_deadline_wait();

    if (g_failures != 0) {
        std::cerr << g_failures << " pacer test failure(s)\n";
        return 1;
    }
    std::cout << "test_pacer: all tests passed\n";
    return 0;
}
