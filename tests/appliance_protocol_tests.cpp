#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>

#include "sorx/protocol/sobp_v1.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <span>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

namespace allocation_probe {

std::atomic<bool> armed{false};
std::atomic<std::size_t> allocation_count{0U};

void record_allocation() noexcept {
    if (armed.load(std::memory_order_relaxed)) {
        allocation_count.fetch_add(1U, std::memory_order_relaxed);
    }
}

[[nodiscard]] void* allocate(const std::size_t requested_size) {
    record_allocation();
    if (void* const memory = std::malloc(requested_size == 0U ? 1U : requested_size)) {
        return memory;
    }
    throw std::bad_alloc{};
}

[[nodiscard]] void* allocate_aligned(
    const std::size_t requested_size,
    const std::size_t alignment) {
    record_allocation();
#if defined(_MSC_VER)
    if (void* const memory =
            _aligned_malloc(requested_size == 0U ? 1U : requested_size, alignment)) {
        return memory;
    }
#else
    const auto nonzero_size = requested_size == 0U ? 1U : requested_size;
    const auto rounded_size =
        ((nonzero_size + alignment - 1U) / alignment) * alignment;
    if (void* const memory = std::aligned_alloc(alignment, rounded_size)) {
        return memory;
    }
#endif
    throw std::bad_alloc{};
}

void deallocate_aligned(void* const memory) noexcept {
#if defined(_MSC_VER)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

class Scope final {
public:
    Scope() noexcept {
        allocation_count.store(0U, std::memory_order_relaxed);
        armed.store(true, std::memory_order_relaxed);
    }

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    ~Scope() { armed.store(false, std::memory_order_relaxed); }

    [[nodiscard]] std::size_t allocations() const noexcept {
        return allocation_count.load(std::memory_order_relaxed);
    }
};

}  // namespace allocation_probe

void* operator new(const std::size_t size) {
    return allocation_probe::allocate(size);
}

void* operator new[](const std::size_t size) {
    return allocation_probe::allocate(size);
}

void operator delete(void* const memory) noexcept { std::free(memory); }
void operator delete[](void* const memory) noexcept { std::free(memory); }
void operator delete(void* const memory, const std::size_t) noexcept {
    std::free(memory);
}
void operator delete[](void* const memory, const std::size_t) noexcept {
    std::free(memory);
}

void* operator new(
    const std::size_t size,
    const std::align_val_t alignment) {
    return allocation_probe::allocate_aligned(
        size, static_cast<std::size_t>(alignment));
}

void* operator new[](
    const std::size_t size,
    const std::align_val_t alignment) {
    return allocation_probe::allocate_aligned(
        size, static_cast<std::size_t>(alignment));
}

void operator delete(
    void* const memory,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

void operator delete[](
    void* const memory,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

void operator delete(
    void* const memory,
    const std::size_t,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

void operator delete[](
    void* const memory,
    const std::size_t,
    const std::align_val_t) noexcept {
    allocation_probe::deallocate_aligned(memory);
}

namespace {

namespace wire = sorx::protocol::sobp_v1;

template <typename Payload>
[[nodiscard]] wire::Message message(
    Payload payload,
    const std::uint64_t sequence,
    const std::uint64_t request_id = 0U) {
    wire::Message result;
    result.payload = std::move(payload);
    result.header.message_type = wire::message_type_of(result.payload);
    result.header.session_id = 77U;
    result.header.sequence = sequence;
    result.header.request_id = request_id;
    result.header.send_time_ns = 123'456U + sequence;
    return result;
}

[[nodiscard]] wire::LogonPayload logon_payload() {
    wire::LogonPayload value;
    value.client_instance_id = 9001U;
    value.heartbeat_interval_ms = 100U;
    assert(wire::assign_text(value.account_context, "ACCOUNT-A"));
    return value;
}

[[nodiscard]] wire::NewOrderPayload new_order(
    const std::uint64_t quantity = 25U) {
    wire::NewOrderPayload value;
    value.parent_order_id = 1001U;
    value.instrument_id = 7U;
    value.side = wire::Side::Buy;
    value.intent = wire::RoutingIntent::AggressiveIoc;
    value.quantity = quantity;
    value.limit_price = 10'050;
    assert(wire::assign_text(value.client_order_id, "CLIENT-ORDER-1"));
    return value;
}

void codec_round_trip_tests() {
    wire::CancelOrderPayload cancel;
    cancel.parent_order_id = 1001U;
    assert(wire::assign_text(cancel.client_order_id, "CLIENT-CANCEL-1"));
    wire::ReplaceOrderPayload replace;
    replace.parent_order_id = 1001U;
    replace.new_total_quantity = 30U;
    replace.new_limit_price = 10'040;
    assert(wire::assign_text(replace.client_order_id, "CLIENT-REPLACE-1"));
    wire::MassCancelPayload mass_cancel;
    mass_cancel.scope = wire::MassCancelScope::InstrumentAndVenue;
    mass_cancel.instrument_id = 7U;
    mass_cancel.venue_id = 2U;
    assert(wire::assign_text(mass_cancel.client_order_id, "CLIENT-MASS-1"));
    wire::RejectPayload reject;
    reject.rejected_request_id = 10U;
    reject.code = wire::RejectCode::RiskRejected;
    reject.rejected_type = wire::MessageType::NewOrder;
    assert(wire::assign_text(reject.detail, "notional limit"));
    wire::ExecutionPayload execution;
    execution.originating_request_id = 10U;
    execution.parent_order_id = 1001U;
    execution.child_order_id = 2001U;
    execution.venue_id = 2U;
    execution.status = wire::ExecutionStatus::PartiallyFilled;
    execution.side = wire::Side::Buy;
    execution.last_quantity = 5U;
    execution.last_price = 10'050;
    execution.cumulative_quantity = 5U;
    execution.leaves_quantity = 20U;
    assert(wire::assign_text(execution.execution_id, "EXEC-1"));
    wire::StatusPayload status;
    status.status = wire::ApplianceStatus::Ready;
    status.routing_enabled = true;
    status.last_ingress_sequence = 88U;
    status.normal_credits_available = 100U;
    status.cancel_credits_available = 20U;
    assert(wire::assign_text(status.detail, "operational"));

    std::vector<wire::Message> messages;
    messages.push_back(message(logon_payload(), 1U));
    messages.push_back(message(wire::HeartbeatPayload{1U, 2U}, 2U));
    messages.push_back(message(new_order(), 3U, 10U));
    messages.push_back(message(cancel, 4U, 11U));
    messages.push_back(message(replace, 5U, 12U));
    messages.push_back(message(mass_cancel, 6U, 13U));
    messages.push_back(message(
        wire::DurableAckPayload{10U, 50U, 60U, wire::MessageType::NewOrder},
        7U,
        10U));
    messages.push_back(message(reject, 8U, 10U));
    messages.push_back(message(execution, 9U, 10U));
    messages.push_back(message(status, 10U, 14U));

    std::size_t hot_path_allocations = 0U;
    {
        allocation_probe::Scope allocation_scope;
        for (const auto& original : messages) {
            std::array<std::byte, wire::maximum_frame_size> storage{};
            const auto encoded = wire::encode_to(original, storage);
            assert(encoded);
            assert(encoded.bytes_written == wire::header_size +
                       wire::payload_size(original.header.message_type));
            const auto frame = std::span<const std::byte>{storage}.first(
                encoded.bytes_written);
            const auto decoded = wire::decode(frame);
            assert(decoded);
            assert(decoded.message->header.message_type ==
                   original.header.message_type);
            assert(decoded.message->header.session_id == original.header.session_id);
            assert(decoded.message->header.sequence == original.header.sequence);
            assert(decoded.message->header.request_id == original.header.request_id);
            assert(decoded.message->payload == original.payload);
            assert(wire::request_fingerprint(original) ==
                   wire::request_fingerprint(
                       original.header.message_type,
                       frame.subspan(wire::header_size)));
            const auto stored_checksum =
                (static_cast<std::uint32_t>(
                     std::to_integer<std::uint8_t>(frame[wire::crc_offset])) << 24U) |
                (static_cast<std::uint32_t>(
                     std::to_integer<std::uint8_t>(frame[wire::crc_offset + 1U])) <<
                 16U) |
                (static_cast<std::uint32_t>(
                     std::to_integer<std::uint8_t>(frame[wire::crc_offset + 2U])) <<
                 8U) |
                static_cast<std::uint32_t>(
                    std::to_integer<std::uint8_t>(frame[wire::crc_offset + 3U]));
            assert(wire::frame_crc32c(frame) == stored_checksum);
        }
        hot_path_allocations = allocation_scope.allocations();
    }
    assert(hot_path_allocations == 0U);

    const std::array<std::byte, 9U> check{
        std::byte{'1'}, std::byte{'2'}, std::byte{'3'}, std::byte{'4'},
        std::byte{'5'}, std::byte{'6'}, std::byte{'7'}, std::byte{'8'},
        std::byte{'9'}};
    assert(wire::crc32c(check) == 0xE3069283U);

    auto encoded = wire::encode(messages[2]);
    assert(encoded);
    encoded.bytes.back() ^= std::byte{1U};
    assert(wire::decode(encoded.bytes).error == wire::ProtocolError::ChecksumMismatch);
    assert(wire::decode(std::span<const std::byte>{encoded.bytes}.first(63U)).error ==
           wire::ProtocolError::FrameTooShort);

    auto invalid = message(new_order(), 1U, 1U);
    std::get<wire::NewOrderPayload>(invalid.payload).side =
        static_cast<wire::Side>(99U);
    encoded = wire::encode(invalid);
    assert(encoded);
    assert(wire::decode(encoded.bytes).error == wire::ProtocolError::InvalidValue);

    std::array<std::byte, 8U> too_small{};
    assert(wire::encode_to(messages[0], too_small).error ==
           wire::ProtocolError::FrameTooShort);
}

void session_and_credit_tests() {
    wire::SessionPolicy client_policy;
    client_policy.local_role = wire::EndpointRole::Client;
    client_policy.session_id = 77U;
    client_policy.maximum_normal_credits = 8U;
    client_policy.maximum_cancel_credits = 8U;
    client_policy.request_history_capacity = 8U;
    wire::SessionPolicy server_policy = client_policy;
    server_policy.local_role = wire::EndpointRole::Server;
    wire::SessionValidator client{client_policy};
    wire::SessionValidator server{server_policy};
    const auto client_in_capacity = client.inbound_request_storage_capacity();
    const auto client_out_capacity = client.outbound_request_storage_capacity();
    const auto server_in_capacity = server.inbound_request_storage_capacity();

    std::size_t hot_path_allocations = 0U;
    {
        allocation_probe::Scope allocation_scope;
        auto client_logon = message(logon_payload(), 1U);
        assert(client.validate_outbound(client_logon).accepted());
        assert(server.validate_inbound(client_logon, 900'000'000U).accepted());
        auto server_logon = message(logon_payload(), 1U);
        server_logon.header.flags = wire::flag(wire::HeaderFlag::Response);
        server_logon.header.normal_credit_grant = 4U;
        server_logon.header.cancel_credit_grant = 2U;
        assert(server.validate_outbound(server_logon).accepted());
        assert(client.validate_inbound(server_logon, 1'000'000'000U).accepted());
        assert(client.state() == wire::SessionState::Established);
        assert(server.state() == wire::SessionState::Established);
        assert(client.local_credits() == (wire::CreditBalance{4U, 2U}));
        assert(server.peer_credits() == (wire::CreditBalance{4U, 2U}));

        auto order = message(new_order(), 2U, 101U);
        order.header.normal_credit_consumed = 1U;
        assert(client.validate_outbound(order).disposition ==
               wire::SessionDisposition::Accept);
        assert(server.validate_inbound(order, 1'010'000'000U).disposition ==
               wire::SessionDisposition::Accept);

        order.header.sequence = 3U;
        order.header.flags = wire::flag(wire::HeaderFlag::Retransmission);
        assert(client.validate_outbound(order).disposition ==
               wire::SessionDisposition::IdempotentReplay);
        assert(server.validate_inbound(order, 1'020'000'000U).disposition ==
               wire::SessionDisposition::IdempotentReplay);

        wire::CancelOrderPayload cancel;
        cancel.parent_order_id = 1001U;
        assert(wire::assign_text(cancel.client_order_id, "CANCEL-1"));
        auto cancel_message = message(cancel, 4U, 102U);
        cancel_message.header.cancel_credit_consumed = 1U;
        assert(client.validate_outbound(cancel_message).accepted());
        assert(server.validate_inbound(cancel_message, 1'030'000'000U).accepted());

        assert(client.inbound_request_storage_capacity() == client_in_capacity);
        assert(client.outbound_request_storage_capacity() == client_out_capacity);
        assert(server.inbound_request_storage_capacity() == server_in_capacity);
        assert(client.heartbeat_expired(1'301'000'001U));

        auto conflicting = message(new_order(26U), 5U, 101U);
        conflicting.header.normal_credit_consumed = 1U;
        const auto conflict = client.validate_outbound(conflicting);
        assert(!conflict.accepted());
        assert(conflict.error == wire::SessionError::DuplicateRequestConflict);
        assert(client.state() == wire::SessionState::Failed);
        hot_path_allocations = allocation_scope.allocations();
    }
    assert(hot_path_allocations == 0U);

    wire::SessionValidator exhausted_client{client_policy};
    wire::SessionValidator exhausted_server{server_policy};
    auto exhausted_client_logon = message(logon_payload(), 1U);
    assert(exhausted_client.validate_outbound(exhausted_client_logon).accepted());
    assert(exhausted_server.validate_inbound(
               exhausted_client_logon, 2'000'000'000U)
               .accepted());
    auto exhausted_server_logon = message(logon_payload(), 1U);
    exhausted_server_logon.header.flags =
        wire::flag(wire::HeaderFlag::Response);
    assert(exhausted_server.validate_outbound(exhausted_server_logon).accepted());
    assert(exhausted_client.validate_inbound(
               exhausted_server_logon, 2'000'000'001U)
               .accepted());

    auto exhausted_order = message(new_order(), 2U, 201U);
    exhausted_order.header.normal_credit_consumed = 1U;
    assert(exhausted_client.validate_outbound(exhausted_order).error ==
           wire::SessionError::NormalCreditsExhausted);
    assert(exhausted_server.validate_inbound(
               exhausted_order, 2'000'000'002U)
               .error == wire::SessionError::NormalCreditsExhausted);
    assert(exhausted_client.next_outbound_sequence() == 3U);
    assert(exhausted_server.next_inbound_sequence() == 3U);

    wire::CancelOrderPayload exhausted_cancel;
    exhausted_cancel.parent_order_id = 1001U;
    assert(wire::assign_text(exhausted_cancel.client_order_id, "CANCEL-EMPTY"));
    auto exhausted_cancel_message = message(exhausted_cancel, 3U, 202U);
    exhausted_cancel_message.header.cancel_credit_consumed = 1U;
    assert(exhausted_client.validate_outbound(exhausted_cancel_message).error ==
           wire::SessionError::CancelCreditsExhausted);
    assert(exhausted_server.validate_inbound(
               exhausted_cancel_message, 2'000'000'003U)
               .error == wire::SessionError::CancelCreditsExhausted);
    assert(exhausted_client.next_outbound_sequence() == 4U);
    assert(exhausted_server.next_inbound_sequence() == 4U);
    assert(exhausted_client.state() == wire::SessionState::Established);
    assert(exhausted_server.state() == wire::SessionState::Established);
}

}  // namespace

int main() {
    codec_round_trip_tests();
    session_and_credit_tests();
    return 0;
}
