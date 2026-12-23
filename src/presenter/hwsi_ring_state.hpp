#pragma once

#include "hedgehogwsi/hwsi_presenter.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace hedgehogwsi {

// All presenter ABI functions use the same exception translation. Count and
// void functions keep their neutral return value if the operation fails.
template <typename F> static HwsiResult hwsiGuarded(F &&operation) noexcept {
    try {
#ifdef __OBJC__
        @try {
            return std::forward<F>(operation)();
        } @catch (id exception) {
            (void)exception;
            return HWSI_ERROR_INTERNAL;
        }
#else
        return std::forward<F>(operation)();
#endif
    } catch (const std::bad_alloc &) {
        return HWSI_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return HWSI_ERROR_INTERNAL;
    }
}

HwsiResult defaultPresenterConfig(HwsiPresenterConfig *out);
HwsiResult validatePresenterCreate(const HwsiPresenterConfig *cfg, HwsiPresenter **out);
HwsiResult copyPresenterStats(const HwsiPresenterStats *snapshot, HwsiPresenterStats *out);
std::uint32_t chooseBudgetedSlotCount(std::uint32_t requested, std::uint32_t width, std::uint32_t height,
                                      std::uint32_t bytes_per_pixel, std::uint64_t recommended_max_working_set_bytes);

struct SubmissionKey {
    std::uint32_t slot = 0;
    std::uint64_t generation = 0;
    std::uint64_t serial = 0;

    bool operator==(const SubmissionKey &) const = default;
};

// The current generation owns one reference. Each active slot holds one
// more until GPU release. Resize drops only the current-generation reference.
struct TextureGeneration {
    virtual ~TextureGeneration() = default;
    virtual void *texture(std::uint32_t index) const noexcept = 0;
};

struct SlotWait;

// Platform-neutral state of the asynchronous latest-completed-frame presenter.
// Neither drawable acquisition nor display feedback holds the producer lock.
class RingState {
public:
    static constexpr std::size_t kReceiptCapacity = 256;

    struct ClaimedFrame {
        SubmissionKey key;
        std::uint64_t present_id = 0;
        std::shared_ptr<TextureGeneration> textures;
        std::shared_ptr<SlotWait> wait;
    };

    RingState(std::uint32_t slot_count, std::uint32_t width, std::uint32_t height,
              std::shared_ptr<TextureGeneration> textures = nullptr, bool telemetry = true,
              std::uint32_t bytes_per_pixel = 4);

    HwsiResult acquireSlot(std::uint64_t timeout_ns, HwsiPresenterSlot &out);
    HwsiResult markSubmitted(std::uint32_t owner, std::uint64_t generation, std::uint64_t present_id,
                             SubmissionKey &key, std::shared_ptr<SlotWait> wait = nullptr);
    HwsiResult notifySlotReady(std::uint32_t owner, std::uint64_t generation, std::uint64_t present_id);
    HwsiResult markRenderCompleted(SubmissionKey key);
    void cancelSubmission(SubmissionKey key);

    HwsiResult waitForReadyFrame(std::uint64_t timeout_ns, std::uint64_t *generation = nullptr);
    // Claim after nextDrawable returns, so a newer completion can supersede
    // the original frame within the same drawable generation.
    bool claimFreshestReady(ClaimedFrame &out_frame, std::uint64_t drawable_generation = 0);
    bool prepareForCommit(SubmissionKey key);

    // GPU completion and display feedback can arrive in either order.
    bool releasePresentingSlot(SubmissionKey key, std::uint64_t present_gpu_ns = 0);
    void recordPresentReceipt(SubmissionKey key, std::uint64_t presented_time_ns, std::uint64_t acquire_wait_ns,
                              std::uint64_t present_gpu_ns, bool was_dropped);
    void finishPresenting(SubmissionKey key, std::uint64_t presented_time_ns, std::uint64_t acquire_wait_ns,
                          std::uint64_t present_gpu_ns, bool was_dropped);
    void recordNilDrawable(std::uint64_t acquire_wait_ns);

    std::uint64_t resize(std::uint32_t width, std::uint32_t height,
                         std::shared_ptr<TextureGeneration> textures = nullptr);
    // Drain waits for texture ownership only. Close also settles all feedback.
    HwsiResult drain(std::uint64_t timeout_ns);
    void requestShutdown(std::chrono::steady_clock::time_point deadline = {});
    bool isShuttingDown() const;
    bool callbacksValid() const;

    std::uint32_t takeReceipts(HwsiPresentReceipt *out_receipts, std::uint32_t max_count);
    HwsiPresenterStats stats() const;
    std::uint32_t slotCount() const noexcept;

private:
    enum class SlotState { Free, Acquired, Submitted, ReadyLatest, Presenting };

    struct SlotInfo {
        SlotState state = SlotState::Free;
        std::uint32_t owner = 0;
        SubmissionKey key;
        std::uint64_t present_id = 0;
        std::shared_ptr<TextureGeneration> textures;
        std::shared_ptr<SlotWait> wait;
    };

    // Reservations outlive slot reuse if a drawable reports presentation late.
    struct Reservation {
        SubmissionKey key;
        std::uint64_t present_id = 0;
        bool presenting = false;
        bool gpu_recorded = false;
        std::uint64_t present_gpu_ns = 0;
        std::optional<HwsiPresentReceipt> early_feedback{};
    };

    SlotInfo *findFreeSlotLocked();
    SlotInfo *findOwnerLocked(std::uint32_t owner, std::uint64_t generation);
    bool matchesLocked(SubmissionKey key, SlotState state) const;
    bool allWorkDrainedLocked() const;
    // A transition retires at most one slot. Its last Metal references
    // must be destroyed by the caller after dropping mu_.
    void releaseSlotLocked(SlotInfo &slot, SlotInfo &retired);
    HwsiResult markSubmittedLocked(SlotInfo &slot, std::uint64_t present_id);
    HwsiResult completeLocked(SubmissionKey key, SlotInfo &retired);
    void supersedeLocked(SlotInfo &slot, SlotInfo &retired);
    void retireLatestLocked(SlotInfo &retired);
    bool releasePresentingSlotLocked(SubmissionKey key, SlotInfo &retired, std::uint64_t present_gpu_ns);
    void recordGpuLocked(Reservation &entry, std::uint64_t present_gpu_ns);
    void recordDisplayLocked(const HwsiPresentReceipt &receipt);
    void updateRingBytesLocked();
    void recordPresentReceiptLocked(SubmissionKey key, std::uint64_t presented_time_ns,
                                    std::uint64_t acquire_wait_ns, std::uint64_t present_gpu_ns,
                                    bool was_dropped);
    Reservation *reservationLocked(SubmissionKey key);
    void reapOldestReleasedLocked();
    void retireLocked(Reservation &reservation);
    void pushReceiptLocked(Reservation &reservation, HwsiPresentReceipt receipt);

    mutable std::mutex mu_;
    std::condition_variable cv_producer_;
    std::condition_variable cv_presenter_;
    std::condition_variable cv_drain_;

    const std::uint32_t slot_count_;
    std::vector<SlotInfo> slots_;
    SlotInfo *latest_ = nullptr;
    std::uint64_t generation_ = 1;
    std::uint64_t next_owner_ = 0;
    std::uint64_t serial_ = 0;
    std::uint64_t highest_accepted_present_id_ = 0;
    std::uint32_t width_;
    std::uint32_t height_;
    const std::uint32_t bytes_per_pixel_;
    std::uint64_t last_displayed_anchor_ns_ = 0;
    std::shared_ptr<TextureGeneration> textures_;
    bool telemetry_;
    bool shutting_down_ = false;
    bool callbacks_valid_ = true;

    std::array<Reservation, kReceiptCapacity> reservations_{};
    std::array<HwsiPresentReceipt, kReceiptCapacity> receipts_{};
    std::size_t reserved_ = 0;
    std::size_t queued_ = 0;
    std::size_t head_ = 0;
    HwsiPresenterStats stats_{};
};

} // namespace hedgehogwsi
