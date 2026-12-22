#include "hedgehogwsi/hwsi_common.h"
#include "hedgehogwsi/hwsi_input.h"
#include "hedgehogwsi/hwsi_pacer.h"
#include "hedgehogwsi/hwsi_presenter.h"

_Static_assert(HWSI_PRESENT_MODE_FIFO_DIRECT == 0, "Preserve the FIFO ABI value");
_Static_assert(offsetof(HwsiPresenterStats, struct_size) == 0, "Size must lead the stats prefix");

struct StatsV05 {
    uint32_t struct_size;
    uint64_t counters[7];
};

#define CHECK_COUNTER(field, index)                                                                       \
    _Static_assert(_Generic(((HwsiPresenterStats *)0)->field, uint64_t: 1, default: 0),                  \
                   "Expected uint64_t for " #field);                                                     \
    _Static_assert(offsetof(HwsiPresenterStats, field) ==                                                 \
                       offsetof(struct StatsV05, counters) + (index) * sizeof(uint64_t),                  \
                   "Unexpected offset for " #field)

CHECK_COUNTER(generation, 0);
CHECK_COUNTER(frames_submitted, 1);
CHECK_COUNTER(frames_presented, 2);
CHECK_COUNTER(frames_superseded, 3);
CHECK_COUNTER(frames_dropped, 4);
CHECK_COUNTER(nil_drawables, 5);
CHECK_COUNTER(last_acquire_wait_ns, 6);
_Static_assert(offsetof(HwsiPresenterStats, last_presented_time_ns) == sizeof(struct StatsV05),
               "Append timing after the v0.5 prefix");
CHECK_COUNTER(last_presented_time_ns, 7);
CHECK_COUNTER(last_displayed_interval_ns, 8);
CHECK_COUNTER(displayed_interval_count, 9);
CHECK_COUNTER(total_displayed_interval_ns, 10);
CHECK_COUNTER(max_displayed_interval_ns, 11);
CHECK_COUNTER(last_present_gpu_ns, 12);
CHECK_COUNTER(present_gpu_samples, 13);
CHECK_COUNTER(total_present_gpu_ns, 14);
CHECK_COUNTER(ring_vram_bytes, 15);
#undef CHECK_COUNTER

int main(void) {
    HwsiPresenterConfig cfg = {.struct_size = sizeof(HwsiPresenterConfig), .enable_presented_telemetry = true};
    return cfg.enable_presented_telemetry ? 0 : 1;
}
