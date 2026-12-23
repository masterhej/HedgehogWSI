#include "presenter/hwsi_ring_state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

namespace {

using hedgehogwsi::RingState;
using hedgehogwsi::SubmissionKey;

constexpr std::uint64_t kNsPerMs = 1'000'000ull;
int g_failures = 0;

void check_condition(bool condition, const char *expression, int line) {
    if (!condition) {
        ++g_failures;
        std::cerr << "line " << line << ": check failed: " << expression << '\n';
    }
}

#define CHECK(expression) check_condition((expression), #expression, __LINE__)

constexpr std::uint64_t ms_to_ns(std::uint64_t ms) {
    return ms * kNsPerMs;
}

struct AcquiredFrame : HwsiPresenterSlot {
    SubmissionKey key{};
};

bool acquire_frame(RingState &ring, std::uint64_t timeout_ns, AcquiredFrame &out_frame) {
    return ring.acquireSlot(timeout_ns, out_frame) == HWSI_OK;
}

bool submit_and_complete(RingState &ring, AcquiredFrame &frame, std::uint64_t present_id) {
    return ring.markSubmitted(frame.slot_index, frame.generation, present_id, frame.key) == HWSI_OK &&
           ring.markRenderCompleted(frame.key) == HWSI_OK;
}

bool produce_frame(RingState &ring, std::uint64_t present_id, AcquiredFrame &out_frame) {
    if (!acquire_frame(ring, ms_to_ns(10), out_frame)) {
        return false;
    }
    return submit_and_complete(ring, out_frame, present_id);
}

struct ReceiptTally {
    std::uint32_t superseded = 0u;
    std::uint32_t dropped = 0u;
    std::uint32_t presented = 0u;
    std::uint32_t invalid = 0u;
};

ReceiptTally tally_receipts(const std::vector<HwsiPresentReceipt> &receipts, std::uint32_t count) {
    ReceiptTally tally{};
    for (std::uint32_t i = 0; i < count; ++i) {
        const HwsiPresentReceipt &receipt = receipts[i];
        if (receipt.was_superseded) {
            ++tally.superseded;
            tally.invalid += receipt.presented_time_ns == 0u ? 0u : 1u;
        } else if (receipt.was_dropped) {
            ++tally.dropped;
            tally.invalid += receipt.presented_time_ns == 0u ? 0u : 1u;
        } else {
            ++tally.presented;
            tally.invalid += receipt.presented_time_ns != 0u ? 0u : 1u;
        }
    }
    return tally;
}

void exercise_slot_capacity(std::uint32_t slot_count) {
    RingState ring(slot_count, 1920, 1080);
    CHECK(ring.slotCount() == slot_count);

    std::vector<AcquiredFrame> frames;
    std::vector<bool> seen(slot_count, false);
    for (std::uint32_t i = 0; i < slot_count; ++i) {
        AcquiredFrame frame{};
        CHECK(acquire_frame(ring, 0u, frame));
        CHECK(frame.generation == 1u);
        CHECK(frame.width == 1920u);
        CHECK(frame.height == 1080u);
        if (frame.slot_index < slot_count) {
            CHECK(!seen[frame.slot_index]);
            seen[frame.slot_index] = true;
        }
        frames.push_back(frame);
    }

    AcquiredFrame extra{};
    CHECK(ring.acquireSlot(ms_to_ns(1), extra) == HWSI_TIMEOUT);

    for (std::uint32_t i = 0; i < slot_count; ++i) {
        CHECK(submit_and_complete(ring, frames[i], i + 1u));
    }

    std::vector<HwsiPresentReceipt> receipts(slot_count);
    const std::uint32_t receipt_count =
        ring.takeReceipts(receipts.data(), static_cast<std::uint32_t>(receipts.size()));
    CHECK(receipt_count == slot_count - 1u);
    const ReceiptTally retired = tally_receipts(receipts, receipt_count);
    CHECK(retired.superseded == slot_count - 1u);
    CHECK(retired.invalid == 0u);

    CHECK(ring.waitForReadyFrame(0u) == HWSI_OK);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.key.slot == frames.back().key.slot);
    CHECK(claimed.present_id == slot_count);
    CHECK(!ring.claimFreshestReady(claimed));

    ring.finishPresenting(claimed.key, 1'000'000'000u + claimed.present_id, 2'000u, 3'000u, false);
    CHECK(ring.drain(0u) == HWSI_OK);

    HwsiPresentReceipt final_receipt{};
    CHECK(ring.takeReceipts(&final_receipt, 1u) == 1u);
    CHECK(final_receipt.present_id == slot_count);
    CHECK(!final_receipt.was_superseded);
    CHECK(!final_receipt.was_dropped);

    const HwsiPresenterStats stats = ring.stats();
    CHECK(stats.frames_submitted == slot_count);
    CHECK(stats.frames_presented == 1u);
    CHECK(stats.frames_superseded == slot_count - 1u);
}

void test_slot_ownership_n4_and_n6() {
    exercise_slot_capacity(4u);
    exercise_slot_capacity(6u);
}

void test_budgeted_slot_count() {
    using hedgehogwsi::chooseBudgetedSlotCount;
    constexpr std::uint64_t gib = 1ull << 30;
    CHECK(chooseBudgetedSlotCount(0, 3840, 2160, 8, 64 * gib) == 4);
    for (std::uint32_t count = 1; count <= 3; ++count) {
        CHECK(chooseBudgetedSlotCount(count, 3840, 2160, 8, 0) == 0);
        HwsiPresenterConfig cfg{};
        hwsi_presenter_default_config(&cfg);
        cfg.slot_count = count;
        HwsiPresenter *out = nullptr;
        CHECK(hwsi_presenter_create(&cfg, &out) == HWSI_ERROR_INVALID_ARGUMENT);
        CHECK(out == nullptr);
    }
    CHECK(chooseBudgetedSlotCount(4, 3840, 2160, 8, 1) == 4);
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 8, 8 * gib) == 4);
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 8, 64 * gib) == 8);
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 8, 0) == 8);
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 8, 31) == 4);
    constexpr auto six_slots = 32ull * 6 * 3840 * 2160 * 8;
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 8, six_slots - 1) == 5);
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 8, six_slots) == 6);
    CHECK(chooseBudgetedSlotCount(8, 3840, 2160, 4, six_slots) == 8);
    CHECK(chooseBudgetedSlotCount(8, 1, 1, 1, 32ull << 32) == 8);
    CHECK(chooseBudgetedSlotCount(0, 0, 1, 4, 0) == 0);
    CHECK(chooseBudgetedSlotCount(4, 1, 0, 4, 0) == 0);
    CHECK(chooseBudgetedSlotCount(8, 1, 1, 0, gib) == 0);
    CHECK(chooseBudgetedSlotCount(0, UINT32_MAX, UINT32_MAX, 1, 0) == 4);
    CHECK(chooseBudgetedSlotCount(0, UINT32_MAX, UINT32_MAX, 2, 0) == 0);
    CHECK(chooseBudgetedSlotCount(8, UINT32_MAX, UINT32_MAX, 8, gib) == 0);
}

void test_rapid_superseding_has_receipts_and_no_leaks() {
    RingState ring(4u, 1280, 720);
    constexpr std::uint32_t frame_count = 48u;
    for (std::uint32_t id = 1u; id <= frame_count; ++id) {
        AcquiredFrame frame{};
        CHECK(produce_frame(ring, id, frame));
    }

    std::vector<HwsiPresentReceipt> receipts(frame_count);
    std::uint32_t count = ring.takeReceipts(receipts.data(), frame_count);
    CHECK(count == frame_count - 1u);
    const ReceiptTally superseded = tally_receipts(receipts, count);
    CHECK(superseded.superseded == frame_count - 1u);
    CHECK(superseded.invalid == 0u);
    for (std::uint32_t i = 0; i < count; ++i) {
        CHECK(receipts[i].present_id == i + 1u);
    }

    RingState::ClaimedFrame latest{};
    CHECK(ring.claimFreshestReady(latest));
    CHECK(latest.present_id == frame_count);
    ring.finishPresenting(latest.key, 2'000'000'000u, 1'000u, 2'000u, false);
    CHECK(ring.drain(0u) == HWSI_OK);

    HwsiPresentReceipt final_receipt{};
    CHECK(ring.takeReceipts(&final_receipt, 1u) == 1u);
    const HwsiPresenterStats stats = ring.stats();
    CHECK(stats.frames_superseded == frame_count - 1u);
    CHECK(stats.frames_presented == 1u);
}

void test_resize_generation_invalidation() {
    RingState ring(4u, 640, 480);
    AcquiredFrame ready{};
    CHECK(produce_frame(ring, 1u, ready));
    CHECK(ring.resize(1280, 720) == 2u);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 1u);
    CHECK(receipt.generation == 1u);
    CHECK(receipt.was_superseded);
    CHECK(ring.waitForReadyFrame(ms_to_ns(1)) == HWSI_TIMEOUT);

    AcquiredFrame fresh{};
    CHECK(acquire_frame(ring, 0u, fresh));
    CHECK(fresh.generation == 2u);
    CHECK(fresh.width == 1280u);
    CHECK(fresh.height == 720u);
    CHECK(ring.markSubmitted(fresh.slot_index, fresh.generation, 2u, fresh.key) == HWSI_OK);

    CHECK(ring.resize(1600, 900) == 3u);
    CHECK(ring.markRenderCompleted(fresh.key) == HWSI_OUT_OF_DATE);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 2u);
    CHECK(receipt.generation == 2u);
    CHECK(receipt.was_superseded);
    CHECK(ring.drain(0u) == HWSI_OK);

    AcquiredFrame next{};
    CHECK(acquire_frame(ring, 0u, next));
    CHECK(next.generation == 3u);
    CHECK(next.width == 1600u);
    CHECK(next.height == 900u);
    CHECK(submit_and_complete(ring, next, 3u));
    RingState::ClaimedFrame cleanup{};
    CHECK(ring.claimFreshestReady(cleanup));
    ring.finishPresenting(cleanup.key, 20'000'000u, 1'000u, 1'000u, false);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void test_nil_drawable_and_present_receipt_accuracy() {
    RingState ring(4u, 800, 600);
    AcquiredFrame produced{};
    CHECK(produce_frame(ring, 1u, produced));

    ring.recordNilDrawable(777u);
    HwsiPresenterStats stats = ring.stats();
    CHECK(stats.nil_drawables == 1u);
    CHECK(stats.last_acquire_wait_ns == 777u);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.waitForReadyFrame(0u) == HWSI_OK);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    ring.finishPresenting(claimed.key, 123'456'789u, 2'000u, 3'000u, false);

    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.presented_time_ns == 123'456'789u);
    CHECK(receipt.acquire_wait_ns == 2'000u);
    CHECK(receipt.present_gpu_ns == 3'000u);
    CHECK(!receipt.was_dropped);
    CHECK(!receipt.was_superseded);

    AcquiredFrame second{};
    CHECK(produce_frame(ring, 2u, second));
    CHECK(ring.claimFreshestReady(claimed));
    ring.finishPresenting(claimed.key, 0u, 4'000u, 5'000u, true);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.was_dropped);
    CHECK(receipt.presented_time_ns == 0u);
    CHECK(ring.drain(0u) == HWSI_OK);

    stats = ring.stats();
    CHECK(stats.frames_presented == 1u);
    CHECK(stats.frames_dropped == 1u);
    CHECK(stats.last_presented_time_ns == 123'456'789u);
    CHECK(stats.displayed_interval_count == 0);
    CHECK(stats.present_gpu_samples == 2);
    CHECK(stats.last_present_gpu_ns == 5'000);
    CHECK(stats.total_present_gpu_ns == 8'000);
}

SubmissionKey claim_frame(RingState &ring, std::uint64_t present_id = 0) {
    AcquiredFrame frame{};
    RingState::ClaimedFrame claimed{};
    CHECK(produce_frame(ring, present_id, frame));
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.present_id == present_id);
    return claimed.key;
}

void test_present_ids_across_drops_and_resize() {
    RingState ring(4, 8, 8);
    constexpr std::uint64_t ids[] = {7, 0x100000005ull, 0x1000000ffull, UINT64_MAX - 9, UINT64_MAX};
    ring.finishPresenting(claim_frame(ring, ids[0]), 100, 0, 0, false);
    const auto dropped = claim_frame(ring, ids[1]);
    CHECK(ring.releasePresentingSlot(dropped));
    const auto pending = claim_frame(ring, ids[2]);
    CHECK(pending.slot == dropped.slot);
    ring.recordPresentReceipt(dropped, 0, 0, 0, false);
    CHECK(ring.stats().last_presented_time_ns == 100);

    CHECK(ring.resize(16, 16) == 2);
    CHECK(ring.releasePresentingSlot(pending));
    ring.recordPresentReceipt(pending, 150, 0, 0, false);
    ring.finishPresenting(claim_frame(ring, ids[3]), 0, 0, 0, true);
    ring.finishPresenting(claim_frame(ring, ids[4]), 200, 0, 0, false);

    HwsiPresentReceipt receipts[6]{};
    CHECK(ring.takeReceipts(receipts, 6) == 5);
    constexpr std::uint64_t times[] = {100, 0, 0, 0, 200};
    for (std::size_t i = 0; i < 5; ++i) {
        CHECK(receipts[i].present_id == ids[i]);
        CHECK(i == 0 || receipts[i].present_id > receipts[i - 1].present_id);
        CHECK(receipts[i].generation == (i < 3 ? 1u : 2u));
        CHECK(receipts[i].was_dropped == (i == 1 || i == 3));
        CHECK(receipts[i].was_superseded == (i == 2));
        CHECK(receipts[i].presented_time_ns == times[i]);
    }
    CHECK(ring.stats().frames_dropped == 2);
    CHECK(ring.stats().frames_presented == 2);
    CHECK(ring.stats().displayed_interval_count == 0);
    CHECK(ring.drain(0) == HWSI_OK);
}

void test_dropped_id_still_supersedes_older_completions() {
    RingState ring(4, 8, 8);
    ring.finishPresenting(claim_frame(ring, 90), 0, 0, 0, false);
    AcquiredFrame older{};
    CHECK(produce_frame(ring, 89, older));
    CHECK(ring.waitForReadyFrame(0) == HWSI_TIMEOUT);
    CHECK(ring.resize(8, 8) == 2);
    ring.finishPresenting(claim_frame(ring, 89), 100, 0, 0, false);
    HwsiPresentReceipt receipts[3]{};
    CHECK(ring.takeReceipts(receipts, 3) == 3);
    CHECK(receipts[0].present_id == 90 && receipts[0].was_dropped);
    CHECK(receipts[1].present_id == 89 && receipts[1].was_superseded);
    CHECK(receipts[1].generation == 1 && receipts[1].presented_time_ns == 0);
    CHECK(receipts[2].present_id == 89 && receipts[2].generation == 2);
    CHECK(receipts[2].presented_time_ns == 100);
}

void test_display_intervals() {
    RingState ring(4, 64, 64);
    const auto present = [&](std::uint64_t time, bool dropped = false) {
        ring.finishPresenting(claim_frame(ring), time, 0, 0, dropped);
    };
    present(100);
    present(115);
    present(0);
    present(125, true);
    auto stats = ring.stats();
    CHECK(stats.frames_dropped == 2);
    CHECK(stats.last_presented_time_ns == 115);
    CHECK(stats.last_displayed_interval_ns == 15);
    CHECK(stats.displayed_interval_count == 1);
    present(115);
    present(110);
    CHECK(ring.stats().last_presented_time_ns == 110);
    CHECK(ring.stats().displayed_interval_count == 1);
    present(150);
    stats = ring.stats();
    CHECK(stats.last_displayed_interval_ns == 35);
    CHECK(stats.total_displayed_interval_ns == 50);
    CHECK(stats.max_displayed_interval_ns == 35);
    CHECK(ring.resize(80, 40) == 2);
    present(500);
    CHECK(ring.stats().displayed_interval_count == 2);
    present(510);
    stats = ring.stats();
    CHECK(stats.last_presented_time_ns == 510);
    CHECK(stats.last_displayed_interval_ns == 10);
    CHECK(stats.displayed_interval_count == 3);
    CHECK(stats.total_displayed_interval_ns == 60);
    CHECK(stats.max_displayed_interval_ns == 35);
    CHECK(stats.present_gpu_samples == 0);
}

void test_gpu_callback_orders() {
    RingState ring(4, 8, 8);
    const auto completed = claim_frame(ring);
    CHECK(ring.releasePresentingSlot(completed, 11));
    CHECK(ring.stats().present_gpu_samples == 1);
    const auto displayed = claim_frame(ring);
    CHECK(completed.slot == displayed.slot);
    CHECK(!ring.releasePresentingSlot(completed, 99));
    ring.recordPresentReceipt(completed, 10, 1, 0, false);
    ring.recordPresentReceipt(displayed, 20, 2, 0, false);
    ring.recordPresentReceipt(displayed, 30, 3, 99, false);
    CHECK(ring.releasePresentingSlot(displayed, 22));
    const auto overlapping = claim_frame(ring);
    ring.recordPresentReceipt(overlapping, 0, 3, 33, true);
    CHECK(ring.releasePresentingSlot(overlapping, 33));
    const auto combined = claim_frame(ring);
    ring.finishPresenting(combined, 40, 4, 44, false);
    ring.finishPresenting(combined, 50, 5, 55, false);
    const auto stats = ring.stats();
    CHECK(stats.present_gpu_samples == 4);
    CHECK(stats.total_present_gpu_ns == 110);
    CHECK(stats.last_present_gpu_ns == 44);
    HwsiPresentReceipt receipts[5]{};
    CHECK(ring.takeReceipts(receipts, 5) == 4);
    CHECK(receipts[0].present_gpu_ns == 11);
    CHECK(receipts[1].present_gpu_ns == 22);
    CHECK(receipts[1].presented_time_ns == 20);
    CHECK(receipts[2].was_dropped);
    CHECK(receipts[2].present_gpu_ns == 33);
    CHECK(receipts[3].present_gpu_ns == 44);
}

void test_early_feedback_across_resize() {
    RingState ring(4, 8, 8);
    const auto key = claim_frame(ring);
    ring.recordPresentReceipt(key, 123, 5, 0, false);
    CHECK(ring.resize(16, 16) == 2);
    CHECK(ring.releasePresentingSlot(key, 7));
    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1) == 1);
    CHECK(receipt.presented_time_ns == 123);
    CHECK(receipt.present_gpu_ns == 7);
    CHECK(!receipt.was_superseded);
    CHECK(ring.stats().frames_superseded == 0);
    CHECK(ring.stats().present_gpu_samples == 1);
}

void test_in_flight_copy_across_resize() {
    RingState ring(4, 8, 8);
    const auto released = claim_frame(ring);
    CHECK(ring.releasePresentingSlot(released, 11));
    const auto pending = claim_frame(ring);
    CHECK(ring.resize(16, 16) == 2);
    ring.recordPresentReceipt(pending, 100, 1, 0, false);
    CHECK(ring.releasePresentingSlot(pending, 22));
    ring.recordPresentReceipt(released, 150, 1, 11, false);
    ring.finishPresenting(claim_frame(ring), 200, 2, 33, false);

    HwsiPresentReceipt receipts[4]{};
    CHECK(ring.takeReceipts(receipts, 4) == 3);
    CHECK(receipts[0].was_superseded && receipts[0].present_gpu_ns == 11);
    CHECK(receipts[1].was_superseded && receipts[1].present_gpu_ns == 22);
    CHECK(receipts[0].presented_time_ns == 0 && receipts[1].presented_time_ns == 0);
    CHECK(receipts[2].presented_time_ns == 200);
    const auto stats = ring.stats();
    CHECK(stats.frames_superseded == 2);
    CHECK(stats.frames_presented == 1);
    CHECK(stats.displayed_interval_count == 0);
    CHECK(stats.present_gpu_samples == 3);
    CHECK(stats.total_present_gpu_ns == 66);
    CHECK(ring.drain(0) == HWSI_OK);
}

void test_ring_vram() {
    RingState bgra(2, 640, 480);
    CHECK(bgra.stats().ring_vram_bytes == 4ull * 640 * 480 * 4);
    CHECK(bgra.resize(800, 600) == 2);
    CHECK(bgra.stats().ring_vram_bytes == 4ull * 800 * 600 * 4);
    RingState rgba16(6, 16384, 16384, nullptr, true, 8);
    CHECK(rgba16.stats().ring_vram_bytes == 6ull * 16384 * 16384 * 8);
    CHECK(rgba16.resize(3840, 2160) == 2);
    CHECK(rgba16.stats().ring_vram_bytes == 6ull * 3840 * 2160 * 8);
}

void test_finite_drain_and_shutdown_state() {
    RingState ring(4u, 640, 480);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 1u, frame));
    CHECK(ring.drain(ms_to_ns(1)) == HWSI_TIMEOUT);

    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    ring.finishPresenting(claimed.key, 10'000'000u, 1'000u, 1'000u, false);
    CHECK(ring.drain(0u) == HWSI_OK);

    ring.requestShutdown();
    CHECK(ring.isShuttingDown());
    AcquiredFrame rejected{};
    CHECK(ring.acquireSlot(0u, rejected) == HWSI_ERROR_CANCELLED);
    CHECK(ring.waitForReadyFrame(0u) == HWSI_ERROR_CANCELLED);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void test_finish_presenting_rejects_mismatched_identity() {
    RingState ring(4u, 64u, 64u);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 11u, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));

    ring.finishPresenting({claimed.key.slot, claimed.key.generation + 1, claimed.key.serial}, 50u, 1u, 1u,
                          false);
    ring.finishPresenting({claimed.key.slot, claimed.key.generation, claimed.key.serial + 1}, 50u, 1u, 1u,
                          false);
    ring.finishPresenting({100, claimed.key.generation, claimed.key.serial}, 50u, 1u, 1u, false);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 0u);
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);

    ring.finishPresenting(claimed.key, 80u, 2u, 3u, false);
    CHECK(ring.drain(0u) == HWSI_OK);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 11u);
    CHECK(receipt.presented_time_ns == 80u);
    CHECK(!receipt.was_superseded);
    CHECK(ring.stats().frames_presented == 1u);

    ring.finishPresenting(claimed.key, 90u, 1u, 1u, false);
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 1u);
}

void test_late_finish_does_not_release_reused_slot() {
    RingState ring(4u, 64u, 64u);
    AcquiredFrame original{};
    CHECK(produce_frame(ring, 21u, original));
    RingState::ClaimedFrame first{};
    CHECK(ring.claimFreshestReady(first));
    ring.finishPresenting(first.key, 10u, 1u, 1u, false);
    HwsiPresentReceipt first_receipt{};
    CHECK(ring.takeReceipts(&first_receipt, 1u) == 1u);
    CHECK(first_receipt.present_id == 21u);
    CHECK(first_receipt.presented_time_ns == 10u);
    CHECK(!first_receipt.was_superseded);

    AcquiredFrame reused{};
    CHECK(acquire_frame(ring, 0, reused));
    CHECK(ring.markSubmitted(reused.slot_index, reused.generation, 22u, reused.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(reused.key) == HWSI_OK);

    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.present_id == 22u);
    CHECK(claimed.key.slot == first.key.slot);
    ring.finishPresenting(first.key, 77u, 1u, 1u, false);
    ring.finishPresenting({claimed.key.slot, claimed.key.generation + 3, claimed.key.serial}, 77u, 1u, 1u,
                          false);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 1u);
    ring.finishPresenting(claimed.key, 88u, 1u, 1u, false);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 22u);
    CHECK(receipt.presented_time_ns == 88u);
    CHECK(ring.stats().frames_presented == 2u);
}

void check_completion_schedule(const std::array<unsigned, 4> &order, unsigned claim_mask) {
    RingState ring(4, 8, 8);
    AcquiredFrame frames[4]{};
    for (unsigned i = 0; i < 4u; ++i) {
        CHECK(acquire_frame(ring, 0, frames[i]));
        CHECK(ring.markSubmitted(frames[i].slot_index, frames[i].generation, i + 1u, frames[i].key) == HWSI_OK);
    }

    unsigned highest = 0;
    std::uint64_t last_claim = 0;
    bool claimed[5]{};
    for (unsigned i = 0; i < 4u; ++i) {
        const unsigned id = order[i];
        const auto &frame = frames[id - 1];
        CHECK(ring.markRenderCompleted(frame.key) == HWSI_OK);
        highest = std::max(highest, id);
        if (i != 3u && !(claim_mask & (1u << i))) {
            continue;
        }
        RingState::ClaimedFrame next{};
        const bool ready = ring.claimFreshestReady(next);
        CHECK(ready == (highest > last_claim));
        if (ready) {
            CHECK(next.present_id == highest);
            CHECK(next.present_id > last_claim);
            last_claim = next.present_id;
            claimed[highest] = true;
            ring.finishPresenting(next.key, 100, 0, 0, false);
        }
    }
    CHECK(last_claim == 4u);
    CHECK(ring.drain(0) == HWSI_OK);
    std::array<HwsiPresentReceipt, 4> receipts{};
    CHECK(ring.takeReceipts(receipts.data(), 4) == 4u);
    CHECK(ring.takeReceipts(receipts.data(), 1) == 0u);
    std::sort(receipts.begin(), receipts.end(),
              [](const auto &a, const auto &b) { return a.present_id < b.present_id; });
    for (unsigned i = 0; i < 4u; ++i) {
        CHECK(receipts[i].present_id == i + 1u);
        CHECK(receipts[i].was_superseded == !claimed[i + 1u]);
        CHECK(!receipts[i].was_dropped);
    }
}

void test_all_completion_schedules() {
    std::array<unsigned, 4> order{1, 2, 3, 4};
    unsigned schedules = 0;
    do {
        // Each gap permits a claim. Always attempt a final claim after completion four.
        for (unsigned mask = 0; mask < 8u; ++mask) {
            check_completion_schedule(order, mask);
            ++schedules;
        }
    } while (std::next_permutation(order.begin(), order.end()));
    CHECK(schedules == 192u);
}

void test_slot_reuse_before_receipt() {
    RingState ring(4, 8, 8);
    AcquiredFrame frame{};
    RingState::ClaimedFrame first{}, second{};
    CHECK(produce_frame(ring, 1, frame));
    CHECK(ring.claimFreshestReady(first));
    CHECK(ring.releasePresentingSlot(first.key));
    CHECK(ring.drain(0) == HWSI_OK);
    HwsiPresentReceipt receipts[2]{};
    CHECK(ring.takeReceipts(receipts, 2) == 0u);
    CHECK(acquire_frame(ring, 0, frame));
    CHECK(submit_and_complete(ring, frame, 2));
    CHECK(frame.key.slot == first.key.slot);
    CHECK(ring.claimFreshestReady(second));
    CHECK(!ring.releasePresentingSlot(first.key));
    ring.recordPresentReceipt(first.key, 100, 11, 12, false);
    ring.recordPresentReceipt(first.key, 200, 1, 1, false);
    ring.recordPresentReceipt(second.key, 0, 13, 0, true);
    CHECK(ring.drain(0) == HWSI_TIMEOUT);
    CHECK(ring.releasePresentingSlot(second.key));
    CHECK(ring.drain(0) == HWSI_OK);
    CHECK(ring.takeReceipts(receipts, 2) == 2u);
    CHECK(receipts[0].present_id == 1u);
    CHECK(receipts[0].presented_time_ns == 100u);
    CHECK(receipts[0].acquire_wait_ns == 11u);
    CHECK(receipts[0].present_gpu_ns == 12u);
    CHECK(receipts[1].present_id == 2u);
    CHECK(receipts[1].was_dropped);
}

void test_resize_between_release_and_receipt_resets_ordering() {
    RingState ring(4, 8, 8);
    AcquiredFrame frame{};
    RingState::ClaimedFrame old{}, fresh{};
    CHECK(produce_frame(ring, 99, frame));
    CHECK(ring.claimFreshestReady(old));
    CHECK(ring.releasePresentingSlot(old.key));
    const auto generation = ring.resize(16, 16);
    CHECK(produce_frame(ring, 1, frame));
    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1) == 1u);
    CHECK(receipt.generation == old.key.generation);
    CHECK(receipt.present_id == 99u);
    CHECK(receipt.was_superseded);
    CHECK(receipt.presented_time_ns == 0u);
    ring.recordPresentReceipt(old.key, 100, 11, 12, false);
    CHECK(ring.takeReceipts(&receipt, 1) == 0);
    CHECK(ring.stats().frames_presented == 0u);
    CHECK(ring.claimFreshestReady(fresh));
    CHECK(fresh.key.generation == generation);
    CHECK(fresh.present_id == 1u);
    ring.finishPresenting(fresh.key, 200, 0, 0, false);
    CHECK(ring.drain(0) == HWSI_OK);
}

void test_out_of_order_completion_keeps_newer_ready() {
    RingState ring(4u, 32u, 32u);
    AcquiredFrame newer{};
    AcquiredFrame older{};
    CHECK(acquire_frame(ring, 0u, newer));
    CHECK(acquire_frame(ring, 0u, older));
    CHECK(ring.markSubmitted(newer.slot_index, newer.generation, 10u, newer.key) == HWSI_OK);
    CHECK(ring.markSubmitted(older.slot_index, older.generation, 4u, older.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(newer.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(older.key) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 4u);
    CHECK(receipt.was_superseded);
    CHECK(receipt.presented_time_ns == 0u);

    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.key.slot == newer.key.slot);
    CHECK(claimed.present_id == 10u);
    CHECK(ring.stats().frames_superseded == 1u);
    ring.finishPresenting(claimed.key, 100u, 1u, 1u, false);
    CHECK(ring.stats().frames_presented == 1u);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void test_equal_present_id_does_not_replace_ready() {
    RingState ring(4u, 32u, 32u);
    AcquiredFrame first{};
    AcquiredFrame second{};
    CHECK(acquire_frame(ring, 0u, first));
    CHECK(acquire_frame(ring, 0u, second));
    CHECK(ring.markSubmitted(first.slot_index, first.generation, 8u, first.key) == HWSI_OK);
    CHECK(ring.markSubmitted(second.slot_index, second.generation, 8u, second.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(first.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(second.key) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 8u);
    CHECK(receipt.was_superseded);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.key.slot == first.key.slot);
    CHECK(claimed.present_id == 8u);
    ring.finishPresenting(claimed.key, 40u, 1u, 1u, false);
}

void test_zero_present_id_can_replace_ready_latest() {
    RingState ring(4u, 8u, 8u);
    AcquiredFrame late{};
    CHECK(acquire_frame(ring, 0u, late));
    CHECK(ring.markSubmitted(late.slot_index, late.generation, 4u, late.key) == HWSI_OK);
    AcquiredFrame numbered{};
    AcquiredFrame zero{};
    CHECK(acquire_frame(ring, 0u, numbered));
    CHECK(acquire_frame(ring, 0u, zero));
    CHECK(ring.markSubmitted(numbered.slot_index, numbered.generation, 5u, numbered.key) == HWSI_OK);
    CHECK(ring.markSubmitted(zero.slot_index, zero.generation, 0u, zero.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(numbered.key) == HWSI_OK);
    CHECK(ring.markRenderCompleted(zero.key) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 5u);
    CHECK(receipt.was_superseded);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.key.slot == zero.key.slot);
    CHECK(claimed.present_id == 0u);

    CHECK(ring.markRenderCompleted(late.key) == HWSI_OK);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 4u);
    CHECK(receipt.was_superseded);
    RingState::ClaimedFrame unexpected{};
    CHECK(!ring.claimFreshestReady(unexpected));

    ring.finishPresenting(claimed.key, 10u, 1u, 1u, false);
    CHECK(ring.stats().frames_presented == 1u);
}

void test_resize_while_presenting_supersedes_without_present_count() {
    RingState ring(4u, 100u, 100u);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 7u, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(ring.resize(200u, 200u) == 2u);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.releasePresentingSlot(claimed.key));
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 7u);
    CHECK(receipt.generation == 1u);
    CHECK(receipt.was_superseded);
    CHECK(!receipt.was_dropped);
    CHECK(receipt.presented_time_ns == 0u);
    ring.recordPresentReceipt(claimed.key, 999u, 4u, 5u, false);
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);

    const HwsiPresenterStats stats = ring.stats();
    CHECK(stats.frames_presented == 0u);
    CHECK(stats.frames_dropped == 0u);
    CHECK(stats.frames_superseded == 1u);
    CHECK(ring.drain(0u) == HWSI_OK);

    AcquiredFrame fresh{};
    CHECK(acquire_frame(ring, 0u, fresh));
    CHECK(fresh.generation == 2u);
    CHECK(fresh.width == 200u);
    CHECK(fresh.height == 200u);
}

void test_resize_during_drawable_acquisition_and_encoding() {
    RingState ring(4, 8, 8);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 1, frame));
    std::uint64_t generation = 0;
    CHECK(ring.waitForReadyFrame(0, &generation) == HWSI_OK);
    CHECK(generation == 1);
    CHECK(ring.resize(16, 16) == 2);
    CHECK(produce_frame(ring, 2, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(!ring.claimFreshestReady(claimed, generation));
    CHECK(ring.waitForReadyFrame(0, &generation) == HWSI_OK);
    CHECK(ring.claimFreshestReady(claimed, generation));
    CHECK(claimed.present_id == 2);
    CHECK(ring.resize(32, 32) == 3);
    CHECK(!ring.prepareForCommit(claimed.key));
    CHECK(ring.drain(0) == HWSI_OK);
    CHECK(produce_frame(ring, 3, frame));
    CHECK(ring.claimFreshestReady(claimed, 3));
    CHECK(ring.prepareForCommit(claimed.key));
    ring.finishPresenting(claimed.key, 42, 0, 0, false);
    HwsiPresentReceipt receipts[4]{};
    CHECK(ring.takeReceipts(receipts, 4) == 3);
    CHECK(receipts[0].was_superseded);
    CHECK(receipts[1].was_superseded);
    CHECK(receipts[2].presented_time_ns == 42);
}

void test_shutdown_retires_ready_latest() {
    RingState ring(4u, 16u, 16u);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 5u, frame));
    ring.requestShutdown();
    CHECK(ring.drain(0u) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 5u);
    CHECK(receipt.was_superseded);
    CHECK(ring.stats().frames_superseded == 1u);
    CHECK(ring.stats().frames_presented == 0u);

    ring.finishPresenting(frame.key, 999u, 1u, 1u, false);
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 0u);
}

void test_complete_after_shutdown_retires_submitted() {
    RingState ring(4u, 16u, 16u);
    AcquiredFrame frame{};
    CHECK(acquire_frame(ring, 0u, frame));
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 7u, frame.key) == HWSI_OK);
    ring.requestShutdown();
    CHECK(ring.markRenderCompleted(frame.key) == HWSI_ERROR_CANCELLED);
    CHECK(ring.drain(UINT64_MAX) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 7u);
    CHECK(receipt.was_superseded);
    CHECK(receipt.presented_time_ns == 0u);
    CHECK(ring.stats().frames_superseded == 1u);
    CHECK(ring.stats().frames_presented == 0u);
    CHECK(ring.stats().frames_submitted == 1u);
}

void test_synchronous_shutdown() {
    RingState ring(4, 16, 16);
    AcquiredFrame frame{}, pending{}, held{};
    RingState::ClaimedFrame released{}, presenting{};
    CHECK(produce_frame(ring, 1, frame));
    CHECK(ring.claimFreshestReady(released));
    CHECK(ring.releasePresentingSlot(released.key));
    CHECK(produce_frame(ring, 2, frame));
    CHECK(ring.claimFreshestReady(presenting));
    CHECK(produce_frame(ring, 3, frame));
    CHECK(acquire_frame(ring, 0, pending));
    CHECK(ring.markSubmitted(pending.slot_index, pending.generation, 4, pending.key) == HWSI_OK);
    CHECK(acquire_frame(ring, 0, held));

    const auto start = std::chrono::steady_clock::now();
    ring.requestShutdown(start + std::chrono::milliseconds(2));
    CHECK(!ring.callbacksValid());
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(200));
    CHECK(ring.drain(0) == HWSI_OK);
    CHECK(ring.markSubmitted(held.slot_index, held.generation, 5, held.key) == HWSI_ERROR_CANCELLED);
    CHECK(ring.notifySlotReady(held.slot_index, held.generation, 5) == HWSI_ERROR_CANCELLED);
    CHECK(ring.resize(16, 16) == 0);

    std::array<HwsiPresentReceipt, 4> receipts{};
    CHECK(ring.takeReceipts(receipts.data(), 4) == 4);
    std::sort(receipts.begin(), receipts.end(),
              [](const auto &a, const auto &b) { return a.present_id < b.present_id; });
    for (std::size_t i = 0; i < receipts.size(); ++i) {
        CHECK(receipts[i].present_id == i + 1);
        CHECK(receipts[i].was_superseded);
        CHECK(!receipts[i].was_dropped);
        CHECK(receipts[i].presented_time_ns == 0);
    }

    ring.recordPresentReceipt(released.key, 100, 1, 1, false);
    ring.finishPresenting(presenting.key, 100, 1, 1, false);
    CHECK(ring.markRenderCompleted(pending.key) == HWSI_ERROR_CANCELLED);
    ring.recordNilDrawable(10);
    ring.requestShutdown();
    CHECK(ring.takeReceipts(receipts.data(), 4) == 0);
    CHECK(ring.stats().nil_drawables == 0);
    CHECK(ring.stats().frames_presented == 0);
    CHECK(ring.stats().frames_superseded == 4);
}

void test_completion_during_shutdown_grace() {
    RingState ring(4, 16, 16);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 1, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    std::thread completion([&] {
        while (!ring.isShuttingDown()) {
            std::this_thread::yield();
        }
        ring.finishPresenting(claimed.key, 21, 0, 0, false);
    });
    ring.requestShutdown(std::chrono::steady_clock::now() + std::chrono::milliseconds(500));
    completion.join();
    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1) == 1);
    CHECK(receipt.presented_time_ns == 21);
    CHECK(ring.stats().frames_presented == 1);
    CHECK(ring.drain(0) == HWSI_OK);
}

void test_shutdown_with_feedback_before_gpu_release() {
    RingState ring(4, 16, 16);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 0, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    ring.recordPresentReceipt(claimed.key, 12, 1, 0, false);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(acquire_frame(ring, 0, frame));
    }
    HwsiResult producer = HWSI_OK;
    HwsiResult worker = HWSI_OK;
    std::thread acquire([&] { producer = ring.acquireSlot(ms_to_ns(500), frame); });
    std::thread wait([&] { worker = ring.waitForReadyFrame(ms_to_ns(500)); });
    ring.requestShutdown();
    acquire.join();
    wait.join();
    CHECK(producer == HWSI_ERROR_CANCELLED);
    CHECK(worker == HWSI_ERROR_CANCELLED);
    CHECK(!ring.releasePresentingSlot(claimed.key, 99));
    HwsiPresentReceipt receipts[2]{};
    CHECK(ring.takeReceipts(receipts, 2) == 1);
    CHECK(receipts[0].presented_time_ns == 12);
    CHECK(receipts[0].present_gpu_ns == 0);
    CHECK(ring.stats().present_gpu_samples == 0);
    CHECK(ring.stats().frames_superseded == 0);
}

void test_drain_waits_for_every_active_state() {
    RingState ring(4u, 8u, 8u);
    AcquiredFrame frame{};
    CHECK(acquire_frame(ring, 0u, frame));
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 1u, frame.key) == HWSI_OK);
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    CHECK(ring.markRenderCompleted(frame.key) == HWSI_OK);
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    ring.finishPresenting(claimed.key, 20u, 1u, 1u, false);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void release_blocked_acquire(RingState &ring) {
    std::atomic<int> phase{0};
    HwsiResult result = HWSI_TIMEOUT;
    std::thread blocker([&] {
        phase.store(1, std::memory_order_release);
        AcquiredFrame extra{};
        result = ring.acquireSlot(UINT64_MAX, extra);
        phase.store(2, std::memory_order_release);
    });
    while (phase.load(std::memory_order_acquire) == 0) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(phase.load(std::memory_order_acquire) == 1);

    RingState::ClaimedFrame claimed{};
    if (!ring.claimFreshestReady(claimed)) {
        ring.requestShutdown();
        blocker.join();
        CHECK(false);
        return;
    }
    ring.finishPresenting(claimed.key, 100u, 1u, 1u, false);
    blocker.join();
    CHECK(phase.load(std::memory_order_acquire) == 2);
    CHECK(result == HWSI_OK);
}

void test_uint64_max_timeout_does_not_overflow() {
    RingState ring(4u, 8u, 8u);
    const auto started = std::chrono::steady_clock::now();
    CHECK(ring.drain(UINT64_MAX) == HWSI_OK);
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
            .count();
    CHECK(elapsed_ms < 200);

    AcquiredFrame ready{};
    CHECK(ring.acquireSlot(UINT64_MAX, ready) == HWSI_OK);
    CHECK(submit_and_complete(ring, ready, 1u));
    CHECK(ring.waitForReadyFrame(UINT64_MAX) == HWSI_OK);

    AcquiredFrame held{};
    CHECK(acquire_frame(ring, 0u, held));
    CHECK(acquire_frame(ring, 0u, held));
    CHECK(acquire_frame(ring, 0u, held));
    release_blocked_acquire(ring);
}

void test_create_validation_and_exceptions() {
    HwsiPresenterConfig cfg{};
    hwsi_presenter_default_config(&cfg);
    CHECK(cfg.max_drawable_count == 2u);
    auto *sentinel = reinterpret_cast<HwsiPresenter *>(&cfg);
    HwsiPresenter *out = sentinel;
    cfg.mode = HWSI_PRESENT_MODE_FIFO_DIRECT;
    CHECK(hwsi_presenter_create(&cfg, &out) == HWSI_ERROR_UNSUPPORTED);
    CHECK(out == nullptr);
    out = sentinel;
    cfg.mode = HWSI_PRESENT_MODE_MAX_ENUM;
    CHECK(hwsi_presenter_create(&cfg, &out) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(out == nullptr);
    out = sentinel;
    std::memset(&cfg.mode, 0xff, sizeof(cfg.mode));
    CHECK(hwsi_presenter_create(&cfg, &out) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(out == nullptr);
    CHECK(hwsi_presenter_create(&cfg, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    out = sentinel;
    cfg.struct_size = 1;
    CHECK(hwsi_presenter_create(&cfg, &out) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(out == nullptr);
    CHECK(hedgehogwsi::hwsiGuarded([]() -> HwsiResult { throw std::bad_alloc(); }) == HWSI_ERROR_OUT_OF_MEMORY);
    CHECK(hedgehogwsi::hwsiGuarded([]() -> HwsiResult { throw 1; }) == HWSI_ERROR_INTERNAL);
}

void test_stats_copy_bounds() {
    struct GuardedStats {
        HwsiPresenterStats stats;
        std::uint64_t sentinel;
    };
    GuardedStats out{};
    std::memset(&out, 0xa5, sizeof(out));
    RingState ring(4, 1, 1);
    ring.finishPresenting(claim_frame(ring), 123, 456, 789, false);
    const auto snapshot = ring.stats();
    CHECK(hwsi_presenter_get_stats(nullptr, &out.stats) == HWSI_ERROR_INVALID_ARGUMENT);
#ifndef __APPLE__
    auto *stub = reinterpret_cast<HwsiPresenter *>(&out);
    CHECK(hwsi_presenter_get_stats(stub, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(hwsi_presenter_get_stats(stub, &out.stats) == HWSI_ERROR_UNSUPPORTED);
#endif
    CHECK(hedgehogwsi::copyPresenterStats(&snapshot, nullptr) == HWSI_ERROR_INVALID_ARGUMENT);
    constexpr std::uint32_t prefix = offsetof(HwsiPresenterStats, last_acquire_wait_ns) + sizeof(std::uint64_t);
    for (std::uint32_t size = 0; size < prefix; ++size) {
        out.stats.struct_size = size;
        GuardedStats before{};
        std::memcpy(&before, &out, sizeof(out));
#ifndef __APPLE__
        CHECK(hwsi_presenter_get_stats(stub, &out.stats) == HWSI_ERROR_INVALID_ARGUMENT);
#endif
        CHECK(hedgehogwsi::copyPresenterStats(&snapshot, &out.stats) == HWSI_ERROR_INVALID_ARGUMENT);
        CHECK(std::memcmp(&out, &before, sizeof(out)) == 0);
    }
    out.stats.struct_size = prefix;
    CHECK(hedgehogwsi::copyPresenterStats(&snapshot, &out.stats) == HWSI_OK);
    CHECK(out.stats.struct_size == prefix);
    CHECK(out.stats.last_acquire_wait_ns == 456);
    CHECK(out.stats.last_presented_time_ns == 0xa5a5a5a5a5a5a5a5ull);
    out.stats.struct_size = sizeof(out.stats);
    CHECK(hedgehogwsi::copyPresenterStats(&snapshot, &out.stats) == HWSI_OK);
    CHECK(out.stats.last_presented_time_ns == 123);
    CHECK(out.stats.total_present_gpu_ns == 789);
    CHECK(out.stats.ring_vram_bytes == 16);
    out.stats.struct_size = sizeof(out);
    CHECK(hedgehogwsi::copyPresenterStats(&snapshot, &out.stats) == HWSI_OK);
    CHECK(out.stats.struct_size == sizeof(out));
    CHECK(out.stats.generation == 1);
    CHECK(out.sentinel == 0xa5a5a5a5a5a5a5a5ull);
}

void exercise_late_completion(std::uint64_t id) {
    RingState ring(4, 32, 32);
    AcquiredFrame first{}, second{};
    CHECK(produce_frame(ring, id, first));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    ring.finishPresenting(first.key, 17, 0, 0, false);

    CHECK(acquire_frame(ring, 0, second));
    CHECK(first.generation == second.generation);
    CHECK(first.slot_index != second.slot_index);
    CHECK(ring.notifySlotReady(first.slot_index, first.generation, id) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(ring.markSubmitted(second.slot_index, second.generation, id, second.key) == HWSI_OK);
    CHECK(first.key.slot == second.key.slot);
    CHECK(first.key.serial != 0);
    CHECK(second.key.serial > first.key.serial);
    CHECK(ring.markRenderCompleted(first.key) == HWSI_ERROR_INVALID_STATE);
    CHECK(ring.notifySlotReady(first.slot_index, first.generation, id) == HWSI_ERROR_INVALID_ARGUMENT);
    CHECK(ring.notifySlotReady(second.slot_index, second.generation, id + 1) == HWSI_ERROR_INVALID_ARGUMENT);
    ring.recordPresentReceipt(second.key, 55, 0, 0, false);
    CHECK(!ring.claimFreshestReady(claimed));
    CHECK(ring.notifySlotReady(second.slot_index, second.generation, id) == HWSI_OK);
    CHECK(ring.markRenderCompleted(second.key) == HWSI_ERROR_INVALID_STATE);
    if (id == 0) {
        CHECK(ring.claimFreshestReady(claimed));
        ring.finishPresenting(first.key, 56, 0, 0, false);
        CHECK(ring.drain(0) == HWSI_TIMEOUT);
        ring.finishPresenting(second.key, 22, 0, 0, false);
    }
    CHECK(ring.drain(0) == HWSI_OK);
    HwsiPresentReceipt receipts[3]{};
    CHECK(ring.takeReceipts(receipts, 3) == 2);
    CHECK(receipts[1].present_id == id);
    CHECK(receipts[1].was_superseded == (id != 0));
    CHECK(receipts[1].presented_time_ns == (id ? 0u : 22u));
}

void test_receipt_reservations_and_wraparound() {
    RingState ring(4, 1, 1);
    AcquiredFrame frame{};
    for (std::uint32_t id = 1; id <= 256; ++id) {
        CHECK(produce_frame(ring, id, frame));
    }
    CHECK(acquire_frame(ring, 0, frame));
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 257, frame.key) == HWSI_TIMEOUT);
    CHECK(ring.notifySlotReady(frame.slot_index, frame.generation, 257) == HWSI_TIMEOUT);
    CHECK(ring.stats().frames_submitted == 256);
    CHECK(ring.takeReceipts(nullptr, 256) == 0);
    HwsiPresentReceipt first{};
    CHECK(ring.takeReceipts(&first, 1) == 1);
    CHECK(first.present_id == 1);
    CHECK(ring.notifySlotReady(frame.slot_index, frame.generation, 257) == HWSI_OK);
    ring.requestShutdown();
    std::array<HwsiPresentReceipt, 256> receipts{};
    CHECK(ring.takeReceipts(receipts.data(), UINT32_MAX) == receipts.size());
    for (std::size_t i = 0; i < receipts.size(); ++i) {
        CHECK(receipts[i].present_id == i + 2);
        CHECK(receipts[i].was_superseded);
    }
    CHECK(ring.stats().frames_superseded == 257);
}

void test_queued_receipt_preserves_pending_display() {
    RingState ring(4, 1, 1);
    const auto live = claim_frame(ring, 1);
    CHECK(ring.releasePresentingSlot(live, 12));
    for (std::uint32_t id = 2; id < RingState::kReceiptCapacity; ++id) {
        CHECK(ring.releasePresentingSlot(claim_frame(ring, id)));
    }
    ring.finishPresenting(claim_frame(ring, 256), 17, 1, 1, false);

    // Draining frame 256 is sufficient. Frame 1 can still report scanout.
    AcquiredFrame frame{};
    CHECK(acquire_frame(ring, 0, frame));
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 257, frame.key) == HWSI_TIMEOUT);
    CHECK(ring.stats().frames_superseded == 0);
    std::array<HwsiPresentReceipt, RingState::kReceiptCapacity> receipts{};
    CHECK(ring.takeReceipts(receipts.data(), receipts.size()) == 1);
    CHECK(receipts[0].present_id == 256 && receipts[0].presented_time_ns == 17);
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 257, frame.key) == HWSI_OK);
    ring.recordPresentReceipt(live, 19, 2, 0, false);
    ring.cancelSubmission(frame.key);
    ring.cancelSubmission(frame.key);
    ring.requestShutdown();
    CHECK(ring.takeReceipts(receipts.data(), receipts.size()) == receipts.size());
    CHECK(receipts[0].present_id == 1 && receipts[0].presented_time_ns == 19);
    CHECK(receipts[0].present_gpu_ns == 12 && !receipts[0].was_superseded);
    CHECK(receipts[1].present_id == 257);
    CHECK(receipts[1].was_superseded);
    const auto stats = ring.stats();
    CHECK(stats.frames_superseded == 255);
    CHECK(stats.frames_presented == 2);
    CHECK(stats.present_gpu_samples == 2 && stats.total_present_gpu_ns == 13);
}

void test_all_receipts_pending_display() {
    RingState ring(4, 1, 1);
    constexpr std::uint32_t count = 513;
    constexpr auto capacity = RingState::kReceiptCapacity;
    for (std::uint32_t id = 1; id <= count; ++id) {
        AcquiredFrame frame{};
        CHECK(acquire_frame(ring, 0, frame));
        if (id > capacity) {
            CHECK(ring.markSubmitted(frame.slot_index, frame.generation, id, frame.key) == HWSI_TIMEOUT);
            // Retrying before draining must leave the next reservation intact.
            CHECK(ring.notifySlotReady(frame.slot_index, frame.generation, id) == HWSI_TIMEOUT);
            CHECK(ring.stats().frames_superseded == id - capacity);
            HwsiPresentReceipt receipt{};
            CHECK(ring.takeReceipts(&receipt, 1) == 1);
            CHECK(receipt.present_id == id - capacity);
            CHECK(receipt.was_superseded && !receipt.was_dropped);
            CHECK(receipt.presented_time_ns == 0);
            CHECK(receipt.present_gpu_ns == receipt.present_id);
        }
        CHECK(submit_and_complete(ring, frame, id));
        RingState::ClaimedFrame claimed{};
        CHECK(ring.claimFreshestReady(claimed));
        CHECK(ring.releasePresentingSlot(claimed.key, id));
    }
    CHECK(ring.drain(0) == HWSI_OK);
    CHECK(ring.stats().frames_superseded == count - capacity);
    ring.requestShutdown();
    std::array<HwsiPresentReceipt, capacity> remaining{};
    CHECK(ring.takeReceipts(remaining.data(), capacity) == capacity);
    const auto stats = ring.stats();
    CHECK(stats.frames_submitted == count);
    CHECK(stats.frames_superseded == count);
    CHECK(stats.frames_presented == 0 && stats.frames_dropped == 0);
    CHECK(stats.present_gpu_samples == count);
    CHECK(stats.total_present_gpu_ns == count * (count + 1) / 2);
}

void test_reap_skips_active_and_ignores_late_feedback() {
    RingState ring(4, 1, 1);
    const auto active = claim_frame(ring, 1);
    const auto oldest = claim_frame(ring, 2);
    CHECK(ring.releasePresentingSlot(oldest, 12));
    for (std::uint32_t id = 3; id < RingState::kReceiptCapacity; ++id) {
        CHECK(ring.releasePresentingSlot(claim_frame(ring, id)));
    }
    const auto reused = claim_frame(ring, 256);
    CHECK(reused.slot == oldest.slot);
    ring.recordPresentReceipt(active, 100, 3, 0, false);
    AcquiredFrame next{};
    CHECK(acquire_frame(ring, 0, next));
    CHECK(ring.notifySlotReady(next.slot_index, next.generation, 257) == HWSI_TIMEOUT);
    HwsiPresentReceipt receipts[3]{};
    CHECK(ring.takeReceipts(receipts, 3) == 1);
    CHECK(receipts[0].present_id == 2 && receipts[0].was_superseded);
    CHECK(receipts[0].present_gpu_ns == 12);
    CHECK(ring.notifySlotReady(next.slot_index, next.generation, 257) == HWSI_OK);
    ring.recordPresentReceipt(oldest, 150, 4, 99, false);
    CHECK(!ring.releasePresentingSlot(oldest, 99));
    ring.finishPresenting(oldest, 0, 4, 99, true);
    CHECK(ring.releasePresentingSlot(active, 13));
    CHECK(ring.releasePresentingSlot(reused, 14));
    ring.recordPresentReceipt(reused, 200, 5, 0, false);
    CHECK(ring.takeReceipts(receipts, 3) == 2);
    CHECK(receipts[0].present_id == 1 && receipts[0].presented_time_ns == 100);
    CHECK(receipts[0].present_gpu_ns == 13);
    CHECK(receipts[1].present_id == 256 && receipts[1].presented_time_ns == 200);
    CHECK(receipts[1].present_gpu_ns == 14);
    const auto stats = ring.stats();
    CHECK(stats.frames_presented == 2 && stats.frames_dropped == 0);
    CHECK(stats.frames_superseded == 1);
    CHECK(stats.present_gpu_samples == 3 && stats.total_present_gpu_ns == 39);
    CHECK(stats.displayed_interval_count == 1 && stats.last_displayed_interval_ns == 100);
}

void test_full_queue_preserves_receipts_and_presenting_slot() {
    RingState ring(4, 1, 1);
    for (std::uint32_t id = 1; id < RingState::kReceiptCapacity; ++id) {
        ring.finishPresenting(claim_frame(ring, id), id, 0, 0, false);
    }
    const auto active = claim_frame(ring, 256);
    AcquiredFrame next{};
    CHECK(acquire_frame(ring, 0, next));
    CHECK(ring.notifySlotReady(next.slot_index, next.generation, 257) == HWSI_TIMEOUT);
    // Display can observe the GPU duration before the completion handler
    // releases the slot. All receipts are now queued, with one slot still busy.
    ring.recordPresentReceipt(active, 256, 1, 17, false);
    CHECK(ring.notifySlotReady(next.slot_index, next.generation, 257) == HWSI_TIMEOUT);
    std::array<HwsiPresentReceipt, RingState::kReceiptCapacity> receipts{};
    CHECK(ring.takeReceipts(receipts.data(), receipts.size()) == receipts.size());
    for (std::size_t i = 0; i < receipts.size(); ++i) {
        CHECK(receipts[i].present_id == i + 1);
        CHECK(receipts[i].presented_time_ns == i + 1);
    }
    CHECK(receipts.back().present_gpu_ns == 17);
    CHECK(ring.releasePresentingSlot(active, 17));
    CHECK(ring.stats().present_gpu_samples == 1);
    CHECK(ring.stats().frames_superseded == 0);
    CHECK(ring.notifySlotReady(next.slot_index, next.generation, 257) == HWSI_OK);
}

struct TestTextures final : hedgehogwsi::TextureGeneration {
    mutable std::array<int, 4> storage{};
    void *texture(std::uint32_t i) const noexcept override { return &storage[i]; }
};

void test_reentrant_texture_release() {
    RingState ring(4, 8, 8);
    unsigned releases = 0;
    const auto tracked = [&] {
        return std::shared_ptr<TestTextures>(new TestTextures, [&](TestTextures *textures) {
            // Final Metal releases may synchronously invoke client code.
            CHECK(ring.drain(0) == HWSI_OK);
            CHECK(ring.stats().frames_superseded == 1);
            ++releases;
            delete textures;
        });
    };
    CHECK(ring.resize(8, 8, tracked()) == 2);
    AcquiredFrame frame{};
    CHECK(acquire_frame(ring, 0, frame));
    CHECK(ring.resize(8, 8, tracked()) == 3);
    CHECK(releases == 0);
    CHECK(ring.notifySlotReady(frame.slot_index, frame.generation, 0) == HWSI_OUT_OF_DATE);
    CHECK(releases == 1);
    CHECK(acquire_frame(ring, 0, frame));
    ring.requestShutdown();
    CHECK(releases == 2);
}

void test_texture_generation_reclamation() {
    auto textures = std::make_shared<TestTextures>();
    std::weak_ptr<TestTextures> old = textures;
    RingState ring(4, 8, 8, std::move(textures));
    AcquiredFrame held{}, submitted{};
    CHECK(acquire_frame(ring, 0, held));
    CHECK(acquire_frame(ring, 0, submitted));
    CHECK(ring.markSubmitted(submitted.slot_index, submitted.generation, 1, submitted.key) == HWSI_OK);
    std::weak_ptr<TestTextures> previous;
    for (unsigned i = 0; i < 1000; ++i) {
        auto fresh = std::make_shared<TestTextures>();
        CHECK(ring.resize(8, 8, fresh) == i + 2);
        CHECK(previous.expired());
        previous = fresh;
    }
    CHECK(!old.expired());
    CHECK(ring.markRenderCompleted(submitted.key) == HWSI_OUT_OF_DATE);
    CHECK(!old.expired());
    CHECK(ring.notifySlotReady(held.slot_index, held.generation, 2) == HWSI_OUT_OF_DATE);
    CHECK(old.expired());
    CHECK(!previous.expired());
    ring.requestShutdown();
    CHECK(previous.expired());
}

void test_status_without_timing() {
    RingState ring(4, 8, 8, nullptr, false);
    AcquiredFrame frame{};
    RingState::ClaimedFrame claimed{};
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(produce_frame(ring, 0, frame));
        CHECK(ring.claimFreshestReady(claimed));
        ring.finishPresenting(claimed.key, 0, 44, 55, i == 1);
    }
    HwsiPresentReceipt receipts[2]{};
    CHECK(ring.takeReceipts(receipts, 2) == 2);
    CHECK(!receipts[0].was_dropped);
    CHECK(receipts[1].was_dropped);
    CHECK(receipts[0].presented_time_ns == 0);
    CHECK(receipts[0].acquire_wait_ns == 0);
    CHECK(receipts[0].present_gpu_ns == 0);
    CHECK(ring.stats().frames_presented == 1);
    CHECK(ring.stats().frames_dropped == 1);
    CHECK(ring.stats().last_presented_time_ns == 0);
    CHECK(ring.stats().displayed_interval_count == 0);
    CHECK(ring.stats().present_gpu_samples == 0);
}

void test_multithreaded_producer_presenter_stress() {
    constexpr int frame_count = 160;
    RingState ring(4u, 320, 240);
    std::atomic<int> producer_errors{0};
    std::atomic<int> presenter_errors{0};
    std::atomic<int> completed_frames{0};
    std::atomic<int> finished_frames{0};

    std::thread producer([&] {
        for (int id = 1; id <= frame_count; ++id) {
            AcquiredFrame frame{};
            if (!acquire_frame(ring, ms_to_ns(500), frame)) {
                ++producer_errors;
                break;
            }
            if (ring.markSubmitted(frame.slot_index, frame.generation, id, frame.key) != HWSI_OK) {
                ++producer_errors;
            } else if (ring.markRenderCompleted(frame.key) != HWSI_OK) {
                ++producer_errors;
            } else {
                ++completed_frames;
            }
            if ((id % 7) == 0) {
                std::this_thread::yield();
            }
        }
    });

    std::thread presenter([&] {
        while (!ring.isShuttingDown()) {
            const HwsiResult wait_result = ring.waitForReadyFrame(ms_to_ns(2));
            if (wait_result == HWSI_TIMEOUT) {
                continue;
            }
            if (wait_result != HWSI_OK) {
                if (!ring.isShuttingDown()) {
                    ++presenter_errors;
                }
                break;
            }
            RingState::ClaimedFrame frame{};
            if (!ring.claimFreshestReady(frame)) {
                continue;
            }
            if ((frame.present_id % 5u) == 0u) {
                std::this_thread::yield();
            }
            const bool dropped = (frame.present_id % 37u) == 0u;
            ring.finishPresenting(frame.key, dropped ? 0u : 3'000'000'000u + frame.present_id,
                                  1'000u + frame.present_id, 2'000u, dropped);
            ++finished_frames;
        }
    });

    producer.join();
    CHECK(producer_errors.load() == 0);
    CHECK(completed_frames.load() == frame_count);
    CHECK(ring.drain(ms_to_ns(2'000)) == HWSI_OK);
    ring.requestShutdown();
    presenter.join();
    CHECK(presenter_errors.load() == 0);
    CHECK(finished_frames.load() > 0);

    std::vector<HwsiPresentReceipt> receipts(frame_count + 16);
    const std::uint32_t receipt_count =
        ring.takeReceipts(receipts.data(), static_cast<std::uint32_t>(receipts.size()));
    CHECK(receipt_count == static_cast<std::uint32_t>(frame_count));
    const ReceiptTally tally = tally_receipts(receipts, receipt_count);
    CHECK(tally.invalid == 0u);
    CHECK(tally.superseded + tally.dropped + tally.presented == static_cast<std::uint32_t>(frame_count));

    const HwsiPresenterStats stats = ring.stats();
    CHECK(stats.frames_submitted == static_cast<std::uint32_t>(frame_count));
    CHECK(stats.frames_superseded == tally.superseded);
    CHECK(stats.frames_dropped == tally.dropped);
    CHECK(stats.frames_presented == tally.presented);
    CHECK(ring.drain(0u) == HWSI_OK);
}

} // namespace

int main() {
    test_slot_ownership_n4_and_n6();
    test_budgeted_slot_count();
    test_rapid_superseding_has_receipts_and_no_leaks();
    test_resize_generation_invalidation();
    test_nil_drawable_and_present_receipt_accuracy();
    test_present_ids_across_drops_and_resize();
    test_dropped_id_still_supersedes_older_completions();
    test_display_intervals();
    test_gpu_callback_orders();
    test_early_feedback_across_resize();
    test_in_flight_copy_across_resize();
    test_ring_vram();
    test_finite_drain_and_shutdown_state();
    test_finish_presenting_rejects_mismatched_identity();
    test_late_finish_does_not_release_reused_slot();
    test_all_completion_schedules();
    test_slot_reuse_before_receipt();
    test_resize_between_release_and_receipt_resets_ordering();
    test_out_of_order_completion_keeps_newer_ready();
    test_equal_present_id_does_not_replace_ready();
    test_zero_present_id_can_replace_ready_latest();
    test_resize_while_presenting_supersedes_without_present_count();
    test_resize_during_drawable_acquisition_and_encoding();
    test_shutdown_retires_ready_latest();
    test_complete_after_shutdown_retires_submitted();
    test_synchronous_shutdown();
    test_completion_during_shutdown_grace();
    test_shutdown_with_feedback_before_gpu_release();
    test_drain_waits_for_every_active_state();
    test_uint64_max_timeout_does_not_overflow();
    test_create_validation_and_exceptions();
    test_stats_copy_bounds();
    exercise_late_completion(0);
    exercise_late_completion(9);
    test_receipt_reservations_and_wraparound();
    test_all_receipts_pending_display();
    test_queued_receipt_preserves_pending_display();
    test_reap_skips_active_and_ignores_late_feedback();
    test_full_queue_preserves_receipts_and_presenting_slot();
    test_reentrant_texture_release();
    test_texture_generation_reclamation();
    test_status_without_timing();
    test_multithreaded_producer_presenter_stress();

    if (g_failures != 0) {
        std::cerr << g_failures << " presenter logic test failure(s)\n";
        return 1;
    }
    std::cout << "test_presenter_logic: all tests passed\n";
    return 0;
}
