#ifndef HEDGEHOGWSI_INPUT_H
#define HEDGEHOGWSI_INPUT_H

#include "hedgehogwsi/hwsi_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HwsiInput HwsiInput;
typedef struct HwsiActivityToken HwsiActivityToken;

typedef enum HwsiMouseMode {
    HWSI_MOUSE_MODE_AUTO = 0,
    HWSI_MOUSE_MODE_OFF = 1,
    /* Capture-scoped NSEvent coalescing disable + integer CGEvent deltas (no CGEventTap). */
    HWSI_MOUSE_MODE_CGEVENT = 2,
    /* Opt-in GameController GCMouse on USER_INTERACTIVE queue with wheel-drop safeguard. */
    HWSI_MOUSE_MODE_GCMOUSE = 3,
    HWSI_MOUSE_MODE_MAX_ENUM = 0x7FFFFFFF
} HwsiMouseMode;

typedef enum HwsiThreadRole {
    HWSI_THREAD_ROLE_DEFAULT = 0,
    HWSI_THREAD_ROLE_RENDER_WORKER = 1,
    HWSI_THREAD_ROLE_PRESENTER_WORKER = 2,
    HWSI_THREAD_ROLE_INPUT_WORKER = 3,
    HWSI_THREAD_ROLE_MAX_ENUM = 0x7FFFFFFF
} HwsiThreadRole;

typedef struct HwsiInputConfig {
    uint32_t struct_size;
    HwsiMouseMode mode;
    /* Disables [NSEvent setMouseCoalescingEnabled:NO] ONLY while captured, restoring
     * the previous process setting on uncapture, focus loss, or destroy. */
    bool disable_mouse_coalescing_on_capture;
} HwsiInputConfig;

typedef struct HwsiRawMouseSample {
    double delta_x;
    double delta_y;
    double scroll_x;
    double scroll_y;
    uint32_t button_mask;
    uint32_t button_changes;
    uint64_t event_time_ns;
    bool valid;
} HwsiRawMouseSample;

HWSI_API void hwsi_input_default_config(HwsiInputConfig *out_cfg);
HWSI_API HwsiResult hwsi_input_create(const HwsiInputConfig *cfg, HwsiInput **out_input);
HWSI_API void hwsi_input_destroy(HwsiInput *input);

/* Toggles relative capture on focus gain/loss and restores prior mouse coalescing
 * on release. Call on the main thread when toggling AppKit mouse coalescing. */
HWSI_API HwsiResult hwsi_input_set_capture(HwsiInput *input, bool captured);

/* Reads integer CGEvent deltas (kCGMouseEventDeltaX/Y) from an opaque NSEvent*
 * (NSApp.currentEvent if NULL), unscaled by the display backing scale. Requires
 * no Accessibility or Input Monitoring permissions. For hardware HID deltas
 * that bypass OS pointer acceleration, use HWSI_MOUSE_MODE_GCMOUSE. */
HWSI_API HwsiResult hwsi_input_read_cgevent_delta(HwsiInput *input,
                                               void *ns_event,
                                               HwsiRawMouseSample *out_sample);

/* Drains accumulated GCMouse motion, button, and scroll state since the previous poll. */
HWSI_API HwsiResult hwsi_input_poll_gcmouse(HwsiInput *input, HwsiRawMouseSample *out_sample);

/* Returns the active effective mouse mode (resolving HWSI_MOUSE_MODE_AUTO). */
HWSI_API HwsiMouseMode hwsi_input_active_mode(const HwsiInput *input);

/* Opt-in QoS for library/app-owned threads (never silently applied to arbitrary threads).
 * Returns HWSI_OK when the role's QoS class is applied. Returns HWSI_SUBOPTIMAL when
 * pthread_set_qos_class_self_np() reports EPERM because the thread is excluded from
 * Darwin QoS by a legacy POSIX or Mach scheduling policy; EPERM is latched thread-locally,
 * so later valid-role calls return HWSI_SUBOPTIMAL without repeating the failing syscall.
 * Unknown roles return HWSI_ERROR_INVALID_ARGUMENT before the latch is consulted.
 * Any other QoS failure returns HWSI_ERROR_UNSUPPORTED. */
HWSI_API HwsiResult hwsi_qos_set_current_thread(HwsiThreadRole role);

/* Focus-scoped NSActivityUserInitiated | NSActivityLatencyCritical token.
 * Call hwsi_qos_end_latency_critical() on focus loss so App Nap continues to work cleanly. */
HWSI_API HwsiActivityToken *hwsi_qos_begin_latency_critical(const char *reason);
HWSI_API void hwsi_qos_end_latency_critical(HwsiActivityToken *token);

#ifdef __cplusplus
}
#endif

#endif /* HEDGEHOGWSI_INPUT_H */
