// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstdint>

// Pure logic that turns the ADE7953 voltage interrupts into dip and swell events (issue #348).
//
// The chip only says when to start looking: SAG fires once, after a half line cycle below its
// threshold, and never again until the voltage is back. OV fires on single samples above its own.
// From there the peak register, read once per line cycle, tells what is going on until the
// voltage has been normal for NORMAL_CYCLES. Otherwise it is read once per accumulation window.
//
// Everything looks at the waveform peak, not at the RMS that EN 50160 defines: the limits are
// the ones of the standard, the measurement is not.
//
// The peak register has no fixed scale (gain, shape of the mains waveform), so it is compared
// with the RMS while the voltage is normal. Until then, and again after a loss of supply, there
// is no reference and no event can start: the voltage coming back is not an event.

namespace VoltageEvents {

constexpr float DIP_RATIO = 0.90f;
constexpr float SWELL_RATIO = 1.10f;
constexpr uint32_t NORMAL_CYCLES = 10; // In a row, to call an event over. Joins what a voltage on the limit or a disturbed cycle would split
constexpr uint32_t MIN_CYCLE_MS = 12;  // Any stretch longer than a half line cycle holds a full peak, a shorter one may not
constexpr uint32_t REFERENCE_WINDOWS = 50; // Normal windows in a row for a reference (10 s at the default sample time)
constexpr float REFERENCE_MIN_CHANGE = 0.005f; // Below this the thresholds in the chip are left as they are
constexpr uint32_t MAX_LOGS_PER_HOUR = 10;

// The nominal voltage set by the user: automatic, or a value the power supply of the meter takes
constexpr uint16_t NOMINAL_AUTOMATIC = 0;
constexpr uint16_t NOMINAL_MIN = 100;
constexpr uint16_t NOMINAL_MAX = 240;

enum class Kind : uint8_t { DIP, SWELL };

struct Thresholds { // In LSB of the peak register
    uint32_t dip;
    uint32_t swell;
};

struct Event {
    Kind kind;
    uint64_t startMs;
    uint32_t durationMs;
    uint16_t nominal;
    float voltage; // Lowest of a dip, highest of a swell. 0 when a dip was too short to be measured
};

struct State {
    // Reference
    uint16_t setNominal = NOMINAL_AUTOMATIC; // The setting it was taken with
    uint16_t nominal = 0; // 0 while there is no reference
    float peakPerVolt = 0.0f;
    uint16_t candidateNominal = 0;
    uint32_t windows = 0;
    float peakPerVoltSum = 0.0f;

    // Open event
    bool isOpen = false;
    Kind kind = Kind::DIP;
    uint64_t startMs = 0;
    uint64_t endMs = 0;        // End of the last cycle outside the limits
    uint64_t cycleStartMs = 0; // Last time the peak register was reset
    uint32_t normalCycles = 0; // In a row, up to now
    bool isMeasured = false;   // At least one full cycle was outside the limits
    uint32_t extremePeak = 0;  // Valid only if isMeasured
};

struct LogBudget {
    uint64_t hourStartMs = 0;
    uint32_t used = 0;
};

bool isValidNominal(uint32_t nominal);

// The nominal set, or the closest of 100, 120 and 230 V. 0 if the voltage is not within its limits
uint16_t nominalFor(float voltage, uint16_t setNominal);

// Same, but always one: also for a voltage outside the limits, which is what a warning looks for
uint16_t nominalInUse(const State& state, float voltage, uint16_t setNominal);

// Feed the RMS and the peak of one accumulation window. Returns true when the thresholds in the
// chip have to be written. While an event is open the peak is ignored, and an RMS that stays
// normal says that the reference is wrong: the event is dropped and the reference taken again.
// Another setNominal does the same.
bool onWindow(State& state, float voltage, uint32_t peak, uint16_t setNominal, Thresholds& thresholds);

// A SAG or OV interrupt. The caller must have reset the peak register at nowMs.
void onInterrupt(State& state, Kind kind, uint64_t startMs, uint64_t nowMs);

// Feed the peak of the line cycle just ended, while an event is open. Returns true when there is
// an event to report. Another one can be open already, when a dip turns straight into a swell.
bool onCycle(State& state, uint32_t peak, uint64_t nowMs, Event& event);

// The zero crossings stopped. An open dip is part of the loss of supply, which has its own
// alarm. An open swell is not: returns true when there is one to report.
bool onSupplyLost(State& state, Event& event);

// True if one more event can be logged in this hour
bool takeLog(LogBudget& budget, uint64_t nowMs);

} // namespace VoltageEvents
