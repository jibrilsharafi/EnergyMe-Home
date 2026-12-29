// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstddef>

// What one HTTP request may make the web server store before its handler, and so the login, runs.
// ESPAsyncWebServer has no limit of its own: utils/patch_libraries.py copies this header into it
// and patches its parser to use it.
class RequestBudget {
public:
    // Request line, headers and form fields. A browser with Digest credentials sends about 1 KB.
    static constexpr size_t MAX_BYTES = 4096;
    // Headers and parameters: each takes about 57 bytes of internal RAM, however short it is.
    static constexpr size_t MAX_ENTRIES = 64;

    // Counts bytes about to be stored. False once they, or the entries already stored, are over the limit.
    bool fits(size_t newBytes, size_t storedEntries) {
        _bytes += newBytes;
        return _bytes <= MAX_BYTES && storedEntries <= MAX_ENTRIES;
    }

private:
    size_t _bytes = 0;
};
