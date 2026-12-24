// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "log_condenser.h"
#include "duration_format.h"
#include <cstdio>
#include <cstring>

namespace LogCondenser {

// FNV-1a, 64 bit
static constexpr uint64_t HASH_SEED = 14695981039346656037ULL;
static constexpr uint64_t HASH_PRIME = 1099511628211ULL;

static uint64_t hashByte(uint64_t hash, uint8_t value) { return (hash ^ value) * HASH_PRIME; }

static bool isDigit(char c) { return c >= '0' && c <= '9'; }

static uint64_t hashText(uint64_t hash, const char* text) {
    for (; *text != '\0'; text++) {
        if (!isDigit(*text)) hash = hashByte(hash, (uint8_t)*text);
        else if (!isDigit(text[1])) hash = hashByte(hash, '0'); // One mark per number, whatever its length
    }
    return hashByte(hash, 0); // Terminator included, so "ab" + "c" differs from "a" + "bc"
}

// Log lines from different tasks can arrive slightly out of order
static uint64_t elapsedMs(uint64_t fromMs, uint64_t toMs) { return toMs > fromMs ? toMs - fromMs : 0; }

uint64_t lineKey(uint8_t level, const char* file, const char* function, const char* message) {
    uint64_t hash = hashByte(HASH_SEED, level);
    hash = hashText(hash, file);
    hash = hashText(hash, function);
    return hashText(hash, message);
}

int countLine(Slot (&slots)[SLOT_COUNT], uint64_t key, uint64_t nowMs, bool canSend) {
    // A new line takes the slot with the fewest lines (a free one first), so that a crowd of
    // one-off lines cannot push out the one that is repeating
    Slot* target = nullptr;
    bool tracked = false;
    for (Slot& slot : slots) {
        if (slot.key == key && slot.sent + slot.held > 0) {
            target = &slot;
            tracked = true;
            break;
        }
        if (slot.held == 0 && (target == nullptr || slot.sent < target->sent)) target = &slot;
    }
    if (target == nullptr) return NOT_HELD;
    if (!tracked) *target = {key, nowMs, 0, 0};

    if (canSend && target->sent < MAX_LINES_PER_WINDOW) {
        target->sent++;
        return NOT_HELD;
    }
    target->held++;
    return (int)(target - slots);
}

uint32_t closeIfExpired(Slot& slot, uint64_t nowMs) {
    if (elapsedMs(slot.windowStartMs, nowMs) < WINDOW_MS) return 0;
    const uint32_t held = slot.held;
    slot.sent = 0;
    slot.held = 0;
    return held;
}

void appendRepeatCount(char* message, size_t messageSize, uint32_t heldLines, uint64_t windowStartMs, uint64_t lastLineMs) {
    if (heldLines < 2) return;

    char duration[DURATION_FORMAT_BUFFER_SIZE];
    DurationFormat::humanizeDuration(elapsedMs(windowStartMs, lastLineMs), duration, sizeof(duration));
    char suffix[64];
    size_t suffixLength = (size_t)snprintf(suffix, sizeof(suffix), " (repeated %lu more times in %s)", (unsigned long)heldLines, duration);
    if (suffixLength >= messageSize) return;

    size_t length = strlen(message);
    size_t maxLength = messageSize - 1 - suffixLength;
    if (length > maxLength) {
        length = maxLength;
        while (length > 0 && ((uint8_t)message[length] & 0xC0) == 0x80) length--; // Never cut inside a UTF-8 character
    }
    memcpy(message + length, suffix, suffixLength + 1);
}

}  // namespace LogCondenser
