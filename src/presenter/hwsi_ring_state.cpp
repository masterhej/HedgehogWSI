#include "presenter/hwsi_ring_state.hpp"

#include <algorithm>
#include <cstdint>

namespace hedgehogwsi {

namespace {

constexpr std::uint32_t kMinimumSlotCount = 4u;
constexpr std::uint64_t kMaxWaitNs = static_cast<std::uint64_t>(INT64_MAX / 2);

std::chrono::nanoseconds bounded_ns(std::uint64_t timeout_ns) {
    if (timeout_ns > kMaxWaitNs) {
        timeout_ns = kMaxWaitNs;
    }
    return std::chrono::nanoseconds(static_cast<std::chrono::nanoseconds::rep>(timeout_ns));
}

bool valid_slot_index(std::uint32_t slot_index, std::size_t slot_count) {
    return slot_index < slot_count;
}

HwsiPresentReceipt make_retirement_receipt(std::uint64_t present_id, std::uint64_t generation) {
    HwsiPresentReceipt receipt{};
    receipt.present_id = present_id;
    receipt.generation = generation;
    receipt.presented_time_ns = 0u;
    receipt.acquire_wait_ns = 0u;
    receipt.present_gpu_ns = 0u;
    receipt.was_superseded = true;
    receipt.was_dropped = false;
    return receipt;
}

void release_slot(RingState::SlotInfo &slot) {
    slot.state = RingState::SlotState::Free;
    slot.present_id = 0u;
}

} // namespace

RingState::RingState(std::uint32_t slot_count, std::uint32_t width, std::uint32_t height)
    : slots_(std::max(slot_count, kMinimumSlotCount)), width_(width), height_(height) {
    for (SlotInfo &slot : slots_) {
        slot.generation = generation_;
        slot.width = width_;
        slot.height = height_;
    }
    stats_.struct_size = static_cast<std::uint32_t>(sizeof(HwsiPresenterStats));
    stats_.generation = generation_;
}

void RingState::pushReceiptLocked(const HwsiPresentReceipt &receipt) {
    receipts_.push_back(receipt);
}

int RingState::findFreeSlotLocked() const {
    for (std::size_t i = 0; i < slots_.size(); ++i) {
        if (slots_[i].state == SlotState::Free) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool RingState::allWorkDrainedLocked() const {
    for (const SlotInfo &slot : slots_) {
        if (slot.state == SlotState::Acquired || slot.state == SlotState::Submitted ||
            slot.state == SlotState::ReadyLatest || slot.state == SlotState::Presenting) {
            return false;
        }
    }
    return true;
}

HwsiResult RingState::acquireSlot(std::uint64_t timeout_ns,
                                 std::uint32_t &out_slot_index,
                                 std::uint64_t &out_generation,
                                 std::uint32_t &out_width,
                                 std::uint32_t &out_height) {
    std::unique_lock<std::mutex> lock(mu_);
    const auto available = [this] {
        return shutting_down_ || findFreeSlotLocked() >= 0;
    };
    const bool satisfied = cv_producer_.wait_for(lock, bounded_ns(timeout_ns), available);
    if (!satisfied) {
        return shutting_down_ ? HWSI_ERROR_CANCELLED : HWSI_TIMEOUT;
    }
    if (shutting_down_) {
        return HWSI_ERROR_CANCELLED;
    }

    const int slot_index = findFreeSlotLocked();
    if (slot_index < 0) {
        return HWSI_TIMEOUT;
    }
    SlotInfo &slot = slots_[static_cast<std::size_t>(slot_index)];
    slot.state = SlotState::Acquired;
    slot.generation = generation_;
    slot.present_id = 0u;
    slot.width = width_;
    slot.height = height_;

    out_slot_index = static_cast<std::uint32_t>(slot_index);
    out_generation = generation_;
    out_width = width_;
    out_height = height_;
    return HWSI_OK;
}

HwsiResult RingState::markSubmitted(std::uint32_t slot_index,
                                   std::uint64_t generation,
                                   std::uint64_t present_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!valid_slot_index(slot_index, slots_.size())) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    SlotInfo &slot = slots_[slot_index];
    if (slot.state != SlotState::Acquired) {
        return HWSI_ERROR_INVALID_STATE;
    }
    if (generation != slot.generation) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    slot.present_id = present_id;
    slot.state = SlotState::Submitted;
    ++stats_.frames_submitted;
    return HWSI_OK;
}

HwsiResult RingState::markRenderCompleted(std::uint32_t slot_index,
                                         std::uint64_t generation,
                                         std::uint64_t present_id) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!valid_slot_index(slot_index, slots_.size())) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    SlotInfo &slot = slots_[slot_index];
    if (slot.state != SlotState::Submitted) {
        return HWSI_ERROR_INVALID_STATE;
    }
    if (generation != slot.generation) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }

    slot.present_id = present_id;
    if (generation != generation_) {
        pushReceiptLocked(make_retirement_receipt(present_id, generation));
        ++stats_.frames_superseded;
        release_slot(slot);
        cv_producer_.notify_one();
        cv_drain_.notify_all();
        return HWSI_OUT_OF_DATE;
    }
    if (shutting_down_) {
        pushReceiptLocked(make_retirement_receipt(present_id, generation));
        ++stats_.frames_superseded;
        release_slot(slot);
        cv_producer_.notify_one();
        cv_drain_.notify_all();
        return HWSI_ERROR_CANCELLED;
    }

    if (present_id != 0u && present_id <= highest_accepted_present_id_) {
        pushReceiptLocked(make_retirement_receipt(present_id, generation));
        ++stats_.frames_superseded;
        release_slot(slot);
        cv_producer_.notify_one();
        cv_drain_.notify_all();
        return HWSI_OK;
    }

    if (latest_slot_ >= 0 && latest_slot_ != static_cast<int>(slot_index)) {
        const std::size_t old_index = static_cast<std::size_t>(latest_slot_);
        SlotInfo &old_slot = slots_[old_index];
        if (old_slot.state == SlotState::ReadyLatest) {
            const HwsiPresentReceipt receipt =
                make_retirement_receipt(old_slot.present_id, old_slot.generation);
            pushReceiptLocked(receipt);
            ++stats_.frames_superseded;
            release_slot(old_slot);
            cv_producer_.notify_one();
        }
        latest_slot_ = -1;
    }

    highest_accepted_present_id_ = std::max(highest_accepted_present_id_, present_id);
    slot.state = SlotState::ReadyLatest;
    latest_slot_ = static_cast<int>(slot_index);
    cv_presenter_.notify_one();
    return HWSI_OK;
}

HwsiResult RingState::waitForReadyFrame(std::uint64_t timeout_ns) {
    std::unique_lock<std::mutex> lock(mu_);
    const auto ready = [this] {
        return shutting_down_ ||
               (latest_slot_ >= 0 &&
                slots_[static_cast<std::size_t>(latest_slot_)].state == SlotState::ReadyLatest &&
                slots_[static_cast<std::size_t>(latest_slot_)].generation == generation_);
    };
    const bool satisfied = cv_presenter_.wait_for(lock, bounded_ns(timeout_ns), ready);
    if (!satisfied) {
        return shutting_down_ ? HWSI_ERROR_CANCELLED : HWSI_TIMEOUT;
    }
    return shutting_down_ ? HWSI_ERROR_CANCELLED : HWSI_OK;
}

bool RingState::claimFreshestReady(ClaimedFrame &out_frame) {
    std::lock_guard<std::mutex> lock(mu_);
    if (latest_slot_ < 0) {
        return false;
    }

    const std::size_t index = static_cast<std::size_t>(latest_slot_);
    SlotInfo &slot = slots_[index];
    if (slot.state != SlotState::ReadyLatest) {
        latest_slot_ = -1;
        return false;
    }
    if (slot.generation != generation_) {
        pushReceiptLocked(make_retirement_receipt(slot.present_id, slot.generation));
        ++stats_.frames_superseded;
        release_slot(slot);
        latest_slot_ = -1;
        cv_producer_.notify_one();
        cv_drain_.notify_all();
        return false;
    }

    out_frame.slot_index = static_cast<std::uint32_t>(index);
    out_frame.generation = slot.generation;
    out_frame.present_id = slot.present_id;
    out_frame.width = slot.width;
    out_frame.height = slot.height;
    slot.state = SlotState::Presenting;
    latest_slot_ = -1;
    return true;
}

void RingState::finishPresenting(std::uint32_t slot_index,
                                 std::uint64_t generation,
                                 std::uint64_t present_id,
                                 std::uint64_t presented_time_ns,
                                 std::uint64_t acquire_wait_ns,
                                 std::uint64_t present_gpu_ns,
                                 bool was_dropped) {
    std::lock_guard<std::mutex> lock(mu_);
    if (releasePresentingSlotLocked(slot_index, generation, present_id)) {
        recordPresentReceiptLocked(generation, present_id, presented_time_ns, acquire_wait_ns,
                                   present_gpu_ns, was_dropped);
    }
}

bool RingState::releasePresentingSlot(std::uint32_t slot_index, std::uint64_t generation,
                                      std::uint64_t present_id) {
    std::lock_guard<std::mutex> lock(mu_);
    return releasePresentingSlotLocked(slot_index, generation, present_id);
}

bool RingState::releasePresentingSlotLocked(std::uint32_t slot_index, std::uint64_t generation,
                                            std::uint64_t present_id) {
    if (!valid_slot_index(slot_index, slots_.size())) {
        return false;
    }
    SlotInfo &slot = slots_[slot_index];
    if (slot.state != SlotState::Presenting || slot.generation != generation || slot.present_id != present_id) {
        return false;
    }
    release_slot(slot);
    cv_producer_.notify_one();
    cv_drain_.notify_all();
    return true;
}

void RingState::recordPresentReceipt(std::uint64_t generation, std::uint64_t present_id,
                                     std::uint64_t presented_time_ns, std::uint64_t acquire_wait_ns,
                                     std::uint64_t present_gpu_ns, bool was_dropped) {
    std::lock_guard<std::mutex> lock(mu_);
    recordPresentReceiptLocked(generation, present_id, presented_time_ns, acquire_wait_ns,
                               present_gpu_ns, was_dropped);
}

void RingState::recordPresentReceiptLocked(std::uint64_t generation, std::uint64_t present_id,
                                           std::uint64_t presented_time_ns, std::uint64_t acquire_wait_ns,
                                           std::uint64_t present_gpu_ns, bool was_dropped) {
    if (generation != generation_) {
        pushReceiptLocked(make_retirement_receipt(present_id, generation));
        ++stats_.frames_superseded;
        return;
    }

    const bool dropped = was_dropped || presented_time_ns == 0u;
    HwsiPresentReceipt receipt{};
    receipt.present_id = present_id;
    receipt.generation = generation;
    receipt.presented_time_ns = dropped ? 0u : presented_time_ns;
    receipt.acquire_wait_ns = acquire_wait_ns;
    receipt.present_gpu_ns = present_gpu_ns;
    receipt.was_superseded = false;
    receipt.was_dropped = dropped;
    pushReceiptLocked(receipt);

    stats_.last_acquire_wait_ns = acquire_wait_ns;
    if (dropped) {
        ++stats_.frames_dropped;
    } else {
        ++stats_.frames_presented;
    }
}

void RingState::recordNilDrawable(std::uint64_t acquire_wait_ns) {
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.nil_drawables;
    stats_.last_acquire_wait_ns = acquire_wait_ns;
}

std::uint64_t RingState::resize(std::uint32_t width, std::uint32_t height) {
    std::lock_guard<std::mutex> lock(mu_);
    ++generation_;
    highest_accepted_present_id_ = 0u;
    width_ = width;
    height_ = height;
    stats_.generation = generation_;

    if (latest_slot_ >= 0) {
        const std::size_t index = static_cast<std::size_t>(latest_slot_);
        SlotInfo &slot = slots_[index];
        if (slot.state == SlotState::ReadyLatest) {
            pushReceiptLocked(make_retirement_receipt(slot.present_id, slot.generation));
            ++stats_.frames_superseded;
            release_slot(slot);
        }
        latest_slot_ = -1;
    }

    cv_producer_.notify_all();
    cv_presenter_.notify_all();
    cv_drain_.notify_all();
    return generation_;
}

HwsiResult RingState::drain(std::uint64_t timeout_ns) {
    std::unique_lock<std::mutex> lock(mu_);
    const bool drained = cv_drain_.wait_for(
        lock, bounded_ns(timeout_ns), [this] { return allWorkDrainedLocked(); });
    return drained ? HWSI_OK : HWSI_TIMEOUT;
}

void RingState::requestShutdown() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        shutting_down_ = true;
        if (latest_slot_ >= 0) {
            SlotInfo &slot = slots_[static_cast<std::size_t>(latest_slot_)];
            if (slot.state == SlotState::ReadyLatest) {
                pushReceiptLocked(make_retirement_receipt(slot.present_id, slot.generation));
                ++stats_.frames_superseded;
                release_slot(slot);
            }
            latest_slot_ = -1;
        }
    }
    cv_producer_.notify_all();
    cv_presenter_.notify_all();
    cv_drain_.notify_all();
}

bool RingState::isShuttingDown() const {
    std::lock_guard<std::mutex> lock(mu_);
    return shutting_down_;
}

std::uint32_t RingState::takeReceipts(HwsiPresentReceipt *out_receipts, std::uint32_t max_count) {
    if (out_receipts == nullptr || max_count == 0u) {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(mu_);
    const std::uint32_t available = static_cast<std::uint32_t>(receipts_.size());
    const std::uint32_t count = std::min(max_count, available);
    for (std::uint32_t i = 0; i < count; ++i) {
        out_receipts[i] = receipts_.front();
        receipts_.pop_front();
    }
    return count;
}

HwsiPresenterStats RingState::stats() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

std::uint32_t RingState::slotCount() const noexcept {
    return static_cast<std::uint32_t>(slots_.size());
}

} // namespace hedgehogwsi
