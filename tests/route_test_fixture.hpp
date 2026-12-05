#pragma once

#include "sorx/dataplane/route_kernel.hpp"
#include <utility>

namespace sorx::test {

inline dataplane::BookSlotView live_slot(md::BookView book, std::uint64_t generation) {
    dataplane::BookSlotView view;
    view.venue = book.venue;
    view.instrument = book.instrument;
    view.adjacency_generation = generation;
    view.market_data_state = book.feed_state;
    view.order_entry_state = OrderEntryState::Ready;
    view.egress_state = EgressState::Ready;
    view.instrument_state = book.trading_state;
    view.feed_epoch = book.feed_session_epoch;
    view.monotonic_receive_time_ns = book.local_receive_time_ns;
    view.monotonic_publication_time_ns = book.local_publication_time_ns;
    view.maximum_quote_age_ns = 20'000;
    view.source_health_generation = 1;
    view.tx_credit_generation = 1;
    view.throttle_generation = 1;
    view.normal_tx_credits = 32;
    view.throttle_credits = 32;
    view.has_book = true;
    view.source_healthy = true;
    view.book = std::move(book);
    return view;
}

inline dataplane::PlanResult plan(const ParentOrder& parent, const CandidateTable& fib,
                                  std::span<const dataplane::BookSlotView> views,
                                  std::size_t maximum_venues = 1) {
    CoreConfiguration config;
    config.maximum_aggressive_venues = maximum_venues;
    config.capacities = {1, 16, 8, 1};
    config.algorithms.push_back({parent.instrument, RoutingAlgorithm::PricePriority});
    config.risk.instruments.push_back(InstrumentRiskLimit::permissive(parent.instrument));
    for (const auto& candidate : fib.find(parent.instrument)->candidates) {
        config.risk.venues.push_back(VenueRiskLimit::permissive(candidate.venue));
    }
    dataplane::RouteKernel kernel(config, fib, dataplane::WireIdentityMode::ReferenceGeneric);
    return kernel.plan(parent, views, 10'000);
}

}  // namespace sorx::test
