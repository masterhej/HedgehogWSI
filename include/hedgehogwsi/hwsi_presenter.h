#ifndef HEDGEHOGWSI_PRESENTER_H
#define HEDGEHOGWSI_PRESENTER_H

#include "hedgehogwsi/hwsi_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HwsiPresenter HwsiPresenter;

typedef enum HwsiPresentMode {
    /* Direct zero-copy VSync presentation (displaySyncEnabled = YES, 2 drawables). */
    HWSI_PRESENT_MODE_FIFO_DIRECT = 0,
    /* Asynchronous latest-completed-frame presenter with displaySyncEnabled = NO.
     * Decouples rendering from CAMetalLayer.nextDrawable stalls via N private textures
     * and a dedicated USER_INTERACTIVE presenter queue. */
    HWSI_PRESENT_MODE_IMMEDIATE_ASYNC = 1,
    /* Asynchronous latest-completed-frame presenter synchronized to display VSync
     * (displaySyncEnabled = YES, true Vulkan MAILBOX semantics). */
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
    /* Private intermediate slot count for async modes (>= 4, default 4). */
    uint32_t slot_count;
    /* CAMetalLayer maximumDrawableCount (2 for FIFO_DIRECT, 3 for async modes). */
    uint32_t max_drawable_count;
    HwsiPresentMode mode;
    /* Keeps CAMetalLayer.framebufferOnly = YES and uses a fullscreen triangle pass. */
    bool framebuffer_only_drawable;
    bool enable_presented_telemetry;
} HwsiPresenterConfig;

typedef struct HwsiPresenterSlot {
    uint32_t slot_index;
    uint64_t generation;
    uint32_t width;
    uint32_t height;
    /* Opaque id<MTLTexture> on macOS (MTLStorageModePrivate, RenderTarget | ShaderRead). */
    void *mtl_texture;
} HwsiPresenterSlot;

typedef struct HwsiPresentReceipt {
    uint64_t present_id;
    uint64_t generation;
    /* Steady-clock timestamp in ns when hardware displayed the frame (0 if superseded/dropped). */
    uint64_t presented_time_ns;
    /* Time spent inside CAMetalLayer.nextDrawable (nanoseconds). */
    uint64_t acquire_wait_ns;
    /* GPU duration of the presentation pass (nanoseconds). */
    uint64_t present_gpu_ns;
    bool was_superseded;
    /* True when Metal reported presentedTime == 0.0 (frame dropped by compositor). */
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
} HwsiPresenterStats;

HWSI_API void hwsi_presenter_default_config(HwsiPresenterConfig *out_cfg);
HWSI_API HwsiResult hwsi_presenter_create(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter);
HWSI_API void hwsi_presenter_destroy(HwsiPresenter *presenter);

/* Updates drawable dimensions and increments generation so stale frames are cleanly dropped. */
HWSI_API HwsiResult hwsi_presenter_resize(HwsiPresenter *presenter, uint32_t width, uint32_t height);

/* Acquires a free intermediate slot whose previous presentation blit has retired. */
HWSI_API HwsiResult hwsi_presenter_acquire_slot(HwsiPresenter *presenter,
                                             uint64_t timeout_ns,
                                             HwsiPresenterSlot *out_slot);

/* Marks a previously acquired slot as submitted and ready when `mtl_shared_event` reaches
 * `signal_value` (or immediately if `mtl_shared_event` is NULL). */
HWSI_API HwsiResult hwsi_presenter_submit_slot(HwsiPresenter *presenter,
                                            uint32_t slot_index,
                                            uint64_t generation,
                                            void *mtl_shared_event,
                                            uint64_t signal_value,
                                            uint64_t present_id);

/* Direct notification hook for Metal callers using command-buffer completion handlers. */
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

HWSI_API HwsiResult hwsi_presenter_get_stats(const HwsiPresenter *presenter,
                                          HwsiPresenterStats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* HEDGEHOGWSI_PRESENTER_H */
