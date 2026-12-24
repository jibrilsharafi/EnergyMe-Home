// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

// Pure decision logic that keeps one repeating log line from flooding the cloud.
//
// The first MAX_LINES_PER_WINDOW occurrences of a line are sent as they are. The ones
// after that are held until WINDOW_MS has passed since the first, then the last of them
// is sent with the number of lines it stands for. A line that keeps repeating therefore
// costs MAX_LINES_PER_WINDOW + 1 messages per window, whatever its rate. Lines are also
// held when there is no room to send them, so a long outage keeps their count.
//
// Lines are the same when level, file, function and message match, numbers aside: the
// format string is not available here, only the formatted message. So lines that differ
// only by a number (a channel, an HTTP code) share one count.
//
// With every slot busy holding lines, a new one is sent untracked rather than lost.

namespace LogCondenser {

// Above the 17 lines that a per-channel loop can log in one go
constexpr uint32_t MAX_LINES_PER_WINDOW = 20;
constexpr uint64_t WINDOW_MS = 10ULL * 60 * 1000;
constexpr size_t SLOT_COUNT = 32;
constexpr int NOT_HELD = -1;

struct Slot {
    uint64_t key;
    uint64_t windowStartMs;
    uint32_t sent;
    uint32_t held; // The slot is free when both counts are 0
};

uint64_t lineKey(uint8_t level, const char* file, const char* function, const char* message);

// Counts the line. Returns the index of its slot when the line must be held, NOT_HELD when
// it must be sent. Expired windows have to be closed first, with closeIfExpired().
int countLine(Slot (&slots)[SLOT_COUNT], uint64_t key, uint64_t nowMs, bool canSend);

// Frees the slot once its window is over. Returns how many lines were held in it.
uint32_t closeIfExpired(Slot& slot, uint64_t nowMs);

// Appends " (repeated N more times in T)", shortening the message if there is no room.
// A single held line is left as it is.
void appendRepeatCount(char* message, size_t messageSize, uint32_t heldLines, uint64_t windowStartMs, uint64_t lastLineMs);

}  // namespace LogCondenser
