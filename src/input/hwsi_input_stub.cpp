#include "hedgehogwsi/hwsi_input.h"

#include <cstring>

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
    (void)cfg;
    if (out_input) {
        *out_input = nullptr;
    }
    return HWSI_ERROR_UNSUPPORTED;
}

void hwsi_input_destroy(HwsiInput *input) { (void)input; }
HwsiResult hwsi_input_set_capture(HwsiInput *input, bool captured) {
    (void)input; (void)captured;
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiResult hwsi_input_read_cgevent_delta(HwsiInput *input, void *ns_event, HwsiRawMouseSample *out_sample) {
    (void)input; (void)ns_event;
    if (out_sample) {
        std::memset(out_sample, 0, sizeof(*out_sample));
    }
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiResult hwsi_input_poll_gcmouse(HwsiInput *input, HwsiRawMouseSample *out_sample) {
    (void)input;
    if (out_sample) {
        std::memset(out_sample, 0, sizeof(*out_sample));
    }
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiMouseMode hwsi_input_active_mode(const HwsiInput *input) {
    (void)input;
    return HWSI_MOUSE_MODE_OFF;
}
HwsiResult hwsi_qos_set_current_thread(HwsiThreadRole role) {
    switch (role) {
    case HWSI_THREAD_ROLE_DEFAULT:
    case HWSI_THREAD_ROLE_RENDER_WORKER:
    case HWSI_THREAD_ROLE_PRESENTER_WORKER:
    case HWSI_THREAD_ROLE_INPUT_WORKER:
        return HWSI_ERROR_UNSUPPORTED;
    default:
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
}
HwsiActivityToken *hwsi_qos_begin_latency_critical(const char *reason) {
    (void)reason;
    return nullptr;
}
void hwsi_qos_end_latency_critical(HwsiActivityToken *token) { (void)token; }

} // extern "C"
