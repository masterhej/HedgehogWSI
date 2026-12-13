#include "hedgehogwsi/hwsi_pacer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <new>

namespace {

constexpr double kNsPerMs = 1'000'000.0;
constexpr double kEmaAlpha = 0.2;
constexpr double kLowLatencySafetyMarginMs = 0.15;
constexpr double kLowGuardBackoffGain = 1.5;
constexpr double kIncreaseProportionalGain = 0.25;
constexpr double kMaxConfigMs = 1.0e9;
constexpr std::uint64_t kMaxWaitNs = static_cast<std::uint64_t>(INT64_MAX / 2);

double ns_to_ms(std::uint64_t ns) {
    return static_cast<double>(ns) / kNsPerMs;
}

std::uint64_t ms_to_ns(double ms) {
    if (!(ms > 0.0) || !std::isfinite(ms)) {
        return 0u;
    }
    const double scaled = ms * kNsPerMs;
    if (!(scaled < static_cast<double>(kMaxWaitNs))) {
        return kMaxWaitNs;
    }
    const auto rounded = static_cast<std::uint64_t>(std::llround(scaled));
    if (rounded > kMaxWaitNs) {
        return kMaxWaitNs;
    }
    return rounded;
}

std::chrono::nanoseconds bounded_ns(std::uint64_t delay_ns) {
    if (delay_ns > kMaxWaitNs) {
        delay_ns = kMaxWaitNs;
    }
    return std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(delay_ns));
}

double update_ema(double current, double sample, bool &initialized) {
    if (!initialized) {
        initialized = true;
        return sample;
    }
    return current + kEmaAlpha * (sample - current);
}

bool finite_nonnegative(double value) {
    return std::isfinite(value) && value >= 0.0;
}

bool bounded_ms(double value) {
    return finite_nonnegative(value) && value <= kMaxConfigMs;
}

bool valid_mode(HwsiPacerMode mode) {
    return mode == HWSI_PACER_MODE_OFF ||
           mode == HWSI_PACER_MODE_VSYNC_JIT ||
           mode == HWSI_PACER_MODE_LOW_LATENCY_EMA;
}

bool valid_config_numbers(const HwsiPacerConfig &cfg) {
    return bounded_ms(cfg.target_block_wait_ms) &&
           bounded_ms(cfg.increase_threshold_ms) &&
           bounded_ms(cfg.low_guard_ms) &&
           bounded_ms(cfg.max_step_up_ms) &&
           bounded_ms(cfg.max_delay_ms) &&
           bounded_ms(cfg.min_refresh_ms) &&
           bounded_ms(cfg.max_refresh_ms) &&
           cfg.min_refresh_ms <= cfg.max_refresh_ms;
}

bool valid_config(const HwsiPacerConfig *cfg) {
    if (cfg == nullptr || cfg->struct_size != sizeof(HwsiPacerConfig)) {
        return false;
    }
    return valid_mode(cfg->mode) && valid_config_numbers(*cfg);
}

std::uint64_t saturating_add_u64(std::uint64_t a, std::uint64_t b) {
    if (UINT64_MAX - a < b) {
        return UINT64_MAX;
    }
    return a + b;
}

} // namespace

struct HwsiPacer {
    explicit HwsiPacer(const HwsiPacerConfig &config) : cfg(config) {}

    void update_emas_locked(const HwsiFrameFeedback &feedback) {
        const double block_ms =
            std::max(ns_to_ms(feedback.acquire_wait_ns), ns_to_ms(feedback.submit_block_ns));
        ema_block_wait_ms = update_ema(ema_block_wait_ms, block_ms, ema_block_initialized);
        ema_gpu_ms = update_ema(ema_gpu_ms, ns_to_ms(feedback.gpu_exec_ns), ema_gpu_initialized);
        ema_cpu_build_ms =
            update_ema(ema_cpu_build_ms, ns_to_ms(feedback.cpu_build_ns), ema_cpu_initialized);
    }

    void observe_presented_locked(const HwsiFrameFeedback &feedback) {
        if (feedback.present_dropped) {
            ++dropped_frames;
            has_prev_presented = false;
            return;
        }
        if (feedback.presented_time_ns == 0u) {
            has_prev_presented = false;
            return;
        }

        ++displayed_frames;
        if (has_prev_presented && feedback.presented_time_ns > prev_presented_ns) {
            const double delta_ms = ns_to_ms(feedback.presented_time_ns - prev_presented_ns);
            if (delta_ms >= cfg.min_refresh_ms && delta_ms <= cfg.max_refresh_ms) {
                ema_refresh_period_ms =
                    update_ema(ema_refresh_period_ms, delta_ms, ema_refresh_initialized);
            }
        }
        if (!has_prev_presented || feedback.presented_time_ns > prev_presented_ns) {
            prev_presented_ns = feedback.presented_time_ns;
            has_prev_presented = true;
        }
    }

    bool cancel_is_active(std::uint64_t start_epoch) const {
        return cancel_requested || cancel_epoch_ != start_epoch;
    }

    void record_wait_timing(bool did_wait,
                            std::uint64_t start_ns,
                            std::uint64_t deadline_ns,
                            std::uint64_t end_ns) {
        last_slept_ns = 0u;
        last_wake_overshoot_ns = 0u;
        if (did_wait && end_ns >= start_ns) {
            last_slept_ns = end_ns - start_ns;
        }
        if (did_wait && end_ns > deadline_ns) {
            last_wake_overshoot_ns = end_ns - deadline_ns;
        }
    }

    void servo_vsync_jit_locked(double observed_block_ms, bool is_fifo) {
        if (!is_fifo) {
            delay_ms = 0.0;
            return;
        }

        if (observed_block_ms < cfg.low_guard_ms) {
            const double backoff_ms = (cfg.low_guard_ms - observed_block_ms) * kLowGuardBackoffGain;
            delay_ms = std::max(0.0, delay_ms - backoff_ms);
            ++backoff_events;
        } else if (observed_block_ms > cfg.increase_threshold_ms) {
            const double proportional_ms =
                (observed_block_ms - cfg.target_block_wait_ms) * kIncreaseProportionalGain;
            const double step_ms = std::clamp(proportional_ms, 0.0, cfg.max_step_up_ms);
            delay_ms = std::min(cfg.max_delay_ms, delay_ms + step_ms);
        }
        delay_ms = std::clamp(delay_ms, 0.0, cfg.max_delay_ms);
    }

    void servo_low_latency_ema_locked() {
        const double desired_ms =
            (ema_gpu_ms - ema_cpu_build_ms) - kLowLatencySafetyMarginMs;
        delay_ms = std::clamp(desired_ms, 0.0, cfg.max_delay_ms);
    }

    void apply_feedback_locked(const HwsiFrameFeedback &feedback) {
        const double observed_block_ms =
            std::max(ns_to_ms(feedback.acquire_wait_ns), ns_to_ms(feedback.submit_block_ns));
        if (cfg.mode == HWSI_PACER_MODE_VSYNC_JIT) {
            servo_vsync_jit_locked(observed_block_ms, feedback.is_fifo);
        } else if (cfg.mode == HWSI_PACER_MODE_LOW_LATENCY_EMA) {
            servo_low_latency_ema_locked();
        } else {
            delay_ms = 0.0;
        }
    }

    void reset_locked() {
        delay_ms = 0.0;
        last_slept_ns = 0u;
        last_wake_overshoot_ns = 0u;
        ema_block_wait_ms = 0.0;
        ema_gpu_ms = 0.0;
        ema_cpu_build_ms = 0.0;
        ema_refresh_period_ms = 0.0;
        ema_block_initialized = false;
        ema_gpu_initialized = false;
        ema_cpu_initialized = false;
        ema_refresh_initialized = false;
        observed_frames = 0u;
        displayed_frames = 0u;
        dropped_frames = 0u;
        backoff_events = 0u;
        prev_presented_ns = 0u;
        has_prev_presented = false;
        cancel_requested = false;
    }

    mutable std::mutex mu;
    std::condition_variable cv;
    HwsiPacerConfig cfg{};
    double delay_ms = 0.0;
    std::uint64_t last_slept_ns = 0u;
    std::uint64_t last_wake_overshoot_ns = 0u;
    double ema_block_wait_ms = 0.0;
    double ema_gpu_ms = 0.0;
    double ema_cpu_build_ms = 0.0;
    double ema_refresh_period_ms = 0.0;
    std::uint64_t observed_frames = 0u;
    std::uint64_t displayed_frames = 0u;
    std::uint64_t dropped_frames = 0u;
    std::uint64_t backoff_events = 0u;
    std::uint64_t prev_presented_ns = 0u;
    std::uint64_t cancel_epoch_ = 0u;
    bool ema_block_initialized = false;
    bool ema_gpu_initialized = false;
    bool ema_cpu_initialized = false;
    bool ema_refresh_initialized = false;
    bool has_prev_presented = false;
    bool cancel_requested = false;
};

extern "C" {

void hwsi_pacer_default_config(HwsiPacerConfig *out_cfg) {
    if (out_cfg == nullptr) {
        return;
    }
    *out_cfg = HwsiPacerConfig{};
    out_cfg->struct_size = static_cast<std::uint32_t>(sizeof(HwsiPacerConfig));
    out_cfg->mode = HWSI_PACER_MODE_VSYNC_JIT;
    out_cfg->target_block_wait_ms = 2.0;
    out_cfg->increase_threshold_ms = 2.25;
    out_cfg->low_guard_ms = 1.20;
    out_cfg->max_step_up_ms = 1.50;
    out_cfg->max_delay_ms = 15.0;
    out_cfg->min_refresh_ms = 2.0;
    out_cfg->max_refresh_ms = 34.0;
}

HwsiResult hwsi_pacer_create(const HwsiPacerConfig *cfg, HwsiPacer **out_pacer) {
    if (out_pacer == nullptr) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    *out_pacer = nullptr;
    if (!valid_config(cfg)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    HwsiPacer *pacer = new (std::nothrow) HwsiPacer(*cfg);
    if (pacer == nullptr) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    }
    *out_pacer = pacer;
    return HWSI_OK;
}

void hwsi_pacer_destroy(HwsiPacer *pacer) {
    delete pacer;
}

void hwsi_pacer_reset(HwsiPacer *pacer) {
    if (pacer == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(pacer->mu);
    pacer->reset_locked();
}

HwsiResult hwsi_pacer_reconfigure(HwsiPacer *pacer, const HwsiPacerConfig *cfg) {
    if (pacer == nullptr || !valid_config(cfg)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    std::lock_guard<std::mutex> lock(pacer->mu);
    pacer->cfg = *cfg;
    pacer->delay_ms = std::clamp(pacer->delay_ms, 0.0, pacer->cfg.max_delay_ms);
    if (pacer->cfg.mode == HWSI_PACER_MODE_OFF) {
        pacer->delay_ms = 0.0;
    }
    return HWSI_OK;
}

HwsiResult hwsi_pacer_wait_before_input(HwsiPacer *pacer, std::uint64_t *out_slept_ns) {
    if (pacer == nullptr) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    const std::uint64_t start_ns = hwsi_now_ns();
    std::unique_lock<std::mutex> lock(pacer->mu);
    const std::uint64_t start_epoch = pacer->cancel_epoch_;
    const std::uint64_t delay_ns =
        pacer->cfg.mode == HWSI_PACER_MODE_OFF ? 0u : ms_to_ns(pacer->delay_ms);
    const std::uint64_t deadline_ns = saturating_add_u64(start_ns, delay_ns);

    const bool should_wait = delay_ns != 0u && !pacer->cancel_requested;
    if (should_wait) {
        const auto deadline = std::chrono::steady_clock::now() + bounded_ns(delay_ns);
        pacer->cv.wait_until(lock, deadline, [&] {
            return pacer->cancel_is_active(start_epoch);
        });
    }

    const std::uint64_t end_ns = hwsi_now_ns();
    pacer->record_wait_timing(should_wait, start_ns, deadline_ns, end_ns);
    if (out_slept_ns != nullptr) {
        *out_slept_ns = pacer->last_slept_ns;
    }
    return pacer->cancel_is_active(start_epoch) ? HWSI_ERROR_CANCELLED : HWSI_OK;
}

std::uint64_t hwsi_pacer_recommended_delay_ns(const HwsiPacer *pacer) {
    if (pacer == nullptr) {
        return 0u;
    }
    std::lock_guard<std::mutex> lock(pacer->mu);
    return pacer->cfg.mode == HWSI_PACER_MODE_OFF ? 0u : ms_to_ns(pacer->delay_ms);
}

void hwsi_pacer_cancel_wait(HwsiPacer *pacer) {
    if (pacer == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(pacer->mu);
        ++pacer->cancel_epoch_;
        pacer->cancel_requested = true;
    }
    pacer->cv.notify_all();
}

void hwsi_pacer_clear_cancel(HwsiPacer *pacer) {
    if (pacer == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(pacer->mu);
    pacer->cancel_requested = false;
}

HwsiResult hwsi_pacer_observe_frame(HwsiPacer *pacer, const HwsiFrameFeedback *feedback) {
    if (pacer == nullptr || feedback == nullptr ||
        feedback->struct_size != sizeof(HwsiFrameFeedback)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(pacer->mu);
    ++pacer->observed_frames;
    pacer->update_emas_locked(*feedback);
    pacer->observe_presented_locked(*feedback);
    pacer->apply_feedback_locked(*feedback);
    return HWSI_OK;
}

HwsiResult hwsi_pacer_get_telemetry(const HwsiPacer *pacer, HwsiPacerTelemetry *out_telemetry) {
    if (pacer == nullptr || out_telemetry == nullptr ||
        out_telemetry->struct_size != sizeof(HwsiPacerTelemetry)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(pacer->mu);
    out_telemetry->mode = pacer->cfg.mode;
    out_telemetry->current_delay_ns = ms_to_ns(pacer->delay_ms);
    out_telemetry->last_slept_ns = pacer->last_slept_ns;
    out_telemetry->last_wake_overshoot_ns = pacer->last_wake_overshoot_ns;
    out_telemetry->ema_block_wait_ms = pacer->ema_block_wait_ms;
    out_telemetry->ema_gpu_ms = pacer->ema_gpu_ms;
    out_telemetry->ema_cpu_build_ms = pacer->ema_cpu_build_ms;
    out_telemetry->ema_refresh_period_ms = pacer->ema_refresh_period_ms;
    out_telemetry->observed_frames = pacer->observed_frames;
    out_telemetry->displayed_frames = pacer->displayed_frames;
    out_telemetry->dropped_frames = pacer->dropped_frames;
    out_telemetry->backoff_events = pacer->backoff_events;
    return HWSI_OK;
}

} // extern "C"
