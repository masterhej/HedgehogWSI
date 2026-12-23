#include "presenter/hwsi_ring_state.hpp"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <type_traits>

namespace hedgehogwsi {

namespace {

constexpr std::uint32_t kMinimumSlotCount = 4u;
constexpr std::uint64_t kMaxWaitNs = static_cast<std::uint64_t>(INT64_MAX / 2);
constexpr std::size_t kStatsV05Size =
    offsetof(HwsiPresenterStats, last_acquire_wait_ns) + sizeof(HwsiPresenterStats::last_acquire_wait_ns);

std::chrono::nanoseconds bounded_ns(std::uint64_t timeout_ns) {
    return std::chrono::nanoseconds(std::min(timeout_ns, kMaxWaitNs));
}

bool validSlotRequest(std::uint32_t requested) {
    return requested == 0 || requested >= kMinimumSlotCount;
}

} // namespace

std::uint32_t chooseBudgetedSlotCount(std::uint32_t requested, std::uint32_t width, std::uint32_t height,
                                      std::uint32_t bytes_per_pixel, std::uint64_t recommended_max_working_set_bytes) {
    const std::uint64_t pixels = std::uint64_t{width} * height;
    if (!validSlotRequest(requested) || !pixels || !bytes_per_pixel || pixels > UINT64_MAX / bytes_per_pixel) {
        return 0;
    }
    if (requested == 0) {
        return kMinimumSlotCount;
    }
    if (requested == kMinimumSlotCount || recommended_max_working_set_bytes == 0) {
        return requested;
    }
    const auto frame_bytes = pixels * bytes_per_pixel;
    const auto budget = recommended_max_working_set_bytes / 32;
    const auto slots = std::min<std::uint64_t>(requested, budget / frame_bytes);
    return std::max(kMinimumSlotCount, static_cast<std::uint32_t>(slots));
}

HwsiResult defaultPresenterConfig(HwsiPresenterConfig *out) {
    if (!out) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    *out = {};
    out->struct_size = sizeof(*out);
    out->pixel_format = HWSI_PIXEL_FORMAT_BGRA8_UNORM;
    out->slot_count = kMinimumSlotCount;
    out->max_drawable_count = 2;
    out->mode = HWSI_PRESENT_MODE_IMMEDIATE_ASYNC;
    out->framebuffer_only_drawable = true;
    out->enable_presented_telemetry = true;
    return HWSI_OK;
}

HwsiResult validatePresenterCreate(const HwsiPresenterConfig *cfg, HwsiPresenter **out) {
    if (!out) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    if (!cfg || (cfg->struct_size != 0 && cfg->struct_size < sizeof(*cfg))) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    // C clients may supply a bit pattern outside the C++ enum's range.
    std::underlying_type_t<HwsiPresentMode> mode;
    std::memcpy(&mode, &cfg->mode, sizeof(mode));
    switch (mode) {
    case HWSI_PRESENT_MODE_FIFO_DIRECT:
        return HWSI_ERROR_UNSUPPORTED;
    case HWSI_PRESENT_MODE_IMMEDIATE_ASYNC:
    case HWSI_PRESENT_MODE_MAILBOX_VSYNC:
        return validSlotRequest(cfg->slot_count) ? HWSI_OK : HWSI_ERROR_INVALID_ARGUMENT;
    default:
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
}

HwsiResult copyPresenterStats(const HwsiPresenterStats *snapshot, HwsiPresenterStats *out) {
    if (!out) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    std::uint32_t size;
    std::memcpy(&size, out, sizeof(size));
    if (size < kStatsV05Size) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    if (!snapshot) {
        return HWSI_ERROR_UNSUPPORTED;
    }
    auto copy = *snapshot;
    copy.struct_size = size;
    std::memcpy(out, &copy, std::min<std::size_t>(size, sizeof(copy)));
    return HWSI_OK;
}

RingState::RingState(std::uint32_t slot_count, std::uint32_t width, std::uint32_t height,
                     std::shared_ptr<TextureGeneration> textures, bool telemetry, std::uint32_t bytes_per_pixel)
    : slot_count_(std::max(slot_count, kMinimumSlotCount)), slots_(slot_count_), width_(width), height_(height),
      bytes_per_pixel_(bytes_per_pixel), textures_(std::move(textures)), telemetry_(telemetry) {
    stats_.struct_size = sizeof(stats_);
    stats_.generation = generation_;
    updateRingBytesLocked();
}

void RingState::updateRingBytesLocked() {
    stats_.ring_vram_bytes = std::uint64_t(slot_count_) * width_ * height_ * bytes_per_pixel_;
}

RingState::SlotInfo *RingState::findFreeSlotLocked() {
    for (auto &slot : slots_) {
        if (slot.state == SlotState::Free) {
            return &slot;
        }
    }
    return nullptr;
}

RingState::SlotInfo *RingState::findOwnerLocked(std::uint32_t owner, std::uint64_t generation) {
    for (auto &slot : slots_) {
        if (slot.state != SlotState::Free && slot.owner == owner && slot.key.generation == generation) {
            return &slot;
        }
    }
    return nullptr;
}

bool RingState::matchesLocked(SubmissionKey key, SlotState state) const {
    return callbacks_valid_ && key.slot < slots_.size() && slots_[key.slot].state == state &&
           slots_[key.slot].key == key;
}

bool RingState::allWorkDrainedLocked() const {
    return std::all_of(slots_.begin(), slots_.end(),
                       [](const SlotInfo &slot) { return slot.state == SlotState::Free; });
}

void RingState::releaseSlotLocked(SlotInfo &slot, SlotInfo &retired) {
    assert(retired.state == SlotState::Free);
    retired = std::exchange(slot, {});
    cv_producer_.notify_one();
    cv_drain_.notify_all();
}

HwsiResult RingState::acquireSlot(std::uint64_t timeout_ns, HwsiPresenterSlot &out) {
    std::unique_lock lock(mu_);
    const auto available = [this] { return shutting_down_ || findFreeSlotLocked(); };
    if (!cv_producer_.wait_for(lock, bounded_ns(timeout_ns), available)) {
        return HWSI_TIMEOUT;
    }
    if (shutting_down_) {
        return HWSI_ERROR_CANCELLED;
    }
    // The C notification carries only (slot_index, generation, present_id).
    // Never recycle an acquisition handle within a generation, even for ID 0.
    if (next_owner_ > UINT32_MAX) {
        return HWSI_OUT_OF_DATE;
    }
    SlotInfo &slot = *findFreeSlotLocked();
    slot.state = SlotState::Acquired;
    slot.owner = static_cast<std::uint32_t>(next_owner_++);
    slot.key = {static_cast<std::uint32_t>(&slot - slots_.data()), generation_, 0};
    slot.textures = textures_;
    out = {slot.owner, generation_, width_, height_, textures_ ? textures_->texture(slot.key.slot) : nullptr};
    return HWSI_OK;
}

RingState::Reservation *RingState::reservationLocked(SubmissionKey key) {
    for (auto &entry : reservations_) {
        if (entry.key == key) {
            return &entry;
        }
    }
    return nullptr;
}

void RingState::reapOldestReleasedLocked() {
    Reservation *oldest = nullptr;
    for (auto &entry : reservations_) {
        if (!entry.presenting || matchesLocked(entry.key, SlotState::Presenting)) {
            continue;
        }
        if (!oldest || entry.key.serial < oldest->key.serial) {
            oldest = &entry;
        }
    }
    if (oldest) {
        retireLocked(*oldest);
    }
}

HwsiResult RingState::markSubmittedLocked(SlotInfo &slot, std::uint64_t present_id) {
    if (slot.state != SlotState::Acquired || serial_ == UINT64_MAX) {
        return HWSI_ERROR_INVALID_STATE;
    }
    if (queued_ + reserved_ >= kReceiptCapacity) {
        // Drain queued receipts first. Only an empty queue can strand the
        // producer when GPU-released drawables never report scanout.
        if (queued_ == 0) {
            reapOldestReleasedLocked();
        }
        return HWSI_TIMEOUT;
    }
    Reservation *entry = reservationLocked({});
    assert(entry);
    slot.key.serial = ++serial_;
    slot.present_id = present_id;
    slot.state = SlotState::Submitted;
    *entry = {slot.key, present_id, false};
    ++reserved_;
    ++stats_.frames_submitted;
    return HWSI_OK;
}

HwsiResult RingState::markSubmitted(std::uint32_t owner, std::uint64_t generation, std::uint64_t present_id,
                                    SubmissionKey &key, std::shared_ptr<SlotWait> wait) {
    std::lock_guard lock(mu_);
    if (shutting_down_) {
        return HWSI_ERROR_CANCELLED;
    }
    SlotInfo *slot = findOwnerLocked(owner, generation);
    if (!slot) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    const auto result = markSubmittedLocked(*slot, present_id);
    if (result == HWSI_OK) {
        slot->wait = std::move(wait);
        key = slot->key;
    }
    return result;
}

HwsiResult RingState::notifySlotReady(std::uint32_t owner, std::uint64_t generation, std::uint64_t present_id) {
    SlotInfo retired;
    std::shared_ptr<SlotWait> replaced_wait;
    std::lock_guard lock(mu_);
    if (shutting_down_) {
        return HWSI_ERROR_CANCELLED;
    }
    SlotInfo *slot = findOwnerLocked(owner, generation);
    if (!slot) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    if (slot->state == SlotState::Acquired) {
        const auto result = markSubmittedLocked(*slot, present_id);
        if (result != HWSI_OK) {
            return result;
        }
    } else if (slot->present_id != present_id) {
        return HWSI_ERROR_INVALID_ARGUMENT;
    }
    // An explicit completion replaces the event wait for this acquisition.
    if (slot->state == SlotState::Submitted) {
        replaced_wait = std::move(slot->wait);
    }
    return completeLocked(slot->key, retired);
}

void RingState::pushReceiptLocked(Reservation &reservation, HwsiPresentReceipt receipt) {
    assert(reservation.key.serial && reserved_ && queued_ + reserved_ <= kReceiptCapacity);
    receipt.generation = reservation.key.generation;
    receipt.present_id = reservation.present_id;
    receipt.present_gpu_ns = reservation.present_gpu_ns;
    receipts_[(head_ + queued_) % kReceiptCapacity] = receipt;
    reservation = {};
    --reserved_;
    ++queued_;
    cv_drain_.notify_all();
}

void RingState::retireLocked(Reservation &reservation) {
    // Preserve feedback received before GPU release, even on shutdown.
    if (reservation.early_feedback) {
        pushReceiptLocked(reservation, *reservation.early_feedback);
        return;
    }
    HwsiPresentReceipt receipt{};
    receipt.was_superseded = true;
    pushReceiptLocked(reservation, receipt);
    ++stats_.frames_superseded;
}

void RingState::supersedeLocked(SlotInfo &slot, SlotInfo &retired) {
    retireLocked(*reservationLocked(slot.key));
    releaseSlotLocked(slot, retired);
}

void RingState::retireLatestLocked(SlotInfo &retired) {
    if (latest_) {
        supersedeLocked(*latest_, retired);
        latest_ = nullptr;
    }
}

void RingState::cancelSubmission(SubmissionKey key) {
    SlotInfo retired;
    std::lock_guard lock(mu_);
    if (matchesLocked(key, SlotState::Submitted)) {
        supersedeLocked(slots_[key.slot], retired);
    }
}

HwsiResult RingState::markRenderCompleted(SubmissionKey key) {
    SlotInfo retired;
    std::lock_guard lock(mu_);
    return completeLocked(key, retired);
}

HwsiResult RingState::completeLocked(SubmissionKey key, SlotInfo &retired) {
    if (!callbacks_valid_) {
        return HWSI_ERROR_CANCELLED;
    }
    if (!matchesLocked(key, SlotState::Submitted)) {
        return HWSI_ERROR_INVALID_STATE;
    }
    auto &slot = slots_[key.slot];
    if (shutting_down_ || key.generation != generation_) {
        supersedeLocked(slot, retired);
        return shutting_down_ ? HWSI_ERROR_CANCELLED : HWSI_OUT_OF_DATE;
    }
    if (slot.present_id != 0 && slot.present_id <= highest_accepted_present_id_) {
        supersedeLocked(slot, retired);
        return HWSI_OK;
    }
    retireLatestLocked(retired);
    highest_accepted_present_id_ = std::max(highest_accepted_present_id_, slot.present_id);
    slot.state = SlotState::ReadyLatest;
    latest_ = &slot;
    cv_presenter_.notify_one();
    return HWSI_OK;
}

HwsiResult RingState::waitForReadyFrame(std::uint64_t timeout_ns, std::uint64_t *generation) {
    std::unique_lock lock(mu_);
    const auto ready = [this] { return shutting_down_ || latest_; };
    if (!cv_presenter_.wait_for(lock, bounded_ns(timeout_ns), ready)) {
        return HWSI_TIMEOUT;
    }
    if (shutting_down_) {
        return HWSI_ERROR_CANCELLED;
    }
    if (generation) {
        *generation = generation_;
    }
    return HWSI_OK;
}

bool RingState::claimFreshestReady(ClaimedFrame &out_frame, std::uint64_t drawable_generation) {
    std::unique_lock lock(mu_);
    if (!latest_ || (drawable_generation && drawable_generation != generation_)) {
        return false;
    }
    auto &slot = *latest_;
    ClaimedFrame claimed{slot.key, slot.present_id, slot.textures, slot.wait};
    reservationLocked(slot.key)->presenting = true;
    slot.state = SlotState::Presenting;
    latest_ = nullptr;
    lock.unlock();
    out_frame = std::move(claimed);
    return true;
}

bool RingState::prepareForCommit(SubmissionKey key) {
    SlotInfo retired;
    std::lock_guard lock(mu_);
    if (!matchesLocked(key, SlotState::Presenting) || !reservationLocked(key)) {
        return false;
    }
    // Resize or shutdown may have won while the worker was encoding. No
    // command buffer will be committed, so no GPU release callback can fire.
    if (shutting_down_ || key.generation != generation_) {
        supersedeLocked(slots_[key.slot], retired);
        return false;
    }
    return true;
}

void RingState::recordGpuLocked(Reservation &entry, std::uint64_t present_gpu_ns) {
    if (!telemetry_ || !present_gpu_ns || entry.gpu_recorded) {
        return;
    }
    entry.gpu_recorded = true;
    entry.present_gpu_ns = present_gpu_ns;
    stats_.last_present_gpu_ns = present_gpu_ns;
    ++stats_.present_gpu_samples;
    stats_.total_present_gpu_ns += present_gpu_ns;
}

bool RingState::releasePresentingSlotLocked(SubmissionKey key, SlotInfo &retired, std::uint64_t present_gpu_ns) {
    if (!matchesLocked(key, SlotState::Presenting)) {
        return false;
    }
    releaseSlotLocked(slots_[key.slot], retired);
    auto *entry = reservationLocked(key);
    if (!entry) {
        return true;
    }
    recordGpuLocked(*entry, present_gpu_ns);
    if (entry->early_feedback || key.generation != generation_) {
        retireLocked(*entry);
    }
    return true;
}

bool RingState::releasePresentingSlot(SubmissionKey key, std::uint64_t present_gpu_ns) {
    SlotInfo retired;
    std::lock_guard lock(mu_);
    return releasePresentingSlotLocked(key, retired, present_gpu_ns);
}

void RingState::finishPresenting(SubmissionKey key, std::uint64_t presented_time_ns,
                                 std::uint64_t acquire_wait_ns, std::uint64_t present_gpu_ns,
                                 bool was_dropped) {
    SlotInfo retired;
    std::lock_guard lock(mu_);
    if (releasePresentingSlotLocked(key, retired, present_gpu_ns)) {
        recordPresentReceiptLocked(key, presented_time_ns, acquire_wait_ns, present_gpu_ns, was_dropped);
    }
}

void RingState::recordPresentReceipt(SubmissionKey key, std::uint64_t presented_time_ns,
                                     std::uint64_t acquire_wait_ns, std::uint64_t present_gpu_ns,
                                     bool was_dropped) {
    std::lock_guard lock(mu_);
    recordPresentReceiptLocked(key, presented_time_ns, acquire_wait_ns, present_gpu_ns, was_dropped);
}

void RingState::recordDisplayLocked(const HwsiPresentReceipt &receipt) {
    if (receipt.was_dropped) {
        ++stats_.frames_dropped;
        return;
    }
    ++stats_.frames_presented;
    const auto presented_time_ns = receipt.presented_time_ns;
    if (!presented_time_ns) {
        return; // Timing disabled.
    }
    stats_.last_presented_time_ns = presented_time_ns;
    // Late feedback must not move the interval anchor backwards.
    if (presented_time_ns <= last_displayed_anchor_ns_) {
        return;
    }
    if (last_displayed_anchor_ns_) {
        const auto interval = presented_time_ns - last_displayed_anchor_ns_;
        stats_.last_displayed_interval_ns = interval;
        ++stats_.displayed_interval_count;
        stats_.total_displayed_interval_ns += interval;
        stats_.max_displayed_interval_ns = std::max(stats_.max_displayed_interval_ns, interval);
    }
    last_displayed_anchor_ns_ = presented_time_ns;
}

void RingState::recordPresentReceiptLocked(SubmissionKey key, std::uint64_t presented_time_ns,
                                           std::uint64_t acquire_wait_ns, std::uint64_t present_gpu_ns,
                                           bool was_dropped) {
    if (!callbacks_valid_) {
        return;
    }
    Reservation *entry = reservationLocked(key);
    if (!entry || !entry->presenting || entry->early_feedback) {
        return;
    }
    recordGpuLocked(*entry, present_gpu_ns);
    if (key.generation != generation_) {
        // Resize already retired GPU-released reservations. Leave an in-flight
        // pass to its completion handler so its GPU duration is still counted.
        return;
    }

    HwsiPresentReceipt receipt{};
    receipt.was_dropped = was_dropped || (telemetry_ && presented_time_ns == 0);
    if (telemetry_) {
        receipt.presented_time_ns = receipt.was_dropped ? 0 : presented_time_ns;
        receipt.acquire_wait_ns = acquire_wait_ns;
        stats_.last_acquire_wait_ns = acquire_wait_ns;
    }
    recordDisplayLocked(receipt);
    // Keep the reservation only while the completion handler can still
    // supply missing timing. This also keeps receipt percentiles unbiased.
    if (telemetry_ && !entry->gpu_recorded && matchesLocked(key, SlotState::Presenting)) {
        entry->early_feedback = receipt;
    } else {
        pushReceiptLocked(*entry, receipt);
    }
}

void RingState::recordNilDrawable(std::uint64_t acquire_wait_ns) {
    std::lock_guard lock(mu_);
    if (!shutting_down_) {
        ++stats_.nil_drawables;
        stats_.last_acquire_wait_ns = telemetry_ ? acquire_wait_ns : 0;
    }
}

std::uint64_t RingState::resize(std::uint32_t width, std::uint32_t height,
                                std::shared_ptr<TextureGeneration> textures) {
    SlotInfo retired;
    std::lock_guard lock(mu_);
    if (shutting_down_ || generation_ == UINT64_MAX) {
        return 0;
    }
    retireLatestLocked(retired);
    // Offscreen drawables may never report scanout. Reclaim stale feedback
    // once its GPU work is done, even if its physical slot was reused.
    for (auto &entry : reservations_) {
        if (entry.presenting && !matchesLocked(entry.key, SlotState::Presenting)) {
            retireLocked(entry);
        }
    }
    // Release an idle generation after dropping the producer lock.
    textures_.swap(textures);
    highest_accepted_present_id_ = 0;
    next_owner_ = 0;
    width_ = width;
    height_ = height;
    updateRingBytesLocked();
    last_displayed_anchor_ns_ = 0;
    stats_.generation = ++generation_;
    return generation_;
}

HwsiResult RingState::drain(std::uint64_t timeout_ns) {
    std::unique_lock lock(mu_);
    const bool drained =
        cv_drain_.wait_for(lock, bounded_ns(timeout_ns), [this] { return allWorkDrainedLocked(); });
    return drained ? HWSI_OK : HWSI_TIMEOUT;
}

void RingState::requestShutdown(std::chrono::steady_clock::time_point deadline) {
    SlotInfo retired;
    std::vector<SlotInfo> abandoned;
    std::shared_ptr<TextureGeneration> textures;
    std::unique_lock lock(mu_);
    shutting_down_ = true;
    retireLatestLocked(retired);
    for (auto &slot : slots_) {
        if (slot.state == SlotState::Acquired) {
            // No submitted work to wait for. Keep its references until unlock.
            slot.state = SlotState::Free;
        }
    }
    cv_producer_.notify_all();
    cv_presenter_.notify_all();
    cv_drain_.wait_until(lock, deadline, [this] { return !reserved_ && allWorkDrainedLocked(); });

    // Invalidate callbacks under the same lock as receipt publication. Even a
    // GPU-released slot can have an outstanding display reservation.
    callbacks_valid_ = false;
    for (auto &entry : reservations_) {
        if (entry.key.serial) {
            retireLocked(entry);
        }
    }
    abandoned.swap(slots_);
    textures.swap(textures_);
    cv_drain_.notify_all();
}

bool RingState::isShuttingDown() const {
    std::lock_guard lock(mu_);
    return shutting_down_;
}

bool RingState::callbacksValid() const {
    std::lock_guard lock(mu_);
    return callbacks_valid_;
}

std::uint32_t RingState::takeReceipts(HwsiPresentReceipt *out_receipts, std::uint32_t max_count) {
    if (!out_receipts || !max_count) {
        return 0;
    }
    std::lock_guard lock(mu_);
    const auto count = std::min<std::size_t>(max_count, queued_);
    for (std::size_t i = 0; i < count; ++i) {
        out_receipts[i] = receipts_[head_];
        head_ = (head_ + 1) % kReceiptCapacity;
    }
    queued_ -= count;
    return static_cast<std::uint32_t>(count);
}

HwsiPresenterStats RingState::stats() const {
    std::lock_guard lock(mu_);
    return stats_;
}

std::uint32_t RingState::slotCount() const noexcept {
    return slot_count_;
}

} // namespace hedgehogwsi
