#ifdef NDEBUG
#undef NDEBUG
#endif

#include "sorx/fastpath/contracts.hpp"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <new>
#include <span>

namespace {

std::atomic<std::size_t> allocation_calls{};
std::atomic<bool> allocation_probe_armed{false};

}  // namespace

void* operator new(const std::size_t size) {
    if (allocation_probe_armed.load(std::memory_order_relaxed)) {
        allocation_calls.fetch_add(1U, std::memory_order_relaxed);
    }
    if (void* const value = std::malloc(size == 0U ? 1U : size)) {
        return value;
    }
    throw std::bad_alloc{};
}

void operator delete(void* const value) noexcept { std::free(value); }
void operator delete(void* const value, const std::size_t) noexcept {
    std::free(value);
}

namespace {

class CountingTransport final : public sorx::fastpath::IFrameTransport {
public:
    [[nodiscard]] sorx::fastpath::TransportWriteResult try_transmit(
        const std::span<const std::byte> frame) noexcept override {
        ++calls;
        last_size = frame.size();
        return result;
    }

    sorx::fastpath::TransportWriteResult result{
        sorx::fastpath::TransportWriteResult::Sent};
    std::size_t calls{};
    std::size_t last_size{};
};

}  // namespace

int main() {
    using namespace sorx;

    recorder::InMemoryCommitLog commit_log({8U, 1U, 1U, false});
    fastpath::EncodedFrame frame;
    frame.venue_id = 9U;
    frame.child_id = 41U;
    frame.dispatch_attempt_id = 101U;
    frame.leadership_epoch = 7U;
    frame.configuration_generation = 13U;
    frame.venue_session_id = 55U;
    frame.venue_session_epoch = 66U;
    frame.ownership_generation = 1U;
    frame.size = 2U;
    frame.storage[0] = std::byte{0x01};
    frame.storage[1] = std::byte{0x02};

    CountingTransport transport;
    fastpath::CommitGatedOrderEntrySession session(
        {9U, 55U, 66U, 7U, 13U},
        commit_log,
        transport);

    // Uncommitted or zero CommitSeq must never reach transport.
    assert(session.try_send(frame, 0U) ==
           fastpath::SendResult::MissingOrUncommittedSeq);
    assert(session.try_send(frame, 1U) ==
           fastpath::SendResult::MissingOrUncommittedSeq);
    assert(transport.calls == 0U);

    const std::array intent_payload{std::byte{0x42}, std::byte{0x43}};
    const recorder::CommitSeq seq = commit_log.commit_sync(
        intent_payload, recorder::DurabilityLane::Normal, 91U, 7U, 13U);
    assert(seq == 1U);
    assert(commit_log.durable_high_water() == 1U);

    // Future sequence beyond durable_high_water() is rejected.
    assert(session.try_send(frame, 2U) ==
           fastpath::SendResult::MissingOrUncommittedSeq);

    auto wrong_epoch = frame;
    wrong_epoch.leadership_epoch = 8U;
    assert(session.try_send(wrong_epoch, seq) ==
           fastpath::SendResult::MissingOrUncommittedSeq);

    auto wrong_gen = frame;
    wrong_gen.configuration_generation = 14U;
    assert(session.try_send(wrong_gen, seq) ==
           fastpath::SendResult::MissingOrUncommittedSeq);

    auto changed_session = frame;
    ++changed_session.venue_session_epoch;
    assert(session.try_send(changed_session, seq) ==
           fastpath::SendResult::WrongVenue);
    assert(transport.calls == 0U);

    // Zero-allocation send once commit_seq <= durable_high_water().
    allocation_calls.store(0U, std::memory_order_relaxed);
    allocation_probe_armed.store(true, std::memory_order_relaxed);
    const fastpath::SendResult sent = session.try_send(frame, seq);
    allocation_probe_armed.store(false, std::memory_order_relaxed);
    assert(allocation_calls.load(std::memory_order_relaxed) == 0U);
    assert(sent == fastpath::SendResult::Sent);
    assert(transport.calls == 1U);
    assert(transport.last_size == 2U);
    assert(session.last_transmitted_attempt_id() == 101U);
    assert(session.highest_transmitted_attempt_id() == 101U);

    // Replay window blocks duplicate attempt_id even with valid commit_seq.
    assert(session.try_send(frame, seq) ==
           fastpath::SendResult::DuplicateOrExpiredAttempt);
    assert(transport.calls == 1U);

    // Unconfigured session policy rejects before transport.
    CountingTransport unconfigured_transport;
    fastpath::CommitGatedOrderEntrySession unconfigured_gate(
        {9U, 0U, 0U},
        commit_log,
        unconfigured_transport);
    fastpath::EncodedFrame later = frame;
    later.child_id = 42U;
    later.dispatch_attempt_id = 102U;
    assert(unconfigured_gate.try_send(later, seq) ==
           fastpath::SendResult::WrongVenue);
    assert(unconfigured_transport.calls == 0U);

    // Priority scheduling may send a newer cancellation attempt before an
    // older queued normal order. Both remain unique and authorized.
    const recorder::CommitSeq cancel_seq = commit_log.commit_sync(
        intent_payload, recorder::DurabilityLane::Cancel, 92U, 7U, 13U);
    assert(cancel_seq == 2U);
    fastpath::EncodedFrame older = frame;
    older.child_id = 100U;
    older.dispatch_attempt_id = 200U;
    fastpath::EncodedFrame newer = frame;
    newer.child_id = 101U;
    newer.dispatch_attempt_id = 201U;
    assert(session.try_send(newer, cancel_seq) == fastpath::SendResult::Sent);
    assert(session.try_send(older, seq) == fastpath::SendResult::Sent);
    assert(session.last_transmitted_attempt_id() == 200U);
    assert(session.highest_transmitted_attempt_id() == 201U);
    assert(session.try_send(newer, cancel_seq) ==
           fastpath::SendResult::DuplicateOrExpiredAttempt);

    return 0;
}
