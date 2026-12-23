#ifndef HEDGEHOGWSI_PRESENTER_H
#define HEDGEHOGWSI_PRESENTER_H

#include "hedgehogwsi/hwsi_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HwsiPresenter HwsiPresenter;

typedef enum HwsiPresentMode {
    /* Reserved for ABI compatibility. Direct FIFO is caller-owned. Use the
     * layer directly for FIFO. Presenter creation returns HWSI_ERROR_UNSUPPORTED. */
    HWSI_PRESENT_MODE_FIFO_DIRECT = 0,
    /* Asynchronous latest-completed-frame presenter with displaySyncEnabled = NO.
     * Decouples rendering from CAMetalLayer.nextDrawable stalls via N private textures
     * and a dedicated USER_INTERACTIVE presenter queue. */
    HWSI_PRESENT_MODE_IMMEDIATE_ASYNC = 1,
    /* Asynchronous latest-completed-frame presenter synchronized to display VSync
     * (displaySyncEnabled = YES). The worker handles CAMetalLayer.nextDrawable
     * stalls independently of rendering so presentation can sustain full refresh
     * rate. max_drawable_count limits Core Animation queue depth (2 recommended
     * for lower latency). */
    HWSI_PRESENT_MODE_MAILBOX_VSYNC = 2,
    HWSI_PRESENT_MODE_MAX_ENUM = 0x7FFFFFFF
} HwsiPresentMode;

typedef struct HwsiPresenterConfig {
    uint32_t struct_size;
    /* Opaque Metal handles on macOS: id<MTLDevice> and CAMetalLayer* (borrowed, not owned). */
    void *mtl_device;
    void *ca_metal_layer;
    uint32_t width;
    uint32_t height;
    HwsiPixelFormat pixel_format;
    /* Private slots for async modes. 0 selects 4 (the default). Values 1..3
     * return HWSI_ERROR_INVALID_ARGUMENT. When the device reports a nonzero
     * working set, creation clamps requests above 4 to keep
     * slot_count * width * height * bytes_per_pixel within
     * recommendedMaxWorkingSetSize / 32, always retaining at least 4 slots. */
    uint32_t slot_count;
    /* CAMetalLayer maximumDrawableCount (2 or 3, zero selects the default of 2). */
    uint32_t max_drawable_count;
    HwsiPresentMode mode;
    /* Keeps CAMetalLayer.framebufferOnly = YES and uses a fullscreen triangle pass. */
    bool framebuffer_only_drawable;
    /* Disabling timing still produces one terminal receipt per submission. */
    bool enable_presented_telemetry;
} HwsiPresenterConfig;

typedef struct HwsiPresenterSlot {
    /* Opaque acquisition handle. Pass this and generation back unchanged.
     * The same private texture can have different handles on successive uses. */
    uint32_t slot_index;
    uint64_t generation;
    uint32_t width;
    uint32_t height;
    /* Borrowed private id<MTLTexture> on macOS. The presenter holds the
     * acquisition across resize until its work retires or the presenter closes. */
    void *mtl_texture;
} HwsiPresenterSlot;

typedef struct HwsiPresentReceipt {
    uint64_t present_id;
    uint64_t generation;
    /* Steady-clock display timestamp in ns (0 if unavailable, superseded or dropped). */
    uint64_t presented_time_ns;
    /* Time spent inside CAMetalLayer.nextDrawable (nanoseconds). */
    uint64_t acquire_wait_ns;
    /* GPU duration of the presentation pass in ns, or 0 if unavailable.
     * A pass can complete even if resize supersedes the frame. */
    uint64_t present_gpu_ns;
    /* Also set for work cancelled during shutdown. */
    bool was_superseded;
    /* True for a failed presentation or Metal presentedTime == 0.0 (compositor drop). */
    bool was_dropped;
} HwsiPresentReceipt;

typedef struct HwsiPresenterStats {
    uint32_t struct_size;
    uint64_t generation;
    uint64_t frames_submitted;
    uint64_t frames_presented;
    uint64_t frames_superseded;
    uint64_t frames_dropped;
    uint64_t nil_drawables;
    uint64_t last_acquire_wait_ns;
    /* v0.6 timing counters are cumulative. The most recent nonzero display
     * timestamp is in the same steady-clock domain as hwsi_now_ns(). */
    uint64_t last_presented_time_ns;
    /* Only strictly increasing display timestamps within a generation
     * contribute to intervals. Drops leave the previous timestamp intact. */
    uint64_t last_displayed_interval_ns;
    uint64_t displayed_interval_count;
    uint64_t total_displayed_interval_ns;
    uint64_t max_displayed_interval_ns;
    /* Nonzero GPU durations of the presentation pass, including drops. */
    uint64_t last_present_gpu_ns;
    uint64_t present_gpu_samples;
    uint64_t total_present_gpu_ns;
    /* Current private texture payload, excluding padding and old generations. */
    uint64_t ring_vram_bytes;
} HwsiPresenterStats;

HWSI_API void hwsi_presenter_default_config(HwsiPresenterConfig *out_cfg);
HWSI_API HwsiResult hwsi_presenter_create(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter);
HWSI_API void hwsi_presenter_destroy(HwsiPresenter *presenter);

/* Updates drawable dimensions and increments generation so stale frames are cleanly dropped. */
HWSI_API HwsiResult hwsi_presenter_resize(HwsiPresenter *presenter, uint32_t width, uint32_t height);

/* Acquires a free intermediate slot whose previous presentation pass has retired.
 * After all 32-bit handles in a generation are used, HWSI_OUT_OF_DATE requests
 * a resize (the same dimensions are allowed) before acquiring again. */
HWSI_API HwsiResult hwsi_presenter_acquire_slot(HwsiPresenter *presenter,
                                             uint64_t timeout_ns,
                                             HwsiPresenterSlot *out_slot);

/* Marks a previously acquired slot as submitted and ready when `mtl_shared_event` reaches
 * `signal_value` (or immediately if `mtl_shared_event` is NULL).
 * Submission and direct notification return HWSI_TIMEOUT if all 256 receipts
 * are queued or reserved. Consume receipts and retry the same acquisition. */
HWSI_API HwsiResult hwsi_presenter_submit_slot(HwsiPresenter *presenter,
                                            uint32_t slot_index,
                                            uint64_t generation,
                                            void *mtl_shared_event,
                                            uint64_t signal_value,
                                            uint64_t present_id);

/* Direct notification from a command-buffer completion handler. Supply the
 * original acquisition and, if already submitted, the same present_id. */
HWSI_API HwsiResult hwsi_presenter_notify_slot_ready(HwsiPresenter *presenter,
                                                  uint32_t slot_index,
                                                  uint64_t generation,
                                                  uint64_t present_id);

/* Bounded drain for resize, occlusion, or teardown (never hangs indefinitely). */
HWSI_API HwsiResult hwsi_presenter_drain(HwsiPresenter *presenter, uint64_t timeout_ns);

/* Pops completed/superseded/dropped presentation receipts into `out_receipts`. */
HWSI_API uint32_t hwsi_presenter_take_receipts(HwsiPresenter *presenter,
                                             HwsiPresentReceipt *out_receipts,
                                             uint32_t max_count);

/* Set out_stats->struct_size to the caller's buffer size. The v0.5 prefix
 * through last_acquire_wait_ns is required. Larger buffers retain their tail. */
HWSI_API HwsiResult hwsi_presenter_get_stats(const HwsiPresenter *presenter,
                                          HwsiPresenterStats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* HEDGEHOGWSI_PRESENTER_H */
