#ifndef HEDGEHOGWSI_COMMON_H
#define HEDGEHOGWSI_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HWSI_VERSION_MAJOR 0u
#define HWSI_VERSION_MINOR 6u
#define HWSI_VERSION_PATCH 0u

#if defined(_WIN32)
#  if defined(HWSI_BUILDING_SHARED)
#    define HWSI_API __declspec(dllexport)
#  elif defined(HWSI_USING_SHARED)
#    define HWSI_API __declspec(dllimport)
#  else
#    define HWSI_API
#  endif
#elif defined(__GNUC__) || defined(__clang__)
#  define HWSI_API __attribute__((visibility("default")))
#else
#  define HWSI_API
#endif

typedef enum HwsiResult {
    HWSI_OK = 0,
    HWSI_TIMEOUT = 1,
    HWSI_SUBOPTIMAL = 2,
    HWSI_OUT_OF_DATE = 3,
    HWSI_ERROR_INVALID_ARGUMENT = -1,
    HWSI_ERROR_UNSUPPORTED = -2,
    HWSI_ERROR_OUT_OF_MEMORY = -3,
    HWSI_ERROR_INVALID_STATE = -4,
    HWSI_ERROR_CANCELLED = -5,
    HWSI_ERROR_DEVICE_LOST = -6,
    HWSI_ERROR_INTERNAL = -7,
    HWSI_RESULT_MAX_ENUM = 0x7FFFFFFF
} HwsiResult;

typedef enum HwsiPixelFormat {
    HWSI_PIXEL_FORMAT_BGRA8_UNORM = 0,
    HWSI_PIXEL_FORMAT_BGRA8_UNORM_SRGB = 1,
    HWSI_PIXEL_FORMAT_RGBA16_FLOAT = 2,
    HWSI_PIXEL_FORMAT_RGB10A2_UNORM = 3,
    HWSI_PIXEL_FORMAT_MAX_ENUM = 0x7FFFFFFF
} HwsiPixelFormat;

/* Returns monotonic steady timestamp in nanoseconds. */
HWSI_API uint64_t hwsi_now_ns(void);

/* Sleeps until absolute steady timestamp `deadline_ns` using high-precision OS wait.
 * Returns actual wake timestamp in nanoseconds. */
HWSI_API uint64_t hwsi_sleep_until_ns(uint64_t deadline_ns);

/* Human-readable static string for an HwsiResult code. */
HWSI_API const char *hwsi_result_string(HwsiResult result);

#ifdef __cplusplus
}
#endif

#endif /* HEDGEHOGWSI_COMMON_H */
