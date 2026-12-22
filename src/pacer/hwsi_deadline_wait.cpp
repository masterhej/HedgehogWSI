#include "hedgehogwsi/hwsi_common.h"

#include <chrono>
#include <cstdint>

#if defined(__APPLE__)
#  include <mach/mach_time.h>
#else
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  include <cerrno>
#  include <ctime>
#endif

namespace {

#if !defined(__APPLE__)
constexpr std::uint64_t kNsPerSecond = 1'000'000'000ull;
#endif

#if defined(__APPLE__)
std::uint64_t ns_to_mach_ticks(std::uint64_t ns) {
    static const mach_timebase_info_data_t timebase = [] {
        mach_timebase_info_data_t info{};
        (void)mach_timebase_info(&info);
        return info;
    }();

    if (timebase.numer == 0u || timebase.denom == 0u) {
        return ns;
    }
    const long double ticks = static_cast<long double>(ns) *
                              static_cast<long double>(timebase.denom) /
                              static_cast<long double>(timebase.numer);
    const long double max_ticks = static_cast<long double>(UINT64_MAX / 2u);
    if (ticks >= max_ticks) {
        return UINT64_MAX / 2u;
    }
    const std::uint64_t whole_ticks = static_cast<std::uint64_t>(ticks);
    return whole_ticks == 0u ? 1u : whole_ticks;
}
#endif

} // namespace

extern "C" {

std::uint64_t hwsi_now_ns(void) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

std::uint64_t hwsi_sleep_until_ns(std::uint64_t deadline_ns) {
#if defined(__APPLE__)
    for (;;) {
        const std::uint64_t now_ns = hwsi_now_ns();
        if (now_ns >= deadline_ns) {
            return now_ns;
        }
        const std::uint64_t wait_ticks = ns_to_mach_ticks(deadline_ns - now_ns);
        const std::uint64_t mach_now = mach_absolute_time();
        const std::uint64_t headroom = UINT64_MAX - mach_now;
        const std::uint64_t mach_deadline =
            wait_ticks > headroom ? UINT64_MAX : mach_now + wait_ticks;
        mach_wait_until(mach_deadline);
    }
#else
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(deadline_ns / kNsPerSecond);
    ts.tv_nsec = static_cast<long>(deadline_ns % kNsPerSecond);

    for (;;) {
        const int rc = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
        if (rc != EINTR) {
            break;
        }
    }
    return hwsi_now_ns();
#endif
}

const char *hwsi_result_string(HwsiResult result) {
    switch (result) {
    case HWSI_OK:
        return "HWSI_OK";
    case HWSI_TIMEOUT:
        return "HWSI_TIMEOUT";
    case HWSI_SUBOPTIMAL:
        return "HWSI_SUBOPTIMAL";
    case HWSI_OUT_OF_DATE:
        return "HWSI_OUT_OF_DATE";
    case HWSI_ERROR_INVALID_ARGUMENT:
        return "HWSI_ERROR_INVALID_ARGUMENT";
    case HWSI_ERROR_UNSUPPORTED:
        return "HWSI_ERROR_UNSUPPORTED";
    case HWSI_ERROR_OUT_OF_MEMORY:
        return "HWSI_ERROR_OUT_OF_MEMORY";
    case HWSI_ERROR_INVALID_STATE:
        return "HWSI_ERROR_INVALID_STATE";
    case HWSI_ERROR_CANCELLED:
        return "HWSI_ERROR_CANCELLED";
    case HWSI_ERROR_DEVICE_LOST:
        return "HWSI_ERROR_DEVICE_LOST";
    case HWSI_ERROR_INTERNAL:
        return "HWSI_ERROR_INTERNAL";
    default:
        return "HWSI_ERROR_UNKNOWN";
    }
}

} // extern "C"
