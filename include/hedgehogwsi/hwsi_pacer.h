#ifndef HEDGEHOGWSI_PACER_H
#define HEDGEHOGWSI_PACER_H

#include "hedgehogwsi/hwsi_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HwsiPacer HwsiPacer;

typedef enum HwsiPacerMode {
    HWSI_PACER_MODE_OFF = 0,
    /* Closed-loop VSync JIT: shifts drawable/submit wait BEFORE input sampling
     * by servoing observed residual blocking wait toward target_acquire_wait_ms. */
    HWSI_PACER_MODE_VSYNC_JIT = 1,
    /* Low-latency EMA: paces CPU frame submission ahead of GPU completion using
     * EMA(gpu_exec - cpu_build) without capping uncapped refresh rates. */
    HWSI_PACER_MODE_LOW_LATENCY_EMA = 2,
    HWSI_PACER_MODE_MAX_ENUM = 0x7FFFFFFF
} HwsiPacerMode;

typedef struct HwsiPacerConfig {
    uint32_t struct_size;
    HwsiPacerMode mode;
    /* Target residual blocking wait (acquire or submit) in milliseconds (default: 2.0). */
    double target_block_wait_ms;
    /* Threshold above which JIT delay increases (default: 2.25). */
    double increase_threshold_ms;
    /* Low guard below which JIT delay backs off aggressively (default: 1.20). */
    double low_guard_ms;
    /* Maximum upward delay step per frame in milliseconds (default: 1.50). */
    double max_step_up_ms;
    /* Hard ceiling for pre-input JIT delay in milliseconds (default: 15.0). */
    double max_delay_ms;
    /* Valid refresh period bounds for presentedTime EMA in milliseconds (default: 2.0..34.0). */
    double min_refresh_ms;
    double max_refresh_ms;
    /* Optional target frame rate in frames per second (0 disables cadence quantization). */
    double target_fps;
    /* Optional fixed display refresh rate in hertz (0 derives it from presented timestamps). */
    double display_hz;
    /* Optional minimum frame interval in milliseconds (0 disables the explicit cap). */
    double min_frame_interval_ms;
} HwsiPacerConfig;

typedef struct HwsiFrameFeedback {
    uint32_t struct_size;
    uint64_t frame_id;
    /* Measured blocking wait in acquire and/or submit/present (nanoseconds). */
    uint64_t acquire_wait_ns;
    uint64_t submit_block_ns;
    /* Measured CPU recording/build time and GPU execution time (nanoseconds). */
    uint64_t cpu_build_ns;
    uint64_t gpu_exec_ns;
    /* Actual hardware display timestamp in steady-clock ns (0 if unavailable or dropped). */
    uint64_t presented_time_ns;
    /* Non-zero if hardware reported a dropped/unpresented frame (e.g. MTLDrawable.presentedTime == 0). */
    bool present_dropped;
    /* True when running in VSync/FIFO presentation mode. */
    bool is_fifo;
    /* Time spent compiling or linking a pipeline for this frame in nanoseconds (0 if none). */
    uint64_t pipeline_compile_ns;
} HwsiFrameFeedback;

typedef struct HwsiPacerTelemetry {
    uint32_t struct_size;
    HwsiPacerMode mode;
    uint64_t current_delay_ns;
    uint64_t last_slept_ns;
    uint64_t last_wake_overshoot_ns;
    double ema_block_wait_ms;
    double ema_gpu_ms;
    double ema_cpu_build_ms;
    double ema_refresh_period_ms;
    uint64_t observed_frames;
    uint64_t displayed_frames;
    uint64_t dropped_frames;
    uint64_t backoff_events;
    /* Frames whose pipeline compile time was excluded as a controller outlier. */
    uint64_t compile_stall_frames;
    /* Cumulative reported pipeline compile time in nanoseconds. */
    uint64_t total_pipeline_compile_ns;
    /* Integral vblank count selected for the next quantized frame interval (0 when bypassed). */
    uint32_t last_quantized_vblanks;
    uint32_t _reserved_pad;
} HwsiPacerTelemetry;

/* The legacy symbol initializes only the v1 prefix. Source callers use the
 * current layout by default. Sized calls below the v1 minimum do nothing. */
HWSI_API void hwsi_pacer_default_config(HwsiPacerConfig *out_cfg);
HWSI_API void hwsi_pacer_default_config_sized(HwsiPacerConfig *out_cfg, uint32_t struct_size);
#ifndef HWSI_PACER_NO_DEFAULT_CONFIG_MACRO
#define hwsi_pacer_default_config(out_cfg) \
    hwsi_pacer_default_config_sized((out_cfg), (uint32_t)sizeof(HwsiPacerConfig))
#endif

HWSI_API HwsiResult hwsi_pacer_create(const HwsiPacerConfig *cfg, HwsiPacer **out_pacer);
HWSI_API void hwsi_pacer_destroy(HwsiPacer *pacer);

/* Resets adaptive state (call on resize, mode change, focus regain, or swapchain recreate). */
HWSI_API void hwsi_pacer_reset(HwsiPacer *pacer);

/* Updates pacing mode or config dynamically without destroying telemetry counters. */
HWSI_API HwsiResult hwsi_pacer_reconfigure(HwsiPacer *pacer, const HwsiPacerConfig *cfg);

/* Explicit pre-input sleep seam (call immediately BEFORE polling mouse/keyboard input).
 * Returns HWSI_OK after waiting or HWSI_ERROR_CANCELLED if interrupted by hwsi_pacer_cancel_wait(). */
HWSI_API HwsiResult hwsi_pacer_wait_before_input(HwsiPacer *pacer, uint64_t *out_slept_ns);

/* Computes recommended pre-input delay in nanoseconds without sleeping (for custom loops/tests). */
HWSI_API uint64_t hwsi_pacer_recommended_delay_ns(const HwsiPacer *pacer);

/* Interrupts any thread currently sleeping inside hwsi_pacer_wait_before_input(). */
HWSI_API void hwsi_pacer_cancel_wait(HwsiPacer *pacer);

/* Clears cancellation flag so subsequent frames sleep normally. */
HWSI_API void hwsi_pacer_clear_cancel(HwsiPacer *pacer);

/* Feeds observed frame timing back into the closed-loop controller. */
HWSI_API HwsiResult hwsi_pacer_observe_frame(HwsiPacer *pacer, const HwsiFrameFeedback *feedback);

/* Snapshot of current controller state and telemetry. */
HWSI_API HwsiResult hwsi_pacer_get_telemetry(const HwsiPacer *pacer, HwsiPacerTelemetry *out_telemetry);

#ifdef __cplusplus
}
#endif

#endif /* HEDGEHOGWSI_PACER_H */
