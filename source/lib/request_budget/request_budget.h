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

    // Both return false once the request is over either limit, and keep returning false.
    bool addBytes(size_t count) { return _add(_bytes, count, MAX_BYTES); }
    bool addEntry() { return _add(_entries, 1, MAX_ENTRIES); }

    bool exceeded() const { return _exceeded; }

private:
    bool _add(size_t &used, size_t count, size_t max) {
        if (_exceeded || count > max - used) {
            _exceeded = true;
            return false;
        }
        used += count;
        return true;
    }

    size_t _bytes = 0;
    size_t _entries = 0;
    bool _exceeded = false;
};
