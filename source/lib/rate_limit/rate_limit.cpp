// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include "rate_limit.h"

namespace RateLimit {

bool allow(Window &window, uint32_t maxRequests, uint32_t windowSeconds, uint64_t nowMs, uint32_t &retryAfterSeconds) {
    const uint64_t windowMs = uint64_t(windowSeconds) * 1000;
    if (window.count == 0 || nowMs - window.startMs >= windowMs) {
        window.startMs = nowMs;
        window.count = 0;
    }

    retryAfterSeconds = 0;
    if (window.count < maxRequests) {
        window.count++;
        return true;
    }

    retryAfterSeconds = uint32_t((windowMs - (nowMs - window.startMs) + 999) / 1000);
    return false;
}

}  // namespace RateLimit
