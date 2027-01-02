#pragma once

#include "kernel/transport/transport.hpp"

#include <harnesscpp/error.hpp>

namespace harnesscpp::detail {

// Initializes libcurl process-wide state once and verifies the minimum version.
[[nodiscard]] Status init_http_client();

// Performs one blocking HTTP POST on the caller's thread using libcurl's easy
// interface. Keeps TLS defaults, timeouts, bounded response accounting, bounded
// non-2xx error-body retention, and exception containment at libcurl callbacks.
[[nodiscard]] Result<TransportResult> http_post(const TransportRequest& request,
                                                const BodyChunkSink& body_sink);

} // namespace harnesscpp::detail
