#pragma once

#include "sorx/appliance/daemon.hpp"

namespace sorx::appliance {

// Returns the production QuickFIX + MockXMdSession venue factory backed by
// MockXVenueRuntime (compiled in sorx_quickfix when SORX_ENABLE_QUICKFIX=ON).
[[nodiscard]] DaemonVenueFactory make_quickfix_daemon_venue_factory();

}  // namespace sorx::appliance
