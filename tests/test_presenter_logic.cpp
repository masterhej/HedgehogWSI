#include "presenter/hwsi_ring_state.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

namespace {

using hedgehogwsi::RingState;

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

struct AcquiredFrame {
    std::uint32_t slot_index = 0u;
    std::uint64_t generation = 0u;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
};

bool acquire_frame(RingState &ring, std::uint64_t timeout_ns, AcquiredFrame &out_frame) {
    return ring.acquireSlot(timeout_ns,
                            out_frame.slot_index,
                            out_frame.generation,
                            out_frame.width,
                            out_frame.height) == HWSI_OK;
}

bool submit_and_complete(RingState &ring, const AcquiredFrame &frame, std::uint64_t present_id) {
    const HwsiResult submitted = ring.markSubmitted(frame.slot_index, frame.generation, present_id);
    const HwsiResult completed = ring.markRenderCompleted(frame.slot_index, frame.generation, present_id);
    return submitted == HWSI_OK && completed == HWSI_OK;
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
    CHECK(ring.acquireSlot(ms_to_ns(1),
                           extra.slot_index,
                           extra.generation,
                           extra.width,
                           extra.height) == HWSI_TIMEOUT);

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
    CHECK(claimed.slot_index == frames.back().slot_index);
    CHECK(claimed.present_id == slot_count);
    CHECK(!ring.claimFreshestReady(claimed));

    ring.finishPresenting(claimed.slot_index,
                          claimed.generation,
                          claimed.present_id,
                          1'000'000'000u + claimed.present_id,
                          2'000u,
                          3'000u,
                          false);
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
    ring.finishPresenting(latest.slot_index,
                          latest.generation,
                          latest.present_id,
                          2'000'000'000u,
                          1'000u,
                          2'000u,
                          false);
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
    CHECK(ring.markSubmitted(fresh.slot_index, fresh.generation, 2u) == HWSI_OK);

    CHECK(ring.resize(1600, 900) == 3u);
    CHECK(ring.markRenderCompleted(fresh.slot_index, fresh.generation, 2u) == HWSI_OUT_OF_DATE);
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
    ring.finishPresenting(cleanup.slot_index,
                          cleanup.generation,
                          cleanup.present_id,
                          20'000'000u,
                          1'000u,
                          1'000u,
                          false);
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
    ring.finishPresenting(claimed.slot_index,
                          claimed.generation,
                          claimed.present_id,
                          123'456'789u,
                          2'000u,
                          3'000u,
                          false);

    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.presented_time_ns == 123'456'789u);
    CHECK(receipt.acquire_wait_ns == 2'000u);
    CHECK(receipt.present_gpu_ns == 3'000u);
    CHECK(!receipt.was_dropped);
    CHECK(!receipt.was_superseded);

    AcquiredFrame second{};
    CHECK(produce_frame(ring, 2u, second));
    CHECK(ring.claimFreshestReady(claimed));
    ring.finishPresenting(claimed.slot_index,
                          claimed.generation,
                          claimed.present_id,
                          0u,
                          4'000u,
                          5'000u,
                          true);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.was_dropped);
    CHECK(receipt.presented_time_ns == 0u);
    CHECK(ring.drain(0u) == HWSI_OK);

    stats = ring.stats();
    CHECK(stats.frames_presented == 1u);
    CHECK(stats.frames_dropped == 1u);
}

void test_finite_drain_and_shutdown_state() {
    RingState ring(4u, 640, 480);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 1u, frame));
    CHECK(ring.drain(ms_to_ns(1)) == HWSI_TIMEOUT);

    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    ring.finishPresenting(claimed.slot_index,
                          claimed.generation,
                          claimed.present_id,
                          10'000'000u,
                          1'000u,
                          1'000u,
                          false);
    CHECK(ring.drain(0u) == HWSI_OK);

    ring.requestShutdown();
    CHECK(ring.isShuttingDown());
    AcquiredFrame rejected{};
    CHECK(ring.acquireSlot(0u,
                           rejected.slot_index,
                           rejected.generation,
                           rejected.width,
                           rejected.height) == HWSI_ERROR_CANCELLED);
    CHECK(ring.waitForReadyFrame(0u) == HWSI_ERROR_CANCELLED);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void test_finish_presenting_rejects_mismatched_identity() {
    RingState ring(4u, 64u, 64u);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 11u, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));

    ring.finishPresenting(claimed.slot_index, claimed.generation + 1u, claimed.present_id,
                          50u, 1u, 1u, false);
    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id + 1u,
                          50u, 1u, 1u, false);
    ring.finishPresenting(100u, claimed.generation, claimed.present_id, 50u, 1u, 1u, false);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 0u);
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);

    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          80u, 2u, 3u, false);
    CHECK(ring.drain(0u) == HWSI_OK);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 11u);
    CHECK(receipt.presented_time_ns == 80u);
    CHECK(!receipt.was_superseded);
    CHECK(ring.stats().frames_presented == 1u);

    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          90u, 1u, 1u, false);
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 1u);
}

void test_late_finish_does_not_release_reused_slot() {
    RingState ring(4u, 64u, 64u);
    AcquiredFrame original{};
    CHECK(produce_frame(ring, 21u, original));
    RingState::ClaimedFrame first{};
    CHECK(ring.claimFreshestReady(first));
    ring.finishPresenting(first.slot_index, first.generation, first.present_id,
                          10u, 1u, 1u, false);
    HwsiPresentReceipt first_receipt{};
    CHECK(ring.takeReceipts(&first_receipt, 1u) == 1u);
    CHECK(first_receipt.present_id == 21u);
    CHECK(first_receipt.presented_time_ns == 10u);
    CHECK(!first_receipt.was_superseded);

    AcquiredFrame held[4]{};
    AcquiredFrame reused{};
    bool found = false;
    for (int i = 0; i < 4; ++i) {
        CHECK(acquire_frame(ring, 0u, held[i]));
        if (held[i].slot_index == first.slot_index) {
            reused = held[i];
            found = true;
        }
    }
    CHECK(found);
    CHECK(ring.markSubmitted(reused.slot_index, reused.generation, 22u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(reused.slot_index, reused.generation, 22u) == HWSI_OK);

    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.present_id == 22u);
    ring.finishPresenting(claimed.slot_index, first.generation, first.present_id,
                          77u, 1u, 1u, false);
    ring.finishPresenting(claimed.slot_index, claimed.generation + 3u, claimed.present_id,
                          77u, 1u, 1u, false);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 1u);
    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          88u, 1u, 1u, false);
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
        CHECK(ring.markSubmitted(frames[i].slot_index, frames[i].generation, i + 1u) == HWSI_OK);
    }

    unsigned highest = 0;
    std::uint64_t last_claim = 0;
    bool claimed[5]{};
    for (unsigned i = 0; i < 4u; ++i) {
        const unsigned id = order[i];
        const auto &frame = frames[id - 1];
        CHECK(ring.markRenderCompleted(frame.slot_index, frame.generation, id) == HWSI_OK);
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
            ring.finishPresenting(next.slot_index, next.generation, next.present_id, 100, 0, 0, false);
        }
    }
    CHECK(last_claim == 4u);
    CHECK(ring.drain(0) == HWSI_OK);
    std::array<HwsiPresentReceipt, 4> receipts{};
    CHECK(ring.takeReceipts(receipts.data(), 4) == 4u);
    CHECK(ring.takeReceipts(receipts.data(), 1) == 0u);
    std::sort(receipts.begin(), receipts.end(), [](const auto &a, const auto &b) {
        return a.present_id < b.present_id;
    });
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
    CHECK(ring.releasePresentingSlot(first.slot_index, first.generation, 1));
    CHECK(ring.drain(0) == HWSI_OK);
    HwsiPresentReceipt receipts[2]{};
    CHECK(ring.takeReceipts(receipts, 2) == 0u);
    CHECK(acquire_frame(ring, 0, frame));
    CHECK(frame.slot_index == first.slot_index);
    CHECK(submit_and_complete(ring, frame, 2));
    CHECK(ring.claimFreshestReady(second));
    CHECK(!ring.releasePresentingSlot(first.slot_index, first.generation, 1));
    ring.recordPresentReceipt(first.generation, 1, 100, 11, 12, false);
    ring.recordPresentReceipt(second.generation, 2, 0, 13, 0, true);
    CHECK(ring.drain(0) == HWSI_TIMEOUT);
    CHECK(ring.releasePresentingSlot(second.slot_index, second.generation, 2));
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
    CHECK(ring.releasePresentingSlot(old.slot_index, old.generation, 99));
    const auto generation = ring.resize(16, 16);
    CHECK(produce_frame(ring, 1, frame));
    ring.recordPresentReceipt(old.generation, 99, 100, 11, 12, false);
    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1) == 1u);
    CHECK(receipt.generation == old.generation);
    CHECK(receipt.present_id == 99u);
    CHECK(receipt.was_superseded);
    CHECK(receipt.presented_time_ns == 0u);
    CHECK(ring.stats().frames_presented == 0u);
    CHECK(ring.claimFreshestReady(fresh));
    CHECK(fresh.generation == generation);
    CHECK(fresh.present_id == 1u);
    ring.finishPresenting(fresh.slot_index, generation, 1, 200, 0, 0, false);
    CHECK(ring.drain(0) == HWSI_OK);
}

void test_out_of_order_completion_keeps_newer_ready() {
    RingState ring(4u, 32u, 32u);
    AcquiredFrame newer{};
    AcquiredFrame older{};
    CHECK(acquire_frame(ring, 0u, newer));
    CHECK(acquire_frame(ring, 0u, older));
    CHECK(ring.markSubmitted(newer.slot_index, newer.generation, 10u) == HWSI_OK);
    CHECK(ring.markSubmitted(older.slot_index, older.generation, 4u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(newer.slot_index, newer.generation, 10u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(older.slot_index, older.generation, 4u) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 4u);
    CHECK(receipt.was_superseded);
    CHECK(receipt.presented_time_ns == 0u);

    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.slot_index == newer.slot_index);
    CHECK(claimed.present_id == 10u);
    CHECK(ring.stats().frames_superseded == 1u);
    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          100u, 1u, 1u, false);
    CHECK(ring.stats().frames_presented == 1u);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void test_equal_present_id_does_not_replace_ready() {
    RingState ring(4u, 32u, 32u);
    AcquiredFrame first{};
    AcquiredFrame second{};
    CHECK(acquire_frame(ring, 0u, first));
    CHECK(acquire_frame(ring, 0u, second));
    CHECK(ring.markSubmitted(first.slot_index, first.generation, 8u) == HWSI_OK);
    CHECK(ring.markSubmitted(second.slot_index, second.generation, 8u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(first.slot_index, first.generation, 8u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(second.slot_index, second.generation, 8u) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 8u);
    CHECK(receipt.was_superseded);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.slot_index == first.slot_index);
    CHECK(claimed.present_id == 8u);
    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          40u, 1u, 1u, false);
}

void test_zero_present_id_can_replace_ready_latest() {
    RingState ring(4u, 8u, 8u);
    AcquiredFrame late{};
    CHECK(acquire_frame(ring, 0u, late));
    CHECK(ring.markSubmitted(late.slot_index, late.generation, 4u) == HWSI_OK);
    AcquiredFrame numbered{};
    AcquiredFrame zero{};
    CHECK(acquire_frame(ring, 0u, numbered));
    CHECK(acquire_frame(ring, 0u, zero));
    CHECK(ring.markSubmitted(numbered.slot_index, numbered.generation, 5u) == HWSI_OK);
    CHECK(ring.markSubmitted(zero.slot_index, zero.generation, 0u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(numbered.slot_index, numbered.generation, 5u) == HWSI_OK);
    CHECK(ring.markRenderCompleted(zero.slot_index, zero.generation, 0u) == HWSI_OK);

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 5u);
    CHECK(receipt.was_superseded);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(claimed.slot_index == zero.slot_index);
    CHECK(claimed.present_id == 0u);

    CHECK(ring.markRenderCompleted(late.slot_index, late.generation, 4u) == HWSI_OK);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 4u);
    CHECK(receipt.was_superseded);
    RingState::ClaimedFrame unexpected{};
    CHECK(!ring.claimFreshestReady(unexpected));

    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          10u, 1u, 1u, false);
    CHECK(ring.stats().frames_presented == 1u);
}

void test_resize_while_presenting_supersedes_without_present_count() {
    RingState ring(4u, 100u, 100u);
    AcquiredFrame frame{};
    CHECK(produce_frame(ring, 7u, frame));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(ring.resize(200u, 200u) == 2u);

    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          999u, 4u, 5u, false);
    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 7u);
    CHECK(receipt.generation == 1u);
    CHECK(receipt.was_superseded);
    CHECK(!receipt.was_dropped);
    CHECK(receipt.presented_time_ns == 0u);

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

    ring.finishPresenting(frame.slot_index, frame.generation, 5u, 999u, 1u, 1u, false);
    CHECK(ring.takeReceipts(&receipt, 1u) == 0u);
    CHECK(ring.stats().frames_presented == 0u);
}

void test_complete_after_shutdown_retires_submitted() {
    RingState ring(4u, 16u, 16u);
    AcquiredFrame frame{};
    CHECK(acquire_frame(ring, 0u, frame));
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 7u) == HWSI_OK);
    ring.requestShutdown();
    CHECK(ring.markRenderCompleted(frame.slot_index, frame.generation, 7u) == HWSI_ERROR_CANCELLED);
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

void test_drain_after_shutdown_while_presenting() {
    RingState ring(4u, 16u, 16u);
    AcquiredFrame presenting{};
    CHECK(produce_frame(ring, 1u, presenting));
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));

    AcquiredFrame ready{};
    CHECK(produce_frame(ring, 2u, ready));
    ring.requestShutdown();
    CHECK(ring.isShuttingDown());

    HwsiPresentReceipt receipt{};
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 2u);
    CHECK(receipt.was_superseded);
    CHECK(ring.drain(ms_to_ns(30)) == HWSI_TIMEOUT);

    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          15'000'000u, 1'000u, 1'000u, false);
    const auto started = std::chrono::steady_clock::now();
    CHECK(ring.drain(UINT64_MAX) == HWSI_OK);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CHECK(elapsed_ms < 200);
    CHECK(ring.stats().frames_presented == 1u);
    CHECK(ring.stats().frames_superseded == 1u);
    CHECK(ring.takeReceipts(&receipt, 1u) == 1u);
    CHECK(receipt.present_id == 1u);
    CHECK(!receipt.was_superseded);
}

void test_drain_waits_for_every_active_state() {
    RingState ring(4u, 8u, 8u);
    AcquiredFrame frame{};
    CHECK(acquire_frame(ring, 0u, frame));
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    CHECK(ring.markSubmitted(frame.slot_index, frame.generation, 1u) == HWSI_OK);
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    CHECK(ring.markRenderCompleted(frame.slot_index, frame.generation, 1u) == HWSI_OK);
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    RingState::ClaimedFrame claimed{};
    CHECK(ring.claimFreshestReady(claimed));
    CHECK(ring.drain(0u) == HWSI_TIMEOUT);
    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          20u, 1u, 1u, false);
    CHECK(ring.drain(0u) == HWSI_OK);
}

void release_blocked_acquire(RingState &ring) {
    std::atomic<int> phase{0};
    HwsiResult result = HWSI_TIMEOUT;
    std::thread blocker([&] {
        phase.store(1, std::memory_order_release);
        AcquiredFrame extra{};
        result = ring.acquireSlot(UINT64_MAX,
                                  extra.slot_index,
                                  extra.generation,
                                  extra.width,
                                  extra.height);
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
    ring.finishPresenting(claimed.slot_index, claimed.generation, claimed.present_id,
                          100u, 1u, 1u, false);
    blocker.join();
    CHECK(phase.load(std::memory_order_acquire) == 2);
    CHECK(result == HWSI_OK);
}

void test_uint64_max_timeout_does_not_overflow() {
    RingState ring(4u, 8u, 8u);
    const auto started = std::chrono::steady_clock::now();
    CHECK(ring.drain(UINT64_MAX) == HWSI_OK);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    CHECK(elapsed_ms < 200);

    AcquiredFrame ready{};
    CHECK(ring.acquireSlot(UINT64_MAX,
                           ready.slot_index,
                           ready.generation,
                           ready.width,
                           ready.height) == HWSI_OK);
    CHECK(submit_and_complete(ring, ready, 1u));
    CHECK(ring.waitForReadyFrame(UINT64_MAX) == HWSI_OK);

    AcquiredFrame held{};
    CHECK(acquire_frame(ring, 0u, held));
    CHECK(acquire_frame(ring, 0u, held));
    CHECK(acquire_frame(ring, 0u, held));
    release_blocked_acquire(ring);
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
            if (ring.markSubmitted(frame.slot_index, frame.generation, id) != HWSI_OK) {
                ++producer_errors;
            } else if (ring.markRenderCompleted(frame.slot_index, frame.generation, id) != HWSI_OK) {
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
            ring.finishPresenting(frame.slot_index,
                                  frame.generation,
                                  frame.present_id,
                                  dropped ? 0u : 3'000'000'000u + frame.present_id,
                                  1'000u + frame.present_id,
                                  2'000u,
                                  dropped);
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
    const std::uint32_t receipt_count = ring.takeReceipts(
        receipts.data(), static_cast<std::uint32_t>(receipts.size()));
    CHECK(receipt_count == static_cast<std::uint32_t>(frame_count));
    const ReceiptTally tally = tally_receipts(receipts, receipt_count);
    CHECK(tally.invalid == 0u);
    CHECK(tally.superseded + tally.dropped + tally.presented ==
          static_cast<std::uint32_t>(frame_count));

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
    test_rapid_superseding_has_receipts_and_no_leaks();
    test_resize_generation_invalidation();
    test_nil_drawable_and_present_receipt_accuracy();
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
    test_shutdown_retires_ready_latest();
    test_complete_after_shutdown_retires_submitted();
    test_drain_after_shutdown_while_presenting();
    test_drain_waits_for_every_active_state();
    test_uint64_max_timeout_does_not_overflow();
    test_multithreaded_producer_presenter_stress();

    if (g_failures != 0) {
        std::cerr << g_failures << " presenter logic test failure(s)\n";
        return 1;
    }
    std::cout << "test_presenter_logic: all tests passed\n";
    return 0;
}
