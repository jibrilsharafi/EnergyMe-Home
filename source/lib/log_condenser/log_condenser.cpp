// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "log_condenser.h"
#include "backoff_schedule.h"
#include "duration_format.h"
#include <cctype>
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
        if (!isDigit(*text)) {
            hash = hashByte(hash, (uint8_t)*text);
            continue;
        }
        hash = hashByte(hash, '0'); // One mark per number, whatever its length
        if (text[0] == '0' && text[1] == 'x') {
            text++;
            while (isxdigit((unsigned char)text[1])) text++;
        } else {
            while (isDigit(text[1])) text++;
        }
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

static bool spendCredit(State& state, uint64_t nowMs) {
    const uint64_t missing = CREDIT_MAX_MS - state.creditMs;
    const uint64_t earned = elapsedMs(state.creditUpdatedMs, nowMs);
    state.creditMs += earned < missing ? earned : missing;
    if (nowMs > state.creditUpdatedMs) state.creditUpdatedMs = nowMs;

    if (state.creditMs < MESSAGE_COST_MS) return false;
    state.creditMs -= MESSAGE_COST_MS;
    return true;
}

int countLine(State& state, uint64_t key, uint64_t nowMs, bool hasRoom) {
    Slot* const others = &state.slots[OTHERS_SLOT];
    Slot* slot = others;
    for (Slot* candidate = state.slots; candidate < others; candidate++) {
        if (candidate->key == key) {
            slot = candidate;
            break;
        }
        // A new line takes the slot unused for longest, unless it still holds lines
        if (candidate->held == 0 && (slot == others || candidate->lastLineMs < slot->lastLineMs)) slot = candidate;
    }
    if (slot != others && slot->key != key) *slot = {key, nowMs, 0, 0, 0, 0};

    slot->lastLineMs = nowMs;
    if (slot->sent < WHOLE_LINES && hasRoom && spendCredit(state, nowMs)) {
        slot->sent++;
        return NOT_HELD;
    }
    if (slot->held == 0) slot->heldSinceMs = nowMs;
    slot->held++;
    return (int)(slot - state.slots);
}

int takeSummary(State& state, uint64_t nowMs, bool hasRoom, uint32_t& heldLines) {
    for (size_t i = 0; i < SLOT_COUNT; i++) {
        const size_t index = (state.nextSummarySlot + i) % SLOT_COUNT;
        Slot& slot = state.slots[index];
        if (slot.held == 0) {
            if (elapsedMs(slot.lastLineMs, nowMs) >= QUIET_MS) slot.sent = slot.summaries = 0;
            continue;
        }
        const uint64_t period = BackoffSchedule::delayForAttempt(slot.summaries + 1, FIRST_SUMMARY_MS, LAST_SUMMARY_MS, SUMMARY_MULTIPLIER);
        if (elapsedMs(slot.heldSinceMs, nowMs) < period) continue;
        if (!hasRoom || !spendCredit(state, nowMs)) return NOT_HELD;

        heldLines = slot.held;
        slot.held = 0;
        slot.summaries++;
        state.nextSummarySlot = index + 1;
        return (int)index;
    }
    return NOT_HELD;
}

void appendCount(char* message, size_t messageSize, int slot, uint32_t heldLines, uint64_t heldSinceMs, uint64_t lastLineMs) {
    if (heldLines < 2) return;

    char duration[DURATION_FORMAT_BUFFER_SIZE];
    DurationFormat::humanizeDuration(elapsedMs(heldSinceMs, lastLineMs), duration, sizeof(duration));
    char suffix[80];
    const size_t suffixLength = (size_t)snprintf(
        suffix, sizeof(suffix), slot == OTHERS_SLOT ? " (and %lu more lines of other kinds in %s)" : " (repeated %lu more times in %s)",
        (unsigned long)(heldLines - 1), duration);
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
