#include "presenter/hwsi_ring_state.hpp"

using hedgehogwsi::hwsiGuarded;

extern "C" {

void hwsi_presenter_default_config(HwsiPresenterConfig *out_cfg) {
    hwsiGuarded([&] { return hedgehogwsi::defaultPresenterConfig(out_cfg); });
}

HwsiResult hwsi_presenter_create(const HwsiPresenterConfig *cfg, HwsiPresenter **out_presenter) {
    return hwsiGuarded([&] {
        const auto result = hedgehogwsi::validatePresenterCreate(cfg, out_presenter);
        return result == HWSI_OK ? HWSI_ERROR_UNSUPPORTED : result;
    });
}

void hwsi_presenter_destroy(HwsiPresenter *) {
    hwsiGuarded([] { return HWSI_OK; });
}

HwsiResult hwsi_presenter_resize(HwsiPresenter *, uint32_t, uint32_t) {
    return hwsiGuarded([] { return HWSI_ERROR_UNSUPPORTED; });
}

HwsiResult hwsi_presenter_acquire_slot(HwsiPresenter *, uint64_t, HwsiPresenterSlot *) {
    return hwsiGuarded([] { return HWSI_ERROR_UNSUPPORTED; });
}

HwsiResult hwsi_presenter_submit_slot(HwsiPresenter *, uint32_t, uint64_t, void *, uint64_t, uint64_t) {
    return hwsiGuarded([] { return HWSI_ERROR_UNSUPPORTED; });
}

HwsiResult hwsi_presenter_notify_slot_ready(HwsiPresenter *, uint32_t, uint64_t, uint64_t) {
    return hwsiGuarded([] { return HWSI_ERROR_UNSUPPORTED; });
}

HwsiResult hwsi_presenter_drain(HwsiPresenter *, uint64_t) {
    return hwsiGuarded([] { return HWSI_ERROR_UNSUPPORTED; });
}

uint32_t hwsi_presenter_take_receipts(HwsiPresenter *, HwsiPresentReceipt *, uint32_t) {
    hwsiGuarded([] { return HWSI_OK; });
    return 0;
}

HwsiResult hwsi_presenter_get_stats(const HwsiPresenter *presenter, HwsiPresenterStats *out_stats) {
    return hwsiGuarded([&] {
        return presenter ? hedgehogwsi::copyPresenterStats(nullptr, out_stats) : HWSI_ERROR_INVALID_ARGUMENT;
    });
}

} // extern "C"
