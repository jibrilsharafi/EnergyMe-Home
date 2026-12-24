// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

// Pure decision logic that keeps log lines from flooding the cloud.
//
// Repeating lines: the first WHOLE_LINES occurrences are sent as they are. After that the
// lines are held and only a summary goes out: the last one, with the number of lines it
// stands for. Summaries get rarer while the line goes on: after 1, 4 and 16 minutes, then
// every hour. After QUIET_MS without the line, it counts as new again.
//
// Total: every message spends credit, which comes back at one message per MESSAGE_COST_MS.
// So between two restarts a day costs at most CREDIT_MAX_MS / MESSAGE_COST_MS + 1440
// messages. Without credit, or without room in the queue, lines are held from the first.
//
// Every held line is counted: those that find all the slots busy share OTHERS_SLOT. The
// state is in RAM, so what is held when the device crashes is lost.
//
// Lines are the same when level, file, function and message match, numbers aside: the
// format string is not available here, only the formatted message. So lines that differ
// only by a number (a channel, an HTTP code, a 0x address) share one count.

namespace LogCondenser {

// Above the 17 lines that a per-channel loop can log in one go
constexpr uint32_t WHOLE_LINES = 20;
constexpr uint64_t FIRST_SUMMARY_MS = 60ULL * 1000;
constexpr uint64_t LAST_SUMMARY_MS = 60ULL * 60 * 1000;
constexpr uint64_t SUMMARY_MULTIPLIER = 4;
constexpr uint64_t QUIET_MS = 6ULL * 60 * 60 * 1000;
constexpr uint64_t MESSAGE_COST_MS = 60ULL * 1000;
constexpr uint64_t CREDIT_MAX_MS = 500 * MESSAGE_COST_MS;
constexpr size_t SLOT_COUNT = 65;
constexpr int OTHERS_SLOT = SLOT_COUNT - 1;
constexpr int NOT_HELD = -1;

struct Slot {
    uint64_t key;
    uint64_t lastLineMs;
    uint64_t heldSinceMs;
    uint32_t sent;
    uint32_t held;
    uint32_t summaries;
};

struct State {
    Slot slots[SLOT_COUNT] = {};
    uint64_t creditMs = CREDIT_MAX_MS;
    uint64_t creditUpdatedMs = 0;
    size_t nextSummarySlot = 0;
};

uint64_t lineKey(uint8_t level, const char* file, const char* function, const char* message);

// Counts the line. Returns the index of its slot when the line must be held, NOT_HELD when
// it must be sent. Due summaries have to be taken first, until takeSummary() has none.
int countLine(State& state, uint64_t key, uint64_t nowMs, bool hasRoom);

// Takes the next summary that is due and can be sent. Returns its slot and how many lines it
// stands for, or NOT_HELD when there is none. Goes round the slots, so that each has its turn
// when credit is short. With nowMs = UINT64_MAX every summary is due.
int takeSummary(State& state, uint64_t nowMs, bool hasRoom, uint32_t& heldLines);

// Appends to the line that stands for the held ones how many more there were, shortening it
// if there is no room: " (repeated N more times in T)", or " (and N more lines of other kinds
// in T)" for OTHERS_SLOT.
void appendCount(char* message, size_t messageSize, int slot, uint32_t heldLines, uint64_t heldSinceMs, uint64_t lastLineMs);

}  // namespace LogCondenser
