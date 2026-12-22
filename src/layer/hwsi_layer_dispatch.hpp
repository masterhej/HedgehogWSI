#ifndef HEDGEHOGWSI_LAYER_DISPATCH_HPP
#define HEDGEHOGWSI_LAYER_DISPATCH_HPP

#include "hedgehogwsi/hwsi_pacer.h"

#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

// Pacing and telemetry only. This layer never creates a proxy swapchain,
// never rewrites VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, and never sleeps inside
// acquire unless explicitly enabled for an infinite timeout.

#ifndef VK_AMD_anti_lag
#define VK_AMD_anti_lag 1
#define VK_AMD_ANTI_LAG_SPEC_VERSION 1
#define VK_AMD_ANTI_LAG_EXTENSION_NAME "VK_AMD_anti_lag"

typedef enum VkAntiLagModeAMD {
    VK_ANTI_LAG_MODE_DRIVER_CONTROL_AMD = 0,
    VK_ANTI_LAG_MODE_ON_AMD = 1,
    VK_ANTI_LAG_MODE_OFF_AMD = 2,
    VK_ANTI_LAG_MODE_MAX_ENUM_AMD = 0x7FFFFFFF
} VkAntiLagModeAMD;

typedef enum VkAntiLagStageAMD {
    VK_ANTI_LAG_STAGE_INPUT_AMD = 0,
    VK_ANTI_LAG_STAGE_PRESENT_AMD = 1,
    VK_ANTI_LAG_STAGE_MAX_ENUM_AMD = 0x7FFFFFFF
} VkAntiLagStageAMD;

typedef struct VkPhysicalDeviceAntiLagFeaturesAMD {
    VkStructureType sType;
    void *pNext;
    VkBool32 antiLag;
} VkPhysicalDeviceAntiLagFeaturesAMD;

typedef struct VkAntiLagPresentationInfoAMD {
    VkStructureType sType;
    void *pNext;
    VkAntiLagStageAMD stage;
    uint64_t frameIndex;
} VkAntiLagPresentationInfoAMD;

typedef struct VkAntiLagDataAMD {
    VkStructureType sType;
    const void *pNext;
    VkAntiLagModeAMD mode;
    uint32_t maxFPS;
    const VkAntiLagPresentationInfoAMD *pPresentationInfo;
} VkAntiLagDataAMD;

typedef void(VKAPI_PTR *PFN_vkAntiLagUpdateAMD)(VkDevice device, const VkAntiLagDataAMD *pData);

static constexpr VkStructureType HWSI_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD =
    static_cast<VkStructureType>(1000476000);
static constexpr VkStructureType HWSI_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD =
    static_cast<VkStructureType>(1000476001);
static constexpr VkStructureType HWSI_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD =
    static_cast<VkStructureType>(1000476002);
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD \
    HWSI_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD
#define VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD HWSI_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD
#define VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD HWSI_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD
#endif

namespace hwsi_layer {

inline constexpr const char *kLayerName = "VK_LAYER_HEDGEHOG_macos_latency";
inline constexpr std::size_t kMaxTimingSamples = 4096;

enum class PresentPace : std::uint8_t {
    Fifo = 0,
    Immediate = 1,
    Mailbox = 2,
    Other = 3
};

struct TimingSummary {
    std::uint64_t count = 0;
    std::uint64_t mean_ns = 0;
    std::uint64_t p50_ns = 0;
    std::uint64_t p99_ns = 0;
};

struct TelemetrySnapshot {
    TimingSummary acquire;
    TimingSummary submit;
    TimingSummary present;
    std::uint64_t fifo_frame_count = 0;
    std::uint64_t current_delay_ns = 0;
    std::uint64_t compile_stall_frames = 0;
    std::uint64_t pipeline_compile_total_ns = 0;
};

inline int parse_env_flag(const char *text) {
    if (text == nullptr || text[0] == '\0') {
        return -1;
    }
    if (text[0] == '0') {
        return 0;
    }
    if (text[0] == '1') {
        return 1;
    }
    return -1;
}

inline bool env_flag(const char *name, bool fallback) {
    const int parsed = parse_env_flag(std::getenv(name));
    if (parsed < 0) {
        return fallback;
    }
    return parsed == 1;
}

inline bool pacing_enabled() {
    return env_flag("HEDGEHOGWSI_LAYER_PACING", true);
}

inline bool acquire_pacing_enabled() {
    const char *value = std::getenv("HEDGEHOGWSI_LAYER_ACQUIRE_PACING");
    return value && std::strcmp(value, "1") == 0;
}

inline const char *telemetry_path_env() {
    const char *path = std::getenv("HEDGEHOGWSI_LAYER_TELEMETRY");
    if (path == nullptr || path[0] == '\0') {
        return nullptr;
    }
    return path;
}

inline bool present_mode_is_fifo(VkPresentModeKHR mode) {
    return mode == VK_PRESENT_MODE_FIFO_KHR || mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;
}

inline PresentPace classify_present_mode(VkPresentModeKHR mode) {
    if (present_mode_is_fifo(mode)) {
        return PresentPace::Fifo;
    }
    if (mode == VK_PRESENT_MODE_IMMEDIATE_KHR) {
        return PresentPace::Immediate;
    }
    if (mode == VK_PRESENT_MODE_MAILBOX_KHR) {
        return PresentPace::Mailbox;
    }
    return PresentPace::Other;
}

class TimingSamples {
public:
    void push(std::uint64_t value) {
        std::size_t index = 0;
        if (size_ < kMaxTimingSamples) {
            index = (head_ + size_) % kMaxTimingSamples;
            ++size_;
        } else {
            index = head_;
            head_ = (head_ + 1u) % kMaxTimingSamples;
        }
        values_[index] = value;
        ++total_count_;
    }

    std::vector<std::uint64_t> ordered() const {
        std::vector<std::uint64_t> out;
        out.reserve(size_);
        for (std::size_t i = 0; i < size_; ++i) {
            out.push_back(values_[(head_ + i) % kMaxTimingSamples]);
        }
        return out;
    }

    std::uint64_t total_count() const {
        return total_count_;
    }

private:
    std::array<std::uint64_t, kMaxTimingSamples> values_{};
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    std::uint64_t total_count_ = 0;
};

inline void push_sample(TimingSamples &samples, std::uint64_t value) {
    samples.push(value);
}

inline std::uint64_t mean_ns_of(const std::vector<std::uint64_t> &values) {
    if (values.empty()) {
        return 0;
    }
    long double sum = 0.0L;
    for (std::uint64_t value : values) {
        sum += static_cast<long double>(value);
    }
    const long double mean = sum / static_cast<long double>(values.size());
    return static_cast<std::uint64_t>(std::llround(static_cast<double>(mean)));
}

inline std::uint64_t percentile_sorted(const std::vector<std::uint64_t> &sorted, double fraction) {
    if (sorted.empty()) {
        return 0;
    }
    double rank = std::ceil(fraction * static_cast<double>(sorted.size()));
    if (rank < 1.0) {
        rank = 1.0;
    }
    std::size_t index = static_cast<std::size_t>(rank) - 1u;
    if (index >= sorted.size()) {
        index = sorted.size() - 1u;
    }
    return sorted[index];
}

inline TimingSummary summarize_samples(const std::vector<std::uint64_t> &samples, std::uint64_t total_count) {
    TimingSummary summary;
    summary.count = total_count;
    if (samples.empty()) {
        return summary;
    }
    std::vector<std::uint64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    summary.mean_ns = mean_ns_of(samples);
    summary.p50_ns = percentile_sorted(sorted, 0.50);
    summary.p99_ns = percentile_sorted(sorted, 0.99);
    return summary;
}

inline TimingSummary summarize_samples(const std::vector<std::uint64_t> &samples) {
    return summarize_samples(samples, static_cast<std::uint64_t>(samples.size()));
}

inline std::string json_u64_field(const char *key, std::uint64_t value, bool leading_comma) {
    std::string out;
    if (leading_comma) {
        out.push_back(',');
    }
    out.push_back('"');
    out += key;
    out += "\":";
    out += std::to_string(value);
    return out;
}

inline std::string format_telemetry_json(const TelemetrySnapshot &snap) {
    std::string out = "{";
    out += json_u64_field("acquire_count", snap.acquire.count, false);
    out += json_u64_field("acquire_mean_ns", snap.acquire.mean_ns, true);
    out += json_u64_field("acquire_p50_ns", snap.acquire.p50_ns, true);
    out += json_u64_field("acquire_p99_ns", snap.acquire.p99_ns, true);
    out += json_u64_field("submit_count", snap.submit.count, true);
    out += json_u64_field("submit_mean_ns", snap.submit.mean_ns, true);
    out += json_u64_field("submit_p50_ns", snap.submit.p50_ns, true);
    out += json_u64_field("submit_p99_ns", snap.submit.p99_ns, true);
    out += json_u64_field("present_count", snap.present.count, true);
    out += json_u64_field("present_mean_ns", snap.present.mean_ns, true);
    out += json_u64_field("present_p50_ns", snap.present.p50_ns, true);
    out += json_u64_field("present_p99_ns", snap.present.p99_ns, true);
    out += json_u64_field("fifo_frame_count", snap.fifo_frame_count, true);
    out += json_u64_field("current_delay_ns", snap.current_delay_ns, true);
    out += json_u64_field("compile_stall_frames", snap.compile_stall_frames, true);
    out += json_u64_field("pipeline_compile_total_ns", snap.pipeline_compile_total_ns, true);
    out.push_back('}');
    return out;
}

inline std::string temporary_file_path(const char *path) {
    static std::atomic<std::uint64_t> sequence{0};
    const std::uint64_t id = sequence.fetch_add(1, std::memory_order_relaxed) + 1u;
    return std::string(path) + ".tmp." + std::to_string(hwsi_now_ns()) + "." + std::to_string(id);
}

inline bool write_text_file(const char *path, const std::string &text) {
    if (path == nullptr) {
        return false;
    }
    const std::string temporary = temporary_file_path(path);
    bool written = false;
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (output) {
            output << text;
            output.flush();
            written = static_cast<bool>(output);
        }
    }
    if (!written) {
        std::remove(temporary.c_str());
        return false;
    }
    if (std::rename(temporary.c_str(), path) != 0) {
        std::remove(temporary.c_str());
        return false;
    }
    return true;
}

inline void *dispatch_key(const void *object) {
    if (object == nullptr) {
        return nullptr;
    }
    void *table = nullptr;
    std::memcpy(&table, object, sizeof(table));
    if (table == nullptr) {
        return const_cast<void *>(object);
    }
    return table;
}

class PacerSession {
public:
    PacerSession() {
        HwsiPacerConfig config{};
        hwsi_pacer_default_config(&config);
        if (hwsi_pacer_create(&config, &pacer_) != HWSI_OK) {
            pacer_ = nullptr;
        }
    }

    PacerSession(const PacerSession &) = delete;
    PacerSession &operator=(const PacerSession &) = delete;

    ~PacerSession() {
        hwsi_pacer_destroy(pacer_);
        pacer_ = nullptr;
    }

    void set_present_mode(VkPresentModeKHR mode) {
        std::lock_guard<std::mutex> lock(mu_);
        pending_pipeline_compile_ns_ = 0;
        mode_ = mode;
        pace_ = classify_present_mode(mode);
        fifo_ = pace_ == PresentPace::Fifo;
        if (pacer_ != nullptr) {
            hwsi_pacer_reset(pacer_);
        }
    }

    VkPresentModeKHR present_mode() const {
        std::lock_guard<std::mutex> lock(mu_);
        return mode_;
    }

    PresentPace present_pace() const {
        std::lock_guard<std::mutex> lock(mu_);
        return pace_;
    }

    bool is_fifo() const {
        std::lock_guard<std::mutex> lock(mu_);
        return fifo_;
    }

    void note_acquire_wait_ns(std::uint64_t ns) {
        std::lock_guard<std::mutex> lock(mu_);
        push_sample(acquire_, ns);
        last_acquire_ns_ = ns;
    }

    void note_submit_block_ns(std::uint64_t ns) {
        std::lock_guard<std::mutex> lock(mu_);
        push_sample(submit_, ns);
        last_submit_ns_ = std::max(last_submit_ns_, ns);
    }

    void note_pipeline_compile_ns(std::uint64_t ns) {
        std::lock_guard<std::mutex> lock(mu_);
        pending_pipeline_compile_ns_ += std::min(ns, UINT64_MAX - pending_pipeline_compile_ns_);
    }

    void note_present_block_ns(std::uint64_t ns, bool is_fifo) {
        HwsiFrameFeedback feedback{};
        HwsiPacer *pacer = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            push_sample(present_, ns);
            fifo_ = is_fifo;
            if (is_fifo) {
                ++fifo_frames_;
            }
            feedback.struct_size = static_cast<std::uint32_t>(sizeof(HwsiFrameFeedback));
            feedback.frame_id = ++frame_index_;
            feedback.acquire_wait_ns = last_acquire_ns_;
            feedback.submit_block_ns = std::max(last_submit_ns_, ns);
            feedback.is_fifo = is_fifo;
            feedback.pipeline_compile_ns = pending_pipeline_compile_ns_;
            pending_pipeline_compile_ns_ = 0;
            pacer = pacer_;
            last_acquire_ns_ = 0;
            last_submit_ns_ = 0;
        }
        if (pacer != nullptr) {
            hwsi_pacer_observe_frame(pacer, &feedback);
        }
    }

    // Mirrors vkAntiLagUpdateAMD: sleep only for the input stage when pacing is on.
    std::uint64_t on_anti_lag_update(const VkAntiLagDataAMD *data) {
        if (!pacing_enabled()) {
            return 0;
        }
        if (data == nullptr || data->sType != VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD ||
            data->pPresentationInfo == nullptr) {
            return 0;
        }
        if (data->pPresentationInfo->sType != VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD ||
            data->pPresentationInfo->stage != VK_ANTI_LAG_STAGE_INPUT_AMD) {
            return 0;
        }
        if (data->mode == VK_ANTI_LAG_MODE_OFF_AMD) {
            return 0;
        }
        return wait_for_input_delay();
    }

    void cancel_wait() {
        hwsi_pacer_cancel_wait(pacer_);
    }

    void discard_pending_frame() {
        std::lock_guard<std::mutex> lock(mu_);
        last_acquire_ns_ = 0;
        last_submit_ns_ = 0;
        pending_pipeline_compile_ns_ = 0;
    }

    // Never use any of the application's finite timeout budget for pacing.
    std::uint64_t maybe_acquire_pace(std::uint64_t timeout) {
        if (timeout != UINT64_MAX || !pacing_enabled() || !acquire_pacing_enabled()) {
            return 0;
        }
        return wait_for_input_delay();
    }

    TelemetrySnapshot snapshot() const {
        std::vector<std::uint64_t> acquire;
        std::vector<std::uint64_t> submit;
        std::vector<std::uint64_t> present;
        std::uint64_t acquire_count = 0;
        std::uint64_t submit_count = 0;
        std::uint64_t present_count = 0;
        TelemetrySnapshot snap;
        {
            std::lock_guard<std::mutex> lock(mu_);
            acquire = acquire_.ordered();
            submit = submit_.ordered();
            present = present_.ordered();
            acquire_count = acquire_.total_count();
            submit_count = submit_.total_count();
            present_count = present_.total_count();
            snap.fifo_frame_count = fifo_frames_;
            HwsiPacerTelemetry telemetry{};
            telemetry.struct_size = sizeof(telemetry);
            if (hwsi_pacer_get_telemetry(pacer_, &telemetry) == HWSI_OK) {
                snap.current_delay_ns = telemetry.current_delay_ns;
                snap.compile_stall_frames = telemetry.compile_stall_frames;
                snap.pipeline_compile_total_ns = telemetry.total_pipeline_compile_ns;
            }
        }
        snap.acquire = summarize_samples(acquire, acquire_count);
        snap.submit = summarize_samples(submit, submit_count);
        snap.present = summarize_samples(present, present_count);
        return snap;
    }

    bool flush_telemetry_from_env() const {
        const char *path = telemetry_path_env();
        if (path == nullptr) {
            return false;
        }
        return write_text_file(path, format_telemetry_json(snapshot()));
    }

private:
    std::uint64_t wait_for_input_delay() {
        HwsiPacer *pacer = nullptr;
        {
            std::lock_guard<std::mutex> lock(mu_);
            pacer = pacer_;
        }
        if (pacer == nullptr) {
            return 0;
        }
        std::uint64_t slept = 0;
        hwsi_pacer_wait_before_input(pacer, &slept);
        return slept;
    }

    mutable std::mutex mu_;
    HwsiPacer *pacer_ = nullptr;
    VkPresentModeKHR mode_ = VK_PRESENT_MODE_IMMEDIATE_KHR;
    PresentPace pace_ = PresentPace::Immediate;
    bool fifo_ = false;
    std::uint64_t last_acquire_ns_ = 0;
    std::uint64_t last_submit_ns_ = 0;
    std::uint64_t pending_pipeline_compile_ns_ = 0;
    std::uint64_t fifo_frames_ = 0;
    std::uint64_t frame_index_ = 0;
    TimingSamples acquire_;
    TimingSamples submit_;
    TimingSamples present_;
};

} // namespace hwsi_layer

#endif /* HEDGEHOGWSI_LAYER_DISPATCH_HPP */
