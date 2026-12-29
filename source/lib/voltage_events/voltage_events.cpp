// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include "voltage_events.h"

#include <cmath>

namespace VoltageEvents {

static constexpr uint16_t NOMINALS[] = {100, 120, 230};
static constexpr uint64_t HOUR_MS = 60ULL * 60 * 1000;

static uint32_t peakAt(const State& state, float ratio) {
    return (uint32_t)lroundf(ratio * (float)state.nominal * state.peakPerVolt);
}

static void restartReference(State& state) {
    state.candidateNominal = 0;
    state.windows = 0;
    state.peakPerVoltSum = 0.0f;
}

static void openEvent(State& state, Kind kind, uint64_t startMs, uint64_t nowMs) {
    restartReference(state);
    state.isOpen = true;
    state.kind = kind;
    state.startMs = startMs;
    state.endMs = nowMs;
    state.cycleStartMs = nowMs;
    state.normalCycles = 0;
    state.isMeasured = false;
}

static bool closeEvent(State& state, Event& event) {
    restartReference(state);
    state.isOpen = false;
    // OV looks at single samples: when no cycle was high after it, it was a switching spike
    if (state.kind == Kind::SWELL && !state.isMeasured) return false;

    event.kind = state.kind;
    event.startMs = state.startMs;
    event.durationMs = (uint32_t)(state.endMs - state.startMs);
    event.nominal = state.nominal;
    event.voltage = state.isMeasured ? (float)state.extremePeak / state.peakPerVolt : 0.0f;
    return true;
}

static uint16_t closestNominal(float voltage) {
    uint16_t closest = NOMINALS[0];
    for (uint16_t nominal : NOMINALS) {
        if (fabsf(voltage - (float)nominal) < fabsf(voltage - (float)closest)) closest = nominal;
    }
    return closest;
}

static bool isNormal(float voltage, uint16_t nominal) {
    if (nominal == 0) return false;
    const float ratio = voltage / (float)nominal;
    return ratio >= DIP_RATIO && ratio <= SWELL_RATIO;
}

bool isValidNominal(uint32_t nominal) {
    return nominal == NOMINAL_AUTOMATIC || (nominal >= NOMINAL_MIN && nominal <= NOMINAL_MAX);
}

uint16_t nominalFor(float voltage, uint16_t setNominal) {
    const uint16_t nominal = setNominal != NOMINAL_AUTOMATIC ? setNominal : closestNominal(voltage);
    return isNormal(voltage, nominal) ? nominal : 0;
}

uint16_t nominalInUse(const State& state, float voltage, uint16_t setNominal) {
    if (setNominal != NOMINAL_AUTOMATIC) return setNominal;
    const uint16_t reference = state.nominal; // Read once: the meter task can change it meanwhile
    return reference != 0 ? reference : closestNominal(voltage);
}

bool onWindow(State& state, float voltage, uint32_t peak, uint16_t setNominal, Thresholds& thresholds) {
    if (setNominal != state.setNominal) {
        state = State{};
        state.setNominal = setNominal;
        return false; // With an event open there was no peak for this window
    }

    // From 108 to 110 V both 100 and 120 V fit: the one in use stays
    const uint16_t nominal = isNormal(voltage, state.nominal) ? state.nominal : nominalFor(voltage, setNominal);
    if (nominal != state.candidateNominal) restartReference(state);
    if (nominal == 0) return false;

    state.candidateNominal = nominal;
    state.windows++;
    state.peakPerVoltSum += (float)peak / voltage;
    if (state.windows < REFERENCE_WINDOWS) return false;

    if (state.isOpen) {
        // Not for another nominal: 230 V down to 120 V for this long is a dip, 120 V up to 215 V a
        // lost neutral. Only from 100 to 120 V: a 120 V supply that starts at 109 V passes for 100 V
        const bool isLearnedLow = state.kind == Kind::SWELL && nominal == 120;
        if (nominal == state.nominal || isLearnedLow) state = State{};
        return false;
    }

    const float peakPerVolt = state.peakPerVoltSum / (float)state.windows;
    restartReference(state);

    const bool isUnchanged = nominal == state.nominal &&
        fabsf(peakPerVolt - state.peakPerVolt) < state.peakPerVolt * REFERENCE_MIN_CHANGE;
    if (isUnchanged) return false;

    state.nominal = nominal;
    state.peakPerVolt = peakPerVolt;
    thresholds = {peakAt(state, DIP_RATIO), peakAt(state, SWELL_RATIO)};
    return true;
}

void onInterrupt(State& state, Kind kind, uint64_t startMs, uint64_t nowMs) {
    if (state.isOpen || state.nominal == 0) return;
    openEvent(state, kind, startMs, nowMs);
}

bool onCycle(State& state, uint32_t peak, uint64_t nowMs, Event& event) {
    if (!state.isOpen) return false;

    const uint64_t cycleStartMs = state.cycleStartMs;
    state.cycleStartMs = nowMs;
    // The interrupt can come in the middle of a cycle, and the peak of a part of it means nothing
    if (nowMs - cycleStartMs < MIN_CYCLE_MS) return false;

    const bool isLow = peak < peakAt(state, DIP_RATIO);
    const bool isHigh = peak > peakAt(state, SWELL_RATIO);
    if (!isLow && !isHigh) {
        state.normalCycles++;
        return state.normalCycles >= NORMAL_CYCLES && closeEvent(state, event);
    }

    bool isReported = false;
    const Kind kind = isLow ? Kind::DIP : Kind::SWELL;
    if (kind != state.kind) {
        isReported = closeEvent(state, event);
        openEvent(state, kind, cycleStartMs, nowMs);
    }

    const bool isExtreme = !state.isMeasured || (isLow ? peak < state.extremePeak : peak > state.extremePeak);
    if (isExtreme) state.extremePeak = peak;
    state.isMeasured = true;
    state.normalCycles = 0;
    state.endMs = nowMs;
    return isReported;
}

bool onSupplyLost(State& state, Event& event) {
    const bool isReported = state.isOpen && state.kind == Kind::SWELL && closeEvent(state, event);
    state = State{};
    return isReported;
}

bool takeLog(LogBudget& budget, uint64_t nowMs) {
    if (budget.used == 0 || nowMs - budget.hourStartMs >= HOUR_MS) budget = {nowMs, 0};
    if (budget.used >= MAX_LOGS_PER_HOUR) return false;
    budget.used++;
    return true;
}

} // namespace VoltageEvents
