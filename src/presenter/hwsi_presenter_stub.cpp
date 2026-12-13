#include "hedgehogwsi/hwsi_presenter.h"

#include <cstring>

extern "C" {

void hwsi_presenter_default_config(HwsiPresenterConfig *out_cfg) {
    if (!out_cfg) {
        return;
    }
    std::memset(out_cfg, 0, sizeof(*out_cfg));
    out_cfg->struct_size = static_cast<uint32_t>(sizeof(*out_cfg));
    out_cfg->pixel_format = HWSI_PIXEL_FORMAT_BGRA8_UNORM;
    out_cfg->slot_count = 4u;
    out_cfg->max_drawable_count = 3u;
    out_cfg->mode = HWSI_PRESENT_MODE_IMMEDIATE_ASYNC;
    out_cfg->framebuffer_only_drawable = true;
    out_cfg->enable_presented_telemetry = true;
}

HwsiResult hwsi_presenter_create(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter) {
    (void)cfg;
    if (out_presenter) {
        *out_presenter = nullptr;
    }
    return HWSI_ERROR_UNSUPPORTED;
}

void hwsi_presenter_destroy(HwsiPresenter *presenter) { (void)presenter; }
HwsiResult hwsi_presenter_resize(HwsiPresenter *presenter, uint32_t w, uint32_t h) {
    (void)presenter; (void)w; (void)h;
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiResult hwsi_presenter_acquire_slot(HwsiPresenter *presenter, uint64_t timeout_ns, HwsiPresenterSlot *out_slot) {
    (void)presenter; (void)timeout_ns; (void)out_slot;
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiResult hwsi_presenter_submit_slot(HwsiPresenter *presenter, uint32_t slot_index, uint64_t generation,
                                    void *mtl_shared_event, uint64_t signal_value, uint64_t present_id) {
    (void)presenter; (void)slot_index; (void)generation;
    (void)mtl_shared_event; (void)signal_value; (void)present_id;
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiResult hwsi_presenter_notify_slot_ready(HwsiPresenter *presenter, uint32_t slot_index,
                                          uint64_t generation, uint64_t present_id) {
    (void)presenter; (void)slot_index; (void)generation; (void)present_id;
    return HWSI_ERROR_UNSUPPORTED;
}
HwsiResult hwsi_presenter_drain(HwsiPresenter *presenter, uint64_t timeout_ns) {
    (void)presenter; (void)timeout_ns;
    return HWSI_ERROR_UNSUPPORTED;
}
uint32_t hwsi_presenter_take_receipts(HwsiPresenter *presenter, HwsiPresentReceipt *out_receipts, uint32_t max_count) {
    (void)presenter; (void)out_receipts; (void)max_count;
    return 0u;
}
HwsiResult hwsi_presenter_get_stats(const HwsiPresenter *presenter, HwsiPresenterStats *out_stats) {
    (void)presenter; (void)out_stats;
    return HWSI_ERROR_UNSUPPORTED;
}

} // extern "C"
