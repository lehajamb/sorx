#pragma once

#include "sorx/order_core.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace sorx {

struct TranscriptEvent {
    std::uint64_t ingress_sequence{0U};
    std::uint16_t kind{0U};
    std::vector<std::byte> payload;

    friend bool operator==(const TranscriptEvent&, const TranscriptEvent&) = default;
};

class TranscriptCodec {
public:
    static std::vector<std::byte> encode(std::span<const TranscriptEvent> events);
    static std::vector<TranscriptEvent> decode(std::span<const std::byte> bytes);
};

class TranscriptReplay {
public:
    using Apply = std::function<std::vector<std::byte>(const TranscriptEvent&)>;

    static std::vector<std::byte> run(
        std::span<const TranscriptEvent> input,
        const Apply& apply);
};

// Stable, protocol-neutral event tags for normalized coordinator input. These
// are deliberately independent of CoreEventPayload's std::variant index.
enum class CoreTranscriptEventKind : std::uint16_t {
    ParentSubmit = 1U,
    ParentCancel = 2U,
    ParentReplace = 3U,
    CandidateTablePublished = 4U,
    RuntimeViewPublished = 5U,
    OrderEntrySession = 6U,
    DispatchStarted = 7U,
    LocalDispatch = 8U,
    ExecutionReport = 9U,
    DispatchTimeout = 10U,
    KillSwitch = 11U,
    RoutingGate = 12U,
    Reconciliation = 13U,
};

// Canonical serialization for the complete normalized runtime input surface.
// No raw venue-protocol or clock-duration fields are introduced here.
class CoreEventTranscriptCodec final {
public:
    static std::vector<std::byte> encode_payload(const CoreEvent& event);
    static bool encode_payload_into(const CoreEvent& event, std::vector<std::byte>& output,
                                    std::size_t maximum_bytes);
    // Decodes a committed journal DeterministicRecord when record_type is one
    // of the 13 normalized input record kinds at kDeterministicRecordVersion.
    // Returns std::nullopt for derived output records (e.g. RouteDecision,
    // ChildPrepared) and throws std::runtime_error on unsupported versions,
    // unknown record types, or non-canonical payloads.
    static std::optional<CoreEvent> decode_audit_record(
        std::uint16_t record_type,
        std::uint16_t record_version,
        std::uint64_t ingress_sequence,
        std::span<const std::byte> payload);
    static std::vector<std::byte> encode(std::span<const CoreEvent> events);
    static void encode_into(std::span<const CoreEvent> events, std::vector<std::byte>& output);
    static std::vector<CoreEvent> decode(std::span<const std::byte> bytes);
};

}  // namespace sorx


