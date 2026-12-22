#define HWSI_PACER_NO_DEFAULT_CONFIG_MACRO
#include "hedgehogwsi/hwsi_pacer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>

namespace {

constexpr double kNsPerMs = 1'000'000.0;
constexpr double kEmaAlpha = 0.2;
constexpr double kLowLatencySafetyMarginMs = 0.15;
constexpr double kLowGuardBackoffGain = 1.5;
constexpr double kIncreaseProportionalGain = 0.25;
constexpr double kMaxConfigMs = 1.0e9;
constexpr double kDefaultFrameBudgetMs = 16.6667;
constexpr std::uint64_t kMaxWaitNs = static_cast<std::uint64_t>(INT64_MAX / 2);
constexpr std::uint64_t kPrecisionTailNs = 500'000u;

struct HwsiPacerConfigV1 {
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

struct HwsiFrameFeedbackV1 {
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

struct HwsiPacerTelemetryV1 {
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

static_assert(sizeof(HwsiPacerConfigV1) <= sizeof(HwsiPacerConfig),
              "HwsiPacerConfigV1 must fit within HwsiPacerConfig");
static_assert(sizeof(HwsiFrameFeedbackV1) <= sizeof(HwsiFrameFeedback),
              "HwsiFrameFeedbackV1 must fit within HwsiFrameFeedback");
static_assert(sizeof(HwsiPacerTelemetryV1) <= sizeof(HwsiPacerTelemetry),
              "HwsiPacerTelemetryV1 must fit within HwsiPacerTelemetry");

constexpr bool kIs64Bit = sizeof(void *) == 8u;
static_assert(!kIs64Bit || sizeof(HwsiPacerConfigV1) == 64u,
              "HwsiPacerConfigV1 must include its exact 64-bit v1 tail padding");
static_assert(!kIs64Bit || sizeof(HwsiFrameFeedbackV1) == 64u,
              "HwsiFrameFeedbackV1 must include its exact 64-bit v1 tail padding");
static_assert(!kIs64Bit || sizeof(HwsiPacerTelemetryV1) == 96u,
              "HwsiPacerTelemetryV1 must include its exact 64-bit v1 tail padding");
static_assert(!kIs64Bit || sizeof(HwsiPacerConfig) == 88u,
              "HwsiPacerConfig v2 must append three doubles to exact v1");
static_assert(!kIs64Bit || sizeof(HwsiFrameFeedback) == 72u,
              "HwsiFrameFeedback v2 must append one uint64 to exact v1");
static_assert(!kIs64Bit || sizeof(HwsiPacerTelemetry) == 120u,
              "HwsiPacerTelemetry v2 must append 24 bytes to exact v1");

static_assert(offsetof(HwsiPacerConfigV1, mode) == offsetof(HwsiPacerConfig, mode),
              "HwsiPacerConfig v1 mode offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, target_block_wait_ms) ==
                  offsetof(HwsiPacerConfig, target_block_wait_ms),
              "HwsiPacerConfig v1 target_block_wait_ms offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, increase_threshold_ms) ==
                  offsetof(HwsiPacerConfig, increase_threshold_ms),
              "HwsiPacerConfig v1 increase_threshold_ms offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, low_guard_ms) ==
                  offsetof(HwsiPacerConfig, low_guard_ms),
              "HwsiPacerConfig v1 low_guard_ms offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, max_step_up_ms) ==
                  offsetof(HwsiPacerConfig, max_step_up_ms),
              "HwsiPacerConfig v1 max_step_up_ms offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, max_delay_ms) ==
                  offsetof(HwsiPacerConfig, max_delay_ms),
              "HwsiPacerConfig v1 max_delay_ms offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, min_refresh_ms) ==
                  offsetof(HwsiPacerConfig, min_refresh_ms),
              "HwsiPacerConfig v1 min_refresh_ms offset mismatch");
static_assert(offsetof(HwsiPacerConfigV1, max_refresh_ms) ==
                  offsetof(HwsiPacerConfig, max_refresh_ms),
              "HwsiPacerConfig v1 max_refresh_ms offset mismatch");

static_assert(offsetof(HwsiFrameFeedbackV1, frame_id) ==
                  offsetof(HwsiFrameFeedback, frame_id),
              "HwsiFrameFeedback v1 frame_id offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, acquire_wait_ns) ==
                  offsetof(HwsiFrameFeedback, acquire_wait_ns),
              "HwsiFrameFeedback v1 acquire_wait_ns offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, submit_block_ns) ==
                  offsetof(HwsiFrameFeedback, submit_block_ns),
              "HwsiFrameFeedback v1 submit_block_ns offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, cpu_build_ns) ==
                  offsetof(HwsiFrameFeedback, cpu_build_ns),
              "HwsiFrameFeedback v1 cpu_build_ns offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, gpu_exec_ns) ==
                  offsetof(HwsiFrameFeedback, gpu_exec_ns),
              "HwsiFrameFeedback v1 gpu_exec_ns offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, presented_time_ns) ==
                  offsetof(HwsiFrameFeedback, presented_time_ns),
              "HwsiFrameFeedback v1 presented_time_ns offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, present_dropped) ==
                  offsetof(HwsiFrameFeedback, present_dropped),
              "HwsiFrameFeedback v1 present_dropped offset mismatch");
static_assert(offsetof(HwsiFrameFeedbackV1, is_fifo) ==
                  offsetof(HwsiFrameFeedback, is_fifo),
              "HwsiFrameFeedback v1 is_fifo offset mismatch");

static_assert(offsetof(HwsiPacerTelemetryV1, mode) ==
                  offsetof(HwsiPacerTelemetry, mode),
              "HwsiPacerTelemetry v1 mode offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, current_delay_ns) ==
                  offsetof(HwsiPacerTelemetry, current_delay_ns),
              "HwsiPacerTelemetry v1 current_delay_ns offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, last_slept_ns) ==
                  offsetof(HwsiPacerTelemetry, last_slept_ns),
              "HwsiPacerTelemetry v1 last_slept_ns offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, last_wake_overshoot_ns) ==
                  offsetof(HwsiPacerTelemetry, last_wake_overshoot_ns),
              "HwsiPacerTelemetry v1 last_wake_overshoot_ns offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, ema_block_wait_ms) ==
                  offsetof(HwsiPacerTelemetry, ema_block_wait_ms),
              "HwsiPacerTelemetry v1 ema_block_wait_ms offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, ema_gpu_ms) ==
                  offsetof(HwsiPacerTelemetry, ema_gpu_ms),
              "HwsiPacerTelemetry v1 ema_gpu_ms offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, ema_cpu_build_ms) ==
                  offsetof(HwsiPacerTelemetry, ema_cpu_build_ms),
              "HwsiPacerTelemetry v1 ema_cpu_build_ms offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, ema_refresh_period_ms) ==
                  offsetof(HwsiPacerTelemetry, ema_refresh_period_ms),
              "HwsiPacerTelemetry v1 ema_refresh_period_ms offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, observed_frames) ==
                  offsetof(HwsiPacerTelemetry, observed_frames),
              "HwsiPacerTelemetry v1 observed_frames offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, displayed_frames) ==
                  offsetof(HwsiPacerTelemetry, displayed_frames),
              "HwsiPacerTelemetry v1 displayed_frames offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, dropped_frames) ==
                  offsetof(HwsiPacerTelemetry, dropped_frames),
              "HwsiPacerTelemetry v1 dropped_frames offset mismatch");
static_assert(offsetof(HwsiPacerTelemetryV1, backoff_events) ==
                  offsetof(HwsiPacerTelemetry, backoff_events),
              "HwsiPacerTelemetry v1 backoff_events offset mismatch");

constexpr std::uint32_t kMinConfigV1Size =
    static_cast<std::uint32_t>(sizeof(HwsiPacerConfigV1));
constexpr std::uint32_t kMinFeedbackV1Size =
    static_cast<std::uint32_t>(sizeof(HwsiFrameFeedbackV1));
constexpr std::uint32_t kMinTelemetryV1Size =
    static_cast<std::uint32_t>(sizeof(HwsiPacerTelemetryV1));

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
           bounded_ms(cfg.target_fps) &&
           bounded_ms(cfg.display_hz) &&
           bounded_ms(cfg.min_frame_interval_ms) &&
           cfg.min_refresh_ms <= cfg.max_refresh_ms;
}

template <typename T>
bool copy_versioned_input(const T *input, std::uint32_t minimum_size, T &copy) {
    if (input == nullptr || input->struct_size < minimum_size) {
        return false;
    }
    copy = T{};
    const std::size_t copy_size =
        std::min(static_cast<std::size_t>(input->struct_size), sizeof(T));
    std::memcpy(&copy, input, copy_size);
    copy.struct_size = static_cast<std::uint32_t>(sizeof(T));
    return true;
}

bool copy_valid_config(const HwsiPacerConfig *cfg, HwsiPacerConfig &copy) {
    if (!copy_versioned_input(cfg, kMinConfigV1Size, copy)) {
        return false;
    }
    return valid_mode(copy.mode) && valid_config_numbers(copy);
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

    void update_refresh_ema_locked(double delta_ms) {
        if (!ema_refresh_initialized) {
            ema_refresh_initialized = true;
            ema_refresh_dev_initialized = true;
            ema_refresh_period_ms = delta_ms;
            ema_refresh_abs_dev_ms = 0.0;
            return;
        }
        const double deviation_ms = std::fabs(delta_ms - ema_refresh_period_ms);
        ema_refresh_abs_dev_ms = update_ema(ema_refresh_abs_dev_ms, deviation_ms,
                                            ema_refresh_dev_initialized);
        ema_refresh_period_ms = update_ema(ema_refresh_period_ms, delta_ms,
                                           ema_refresh_initialized);
    }

    void update_emas_locked(const HwsiFrameFeedback &feedback, bool skip_cpu_block) {
        if (!skip_cpu_block) {
            const double block_ms =
                std::max(ns_to_ms(feedback.acquire_wait_ns), ns_to_ms(feedback.submit_block_ns));
            ema_block_wait_ms = update_ema(ema_block_wait_ms, block_ms, ema_block_initialized);
            ema_cpu_build_ms =
                update_ema(ema_cpu_build_ms, ns_to_ms(feedback.cpu_build_ns), ema_cpu_initialized);
        }
        ema_gpu_ms = update_ema(ema_gpu_ms, ns_to_ms(feedback.gpu_exec_ns), ema_gpu_initialized);
    }

    void observe_presented_locked(const HwsiFrameFeedback &feedback, bool suppress_refresh) {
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
        if (suppress_refresh) {
            prev_presented_ns = feedback.presented_time_ns;
            has_prev_presented = false;
            return;
        }
        if (has_prev_presented && feedback.presented_time_ns > prev_presented_ns) {
            const double delta_ms = ns_to_ms(feedback.presented_time_ns - prev_presented_ns);
            if (delta_ms >= cfg.min_refresh_ms && delta_ms <= cfg.max_refresh_ms) {
                update_refresh_ema_locked(delta_ms);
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

    void record_wait_timing(std::uint64_t slept_ns,
                            std::uint64_t deadline_ns,
                            std::uint64_t end_ns,
                            std::uint64_t cap_interval_ns) {
        last_slept_ns = slept_ns;
        last_wake_overshoot_ns = slept_ns && end_ns > deadline_ns ? end_ns - deadline_ns : 0u;
        // Carry small wake errors forward without catching up missed intervals.
        const bool on_schedule = end_ns >= deadline_ns &&
                                 end_ns - deadline_ns < cap_interval_ns;
        last_wait_wake_ns_ = on_schedule ? deadline_ns : end_ns;
        has_last_wait_wake_ = true;
    }

    void servo_vsync_jit_locked(double observed_block_ms) {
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

    void apply_feedback_locked(const HwsiFrameFeedback &feedback, bool skip_vsync_servo) {
        const double observed_block_ms =
            std::max(ns_to_ms(feedback.acquire_wait_ns), ns_to_ms(feedback.submit_block_ns));
        if (cfg.mode == HWSI_PACER_MODE_VSYNC_JIT) {
            if (!feedback.is_fifo) {
                delay_ms = 0.0;
            } else if (!skip_vsync_servo) {
                servo_vsync_jit_locked(observed_block_ms);
            }
        } else if (cfg.mode == HWSI_PACER_MODE_LOW_LATENCY_EMA) {
            servo_low_latency_ema_locked();
        } else {
            delay_ms = 0.0;
        }
    }

    double active_budget_ms_locked() const {
        if (ema_refresh_initialized && ema_refresh_period_ms > 0.0) {
            return ema_refresh_period_ms;
        }
        if (cfg.display_hz > 0.0) {
            return 1000.0 / cfg.display_hz;
        }
        return kDefaultFrameBudgetMs;
    }

    bool compile_stall_locked(const HwsiFrameFeedback &feedback) const {
        if (feedback.pipeline_compile_ns == 0u) {
            return false;
        }
        return ns_to_ms(feedback.pipeline_compile_ns) > 0.5 * active_budget_ms_locked();
    }

    double active_refresh_hz_locked() const {
        if (cfg.display_hz > 0.0) {
            return cfg.display_hz;
        }
        if (ema_refresh_initialized && ema_refresh_period_ms > 0.0) {
            return 1000.0 / ema_refresh_period_ms;
        }
        return 0.0;
    }

    bool fixed_vrr_stable_locked() const {
        if (cfg.display_hz > 0.0) {
            return true;
        }
        if (!ema_refresh_initialized || ema_refresh_period_ms <= 0.0) {
            return false;
        }
        return ema_refresh_abs_dev_ms <= 0.10 * ema_refresh_period_ms;
    }

    void reset_cadence_locked() {
        last_wait_wake_ns_ = 0u;
        has_last_wait_wake_ = false;
        cadence_accumulator_ = 0u;
        last_quantized_vblanks = 0u;
        pending_target_interval_ms = 0.0;
        has_pending_target_interval = false;
    }

    struct CadenceStep {
        double interval_ms;
        std::uint64_t remainder;
        std::uint32_t vblanks;
    };

    CadenceStep next_cadence_step_locked() const {
        if (cfg.target_fps <= 0.0) {
            return {0.0, cadence_accumulator_, 0u};
        }
        const CadenceStep smooth{1000.0 / cfg.target_fps, cadence_accumulator_, 0u};
        const double active_hz = active_refresh_hz_locked();
        if (active_hz <= cfg.target_fps || !fixed_vrr_stable_locked()) {
            return smooth;
        }
        const auto fps_mhz = static_cast<std::uint64_t>(std::llround(cfg.target_fps * 1000.0));
        if (fps_mhz == 0u) {
            return smooth;
        }
        // The denominator stays fixed even when the measured refresh rate varies.
        const auto hz_mhz = static_cast<std::uint64_t>(std::llround(active_hz * 1000.0));
        const auto next_num = cadence_accumulator_ + hz_mhz;
        const auto vblanks = next_num / fps_mhz;
        return {static_cast<double>(vblanks) * (1000.0 / active_hz), next_num % fps_mhz,
                static_cast<std::uint32_t>(std::min<std::uint64_t>(vblanks, UINT32_MAX))};
    }

    double generate_target_interval_ms_locked() {
        const auto step = next_cadence_step_locked();
        cadence_accumulator_ = step.remainder;
        last_quantized_vblanks = step.vblanks;
        return step.interval_ms;
    }

    void prepare_next_cadence_locked() {
        pending_target_interval_ms = generate_target_interval_ms_locked();
        has_pending_target_interval = true;
    }

    double consume_target_interval_ms_locked() {
        if (!has_pending_target_interval) {
            return generate_target_interval_ms_locked();
        }
        has_pending_target_interval = false;
        return pending_target_interval_ms;
    }

    double preview_next_target_interval_ms_locked() const {
        return has_pending_target_interval ? pending_target_interval_ms
                                           : next_cadence_step_locked().interval_ms;
    }

    std::uint64_t cap_interval_ns_locked(double target_ms) const {
        return ms_to_ns(std::max(target_ms, cfg.min_frame_interval_ms));
    }

    std::uint64_t composed_delay_ns_locked(std::uint64_t now_ns,
                                           std::uint64_t cap_interval_ns) const {
        const auto anchor_ns = saturating_add_u64(last_wait_wake_ns_, cap_interval_ns);
        const auto cap_wait_ns = anchor_ns > now_ns ? anchor_ns - now_ns : 0u;
        const auto servo_ns = cfg.mode == HWSI_PACER_MODE_OFF ? 0u : ms_to_ns(delay_ms);
        return std::max(servo_ns, cap_wait_ns);
    }

    std::uint64_t peek_recommended_delay_ns_locked(std::uint64_t now_ns) const {
        const auto interval_ns = has_last_wait_wake_
            ? cap_interval_ns_locked(preview_next_target_interval_ms_locked()) : 0u;
        return composed_delay_ns_locked(now_ns, interval_ns);
    }

    void reset_locked() {
        delay_ms = 0.0;
        last_slept_ns = 0u;
        last_wake_overshoot_ns = 0u;
        ema_block_wait_ms = 0.0;
        ema_gpu_ms = 0.0;
        ema_cpu_build_ms = 0.0;
        ema_refresh_period_ms = 0.0;
        ema_refresh_abs_dev_ms = 0.0;
        ema_block_initialized = false;
        ema_gpu_initialized = false;
        ema_cpu_initialized = false;
        ema_refresh_initialized = false;
        ema_refresh_dev_initialized = false;
        observed_frames = 0u;
        displayed_frames = 0u;
        dropped_frames = 0u;
        backoff_events = 0u;
        compile_stall_frames = 0u;
        total_pipeline_compile_ns = 0u;
        prev_presented_ns = 0u;
        has_prev_presented = false;
        cancel_requested = false;
        reset_cadence_locked();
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
    double ema_refresh_abs_dev_ms = 0.0;
    std::uint64_t observed_frames = 0u;
    std::uint64_t displayed_frames = 0u;
    std::uint64_t dropped_frames = 0u;
    std::uint64_t backoff_events = 0u;
    std::uint64_t compile_stall_frames = 0u;
    std::uint64_t total_pipeline_compile_ns = 0u;
    std::uint32_t last_quantized_vblanks = 0u;
    std::uint64_t prev_presented_ns = 0u;
    std::uint64_t cancel_epoch_ = 0u;
    std::uint64_t cadence_accumulator_ = 0u;
    double pending_target_interval_ms = 0.0;
    std::uint64_t last_wait_wake_ns_ = 0u;
    bool ema_block_initialized = false;
    bool ema_gpu_initialized = false;
    bool ema_cpu_initialized = false;
    bool ema_refresh_initialized = false;
    bool ema_refresh_dev_initialized = false;
    bool has_prev_presented = false;
    bool has_pending_target_interval = false;
    bool has_last_wait_wake_ = false;
    bool cancel_requested = false;
};

extern "C" {

void hwsi_pacer_default_config_sized(HwsiPacerConfig *out_cfg, std::uint32_t struct_size) {
    if (out_cfg == nullptr || struct_size < kMinConfigV1Size) {
        return;
    }
    HwsiPacerConfig cfg{};
    cfg.struct_size = std::min(struct_size, static_cast<std::uint32_t>(sizeof(cfg)));
    cfg.mode = HWSI_PACER_MODE_VSYNC_JIT;
    cfg.target_block_wait_ms = 2.0;
    cfg.increase_threshold_ms = 2.25;
    cfg.low_guard_ms = 1.20;
    cfg.max_step_up_ms = 1.50;
    cfg.max_delay_ms = 15.0;
    cfg.min_refresh_ms = 2.0;
    cfg.max_refresh_ms = 34.0;
    std::memcpy(out_cfg, &cfg, cfg.struct_size);
}

void hwsi_pacer_default_config(HwsiPacerConfig *out_cfg) {
    hwsi_pacer_default_config_sized(out_cfg, sizeof(HwsiPacerConfigV1));
}

HwsiResult hwsi_pacer_create(const HwsiPacerConfig *cfg, HwsiPacer **out_pacer) {
    if (out_pacer == nullptr) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    *out_pacer = nullptr;
    HwsiPacerConfig normalized_cfg{};
    if (!copy_valid_config(cfg, normalized_cfg)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    HwsiPacer *pacer = new (std::nothrow) HwsiPacer(normalized_cfg);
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
    {
        std::lock_guard<std::mutex> lock(pacer->mu);
        ++pacer->cancel_epoch_;
        pacer->reset_locked();
    }
    pacer->cv.notify_all();
}

HwsiResult hwsi_pacer_reconfigure(HwsiPacer *pacer, const HwsiPacerConfig *cfg) {
    HwsiPacerConfig normalized_cfg{};
    if (pacer == nullptr || !copy_valid_config(cfg, normalized_cfg)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    {
        std::lock_guard<std::mutex> lock(pacer->mu);
        ++pacer->cancel_epoch_;
        const bool cadence_changed = pacer->cfg.mode != normalized_cfg.mode ||
                                     pacer->cfg.target_fps != normalized_cfg.target_fps ||
                                     pacer->cfg.display_hz != normalized_cfg.display_hz ||
                                     pacer->cfg.min_frame_interval_ms != normalized_cfg.min_frame_interval_ms;
        pacer->cfg = normalized_cfg;
        pacer->delay_ms = std::clamp(pacer->delay_ms, 0.0, pacer->cfg.max_delay_ms);
        if (pacer->cfg.mode == HWSI_PACER_MODE_OFF) {
            pacer->delay_ms = 0.0;
        }
        if (cadence_changed) {
            pacer->reset_cadence_locked();
        }
    }
    pacer->cv.notify_all();
    return HWSI_OK;
}

HwsiResult hwsi_pacer_wait_before_input(HwsiPacer *pacer, std::uint64_t *out_slept_ns) {
    if (pacer == nullptr) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    std::unique_lock<std::mutex> lock(pacer->mu);
    if (pacer->cancel_requested) {
        if (out_slept_ns) {
            *out_slept_ns = 0u;
        }
        return HWSI_ERROR_CANCELLED;
    }
    const std::uint64_t start_ns = hwsi_now_ns();
    const std::uint64_t start_epoch = pacer->cancel_epoch_;
    const auto cap_interval_ns = pacer->has_last_wait_wake_
        ? pacer->cap_interval_ns_locked(pacer->consume_target_interval_ms_locked()) : 0u;
    const auto delay_ns = pacer->composed_delay_ns_locked(start_ns, cap_interval_ns);
    const std::uint64_t deadline_ns = saturating_add_u64(start_ns, delay_ns);

    const bool should_wait = delay_ns != 0u;
    if (should_wait) {
        const std::uint64_t remaining_ns = deadline_ns - start_ns;
        if (remaining_ns > kPrecisionTailNs) {
            const auto coarse_deadline =
                std::chrono::steady_clock::now() + bounded_ns(remaining_ns - kPrecisionTailNs);
            pacer->cv.wait_until(lock, coarse_deadline, [&] {
                return pacer->cancel_is_active(start_epoch);
            });
        }
        if (!pacer->cancel_is_active(start_epoch) && hwsi_now_ns() < deadline_ns) {
            lock.unlock();
            (void)hwsi_sleep_until_ns(deadline_ns);
            lock.lock();
        }
    }

    const std::uint64_t end_ns = hwsi_now_ns();
    const auto slept_ns = should_wait && end_ns >= start_ns ? end_ns - start_ns : 0u;
    if (out_slept_ns != nullptr) {
        *out_slept_ns = slept_ns;
    }
    // The caller still gets the elapsed time, but an interrupted wait must
    // never restore a stale cadence anchor or overwrite newer telemetry.
    if (pacer->cancel_is_active(start_epoch)) {
        return HWSI_ERROR_CANCELLED;
    }
    pacer->record_wait_timing(slept_ns, deadline_ns, end_ns, cap_interval_ns);
    return HWSI_OK;
}

std::uint64_t hwsi_pacer_recommended_delay_ns(const HwsiPacer *pacer) {
    if (pacer == nullptr) {
        return 0u;
    }
    std::lock_guard<std::mutex> lock(pacer->mu);
    return pacer->peek_recommended_delay_ns_locked(hwsi_now_ns());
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
    HwsiFrameFeedback normalized_feedback{};
    if (pacer == nullptr ||
        !copy_versioned_input(feedback, kMinFeedbackV1Size, normalized_feedback)) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    std::lock_guard<std::mutex> lock(pacer->mu);
    ++pacer->observed_frames;
    if (normalized_feedback.pipeline_compile_ns != 0u) {
        pacer->total_pipeline_compile_ns = saturating_add_u64(
            pacer->total_pipeline_compile_ns, normalized_feedback.pipeline_compile_ns);
    }
    const bool compile_stall = pacer->compile_stall_locked(normalized_feedback);
    if (compile_stall) {
        ++pacer->compile_stall_frames;
    }
    pacer->update_emas_locked(normalized_feedback, compile_stall);
    pacer->observe_presented_locked(normalized_feedback, compile_stall);
    pacer->apply_feedback_locked(normalized_feedback, compile_stall);
    pacer->prepare_next_cadence_locked();
    return HWSI_OK;
}

HwsiResult hwsi_pacer_get_telemetry(const HwsiPacer *pacer, HwsiPacerTelemetry *out_telemetry) {
    if (pacer == nullptr || out_telemetry == nullptr ||
        out_telemetry->struct_size < kMinTelemetryV1Size) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    const std::uint32_t caller_struct_size = out_telemetry->struct_size;
    HwsiPacerTelemetry full{};
    full.struct_size = caller_struct_size;
    {
        std::lock_guard<std::mutex> lock(pacer->mu);
        full.mode = pacer->cfg.mode;
        full.current_delay_ns = pacer->peek_recommended_delay_ns_locked(hwsi_now_ns());
        full.last_slept_ns = pacer->last_slept_ns;
        full.last_wake_overshoot_ns = pacer->last_wake_overshoot_ns;
        full.ema_block_wait_ms = pacer->ema_block_wait_ms;
        full.ema_gpu_ms = pacer->ema_gpu_ms;
        full.ema_cpu_build_ms = pacer->ema_cpu_build_ms;
        full.ema_refresh_period_ms = pacer->ema_refresh_period_ms;
        full.observed_frames = pacer->observed_frames;
        full.displayed_frames = pacer->displayed_frames;
        full.dropped_frames = pacer->dropped_frames;
        full.backoff_events = pacer->backoff_events;
        full.compile_stall_frames = pacer->compile_stall_frames;
        full.total_pipeline_compile_ns = pacer->total_pipeline_compile_ns;
        full.last_quantized_vblanks = pacer->last_quantized_vblanks;
        full._reserved_pad = 0u;
    }

    const std::size_t write_size =
        std::min(static_cast<std::size_t>(caller_struct_size), sizeof(full));
    std::memcpy(out_telemetry, &full, write_size);
    return HWSI_OK;
}

} // extern "C"
