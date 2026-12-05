#include "sorx/fastpath/contracts.hpp"

namespace sorx::fastpath {

CommitGatedOrderEntrySession::CommitGatedOrderEntrySession(
    const CommitGatePolicy policy,
    const recorder::ICommitLog& commit_log,
    IFrameTransport& transport) noexcept
    : policy_(policy), commit_log_(&commit_log), transport_(&transport) {}

SendResult CommitGatedOrderEntrySession::try_send(
    const EncodedFrame& frame,
    const recorder::CommitSeq commit_seq) noexcept {
    if (!frame.valid()) {
        return SendResult::InvalidFrame;
    }
    if (policy_.venue_id == 0U || policy_.venue_session_id == 0U ||
        policy_.venue_session_epoch == 0U ||
        frame.venue_id != policy_.venue_id ||
        frame.venue_session_id != policy_.venue_session_id ||
        frame.venue_session_epoch != policy_.venue_session_epoch) {
        return SendResult::WrongVenue;
    }
    if (attempt_replayed_or_too_old(frame.dispatch_attempt_id)) {
        return SendResult::DuplicateOrExpiredAttempt;
    }
    if (commit_log_ == nullptr || transport_ == nullptr ||
        commit_seq == recorder::kInvalidCommitSeq ||
        commit_seq > commit_log_->durable_high_water() ||
        (policy_.leadership_epoch != 0U &&
         frame.leadership_epoch != policy_.leadership_epoch) ||
        (policy_.configuration_generation != 0U &&
         frame.configuration_generation != policy_.configuration_generation)) {
        return SendResult::MissingOrUncommittedSeq;
    }

    switch (transport_->try_transmit(frame.bytes())) {
        case TransportWriteResult::Sent:
            mark_attempt_transmitted(frame.dispatch_attempt_id);
            last_transmitted_attempt_id_ = frame.dispatch_attempt_id;
            return SendResult::Sent;
        case TransportWriteResult::WouldBlock:
            return SendResult::WouldBlock;
        case TransportWriteResult::Closed:
            return SendResult::TransportClosed;
        case TransportWriteResult::Failed:
            return SendResult::TransportFailure;
    }
    return SendResult::TransportFailure;
}

std::uint64_t
CommitGatedOrderEntrySession::last_transmitted_attempt_id() const noexcept {
    return last_transmitted_attempt_id_;
}

std::uint64_t
CommitGatedOrderEntrySession::highest_transmitted_attempt_id() const noexcept {
    return highest_transmitted_attempt_id_;
}

bool CommitGatedOrderEntrySession::attempt_replayed_or_too_old(
    const std::uint64_t attempt_id) const noexcept {
    static_assert(
        (kAttemptReplayWindow & (kAttemptReplayWindow - 1U)) == 0U);
    if (attempt_id == 0U) {
        return true;
    }
    if (attempt_id <= highest_transmitted_attempt_id_ &&
        highest_transmitted_attempt_id_ - attempt_id >=
            kAttemptReplayWindow) {
        return true;
    }
    const std::size_t slot = static_cast<std::size_t>(attempt_id) &
        (kAttemptReplayWindow - 1U);
    return transmitted_attempts_[slot] == attempt_id;
}

void CommitGatedOrderEntrySession::mark_attempt_transmitted(
    const std::uint64_t attempt_id) noexcept {
    const std::size_t slot = static_cast<std::size_t>(attempt_id) &
        (kAttemptReplayWindow - 1U);
    transmitted_attempts_[slot] = attempt_id;
    if (attempt_id > highest_transmitted_attempt_id_) {
        highest_transmitted_attempt_id_ = attempt_id;
    }
}

}  // namespace sorx::fastpath
