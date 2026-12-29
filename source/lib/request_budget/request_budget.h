// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstddef>
#include <strings.h>

// What HTTP requests may make the web server store before their handler, and so the login, runs.
// ESPAsyncWebServer has no limit of its own: utils/patch_libraries.py copies this header into it
// and patches its parser to use it. Not thread safe: requests are parsed and deleted on the
// AsyncTCP task only.
class RequestBudget {
public:
    // One request: request line, headers and form fields. A browser with Digest credentials sends about 1 KB.
    static constexpr size_t MAX_BYTES = 4096;
    // Added for each header or parameter kept: they take about 57 bytes of internal RAM, however short.
    static constexpr size_t ENTRY_BYTES = 64;
    // All open requests together, for what each one holds beyond FREE_BYTES.
    static constexpr size_t MAX_SERVER_BYTES = 6144;
    // What a request can always hold, whatever the others hold. Enough for a browser with credentials, and
    // for the health check the device makes on itself: if that keeps failing, the device restarts.
    static constexpr size_t FREE_BYTES = 1024;

    RequestBudget() = default;
    RequestBudget(const RequestBudget &) = delete;
    RequestBudget &operator=(const RequestBudget &) = delete;
    ~RequestBudget() { _serverBytes -= _share; }

    // Counts bytes about to be stored. False when this request, or all of them together, are over the limit.
    bool fits(size_t newBytes, size_t storedEntries) {
        _received += newBytes;
        size_t size = _received + storedEntries * ENTRY_BYTES;
        if (size > MAX_BYTES || _serverFull) return false;

        size_t held = size - _dropped;
        size_t share = held > FREE_BYTES ? held - FREE_BYTES : 0;
        size_t serverBytes = _serverBytes - _share + share;
        if (serverBytes > MAX_SERVER_BYTES) {
            _serverFull = true;
            return false;
        }
        _serverBytes = serverBytes;
        _share = share;
        return true;
    }

    // Bytes received but no longer held.
    void drop(size_t bytes) { _dropped += bytes; }

    // Whether the refusal came from the other requests, not from this one.
    bool isServerFull() const { return _serverFull; }

    // The only headers getHeader() and hasHeader() can find. Browsers send many more and nobody reads them.
    static bool keepsHeader(const char *name) {
        static constexpr const char *KEPT[] = {"If-None-Match", "X-MD5"};
        for (const char *kept : KEPT) {
            if (strcasecmp(name, kept) == 0) return true;
        }
        return false;
    }

private:
    static inline size_t _serverBytes = 0;

    size_t _received = 0;
    size_t _dropped = 0;
    size_t _share = 0;  // counted in _serverBytes
    bool _serverFull = false;
};
