#pragma once

#include "hedgehogwsi/hwsi_presenter.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace hedgehogwsi {

// Platform-neutral ownership state machine for an N-slot (N >= 4) asynchronous
// latest-completed-frame presenter. Guarantees:
//   1. Steady-state producer never waits on display nextDrawable().
//   2. A slot is never handed back to acquire while still being presented/blitted.
//   3. Superseded completed frames retire cleanly with explicit present receipts
//      (so Vulkan VK_KHR_present_wait / maintenance1 fences never deadlock).
//   4. Resize bumps generation so stale in-flight or ready slots are dropped cleanly.
//   5. Drain and shutdown always complete within finite timeout without hanging.
class RingState {
public:
    enum class SlotState : std::uint8_t {
        Free = 0,
        Acquired = 1,
        Submitted = 2,
        ReadyLatest = 3,
        Presenting = 4
    };

    struct SlotInfo {
        SlotState state = SlotState::Free;
        std::uint64_t generation = 1;
        std::uint64_t present_id = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };

    struct ClaimedFrame {
        std::uint32_t slot_index = 0;
        std::uint64_t generation = 0;
        std::uint64_t present_id = 0;
        std::uint32_t width = 0;
        std::uint32_t height = 0;
    };

    RingState(std::uint32_t slot_count, std::uint32_t width, std::uint32_t height);

    HwsiResult acquireSlot(std::uint64_t timeout_ns,
                          std::uint32_t &out_slot_index,
                          std::uint64_t &out_generation,
                          std::uint32_t &out_width,
                          std::uint32_t &out_height);

    // Marks an acquired slot as submitted to GPU (still rendering).
    HwsiResult markSubmitted(std::uint32_t slot_index,
                            std::uint64_t generation,
                            std::uint64_t present_id);

    // Publishes a completed slot as the latest ready frame. If another ready slot
    // was waiting unpresented, it is superseded and immediately retired with a receipt.
    HwsiResult markRenderCompleted(std::uint32_t slot_index,
                                  std::uint64_t generation,
                                  std::uint64_t present_id);

    // Blocks presenter thread until at least one fresh ready frame exists, shutdown
    // begins, or timeout_ns elapses. Returns HWSI_OK when work is available.
    HwsiResult waitForReadyFrame(std::uint64_t timeout_ns);

    // Called AFTER nextDrawable() returns so the presenter always grabs the freshest
    // completed frame matching the current generation (dropping stale-generation frames).
    bool claimFreshestReady(ClaimedFrame &out_frame);

    // GPU completion ends texture ownership independently of display feedback.
    bool releasePresentingSlot(std::uint32_t slot_index, std::uint64_t generation,
                               std::uint64_t present_id);
    // Caller emits at most once per frame, even if the slot has been reused.
    void recordPresentReceipt(std::uint64_t generation, std::uint64_t present_id,
                              std::uint64_t presented_time_ns, std::uint64_t acquire_wait_ns,
                              std::uint64_t present_gpu_ns, bool was_dropped);

    // Releases a presenting slot after the presentation blit finishes and records receipt.
    void finishPresenting(std::uint32_t slot_index,
                          std::uint64_t generation,
                          std::uint64_t present_id,
                          std::uint64_t presented_time_ns,
                          std::uint64_t acquire_wait_ns,
                          std::uint64_t present_gpu_ns,
                          bool was_dropped);

    // Records a nil drawable timeout event without leaking slot ownership.
    void recordNilDrawable(std::uint64_t acquire_wait_ns);

    // Increments generation, updates target dimensions, and retires stale ready frames.
    std::uint64_t resize(std::uint32_t width, std::uint32_t height);

    // Waits up to timeout_ns for all active slots (Acquired/Submitted/ReadyLatest/Presenting)
    // to clear, even after requestShutdown(). Returns HWSI_OK when drained or HWSI_TIMEOUT.
    HwsiResult drain(std::uint64_t timeout_ns);

    // Wakes all waiters so presenter/producer threads exit cleanly.
    void requestShutdown();
    bool isShuttingDown() const;

    std::uint32_t takeReceipts(HwsiPresentReceipt *out_receipts, std::uint32_t max_count);
    HwsiPresenterStats stats() const;
    std::uint32_t slotCount() const noexcept;

private:
    bool releasePresentingSlotLocked(std::uint32_t slot_index, std::uint64_t generation,
                                     std::uint64_t present_id);
    void recordPresentReceiptLocked(std::uint64_t generation, std::uint64_t present_id,
                                    std::uint64_t presented_time_ns, std::uint64_t acquire_wait_ns,
                                    std::uint64_t present_gpu_ns, bool was_dropped);
    void pushReceiptLocked(const HwsiPresentReceipt &receipt);
    int findFreeSlotLocked() const;
    bool allWorkDrainedLocked() const;

    mutable std::mutex mu_;
    std::condition_variable cv_producer_;
    std::condition_variable cv_presenter_;
    std::condition_variable cv_drain_;

    std::vector<SlotInfo> slots_;
    int latest_slot_ = -1;
    std::uint64_t generation_ = 1;
    // Survives claims and unnumbered completions until the next resize.
    std::uint64_t highest_accepted_present_id_ = 0;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    bool shutting_down_ = false;

    std::deque<HwsiPresentReceipt> receipts_;
    HwsiPresenterStats stats_{};
};

} // namespace hedgehogwsi
