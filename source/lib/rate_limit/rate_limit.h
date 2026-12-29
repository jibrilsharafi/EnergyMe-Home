// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstdint>

// Request ceiling over a fixed window, with a memory cost that does not depend on the traffic.
// The library's AsyncRateLimitMiddleware keeps a list node for every request in the window.
namespace RateLimit {

struct Window {
    uint64_t startMs = 0;
    uint32_t count = 0;
};

// Counts one request. Returns false when it is over the ceiling, with retryAfterSeconds set to
// the whole seconds left in the window, never zero. nowMs comes from a monotonic clock.
bool allow(Window &window, uint32_t maxRequests, uint32_t windowSeconds, uint64_t nowMs, uint32_t &retryAfterSeconds);

}  // namespace RateLimit
