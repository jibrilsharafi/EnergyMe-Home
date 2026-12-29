// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi
//
// Host unit tests for the voltage dip and swell logic. Run with:  pio test -e native
//
// They cover the choice of the nominal voltage, the thresholds written in the chip, and the
// pairing of an interrupt with the line cycle that ends the event. What the chip does (when SAG
// and OV fire, what the peak register holds) was checked on a bench meter and is replayed here.

#include <unity.h>
#include <vector>
#include "voltage_events.h"

using namespace VoltageEvents;

void setUp(void) {}
void tearDown(void) {}

static const float PEAK_PER_VOLT = 20990.0f; // Measured on a Home v6.1
static const uint32_t CYCLE = 20;            // 50 Hz

static uint32_t peakOf(float voltage) { return (uint32_t)(voltage * PEAK_PER_VOLT); }

// Feeds a full reference and returns whether the thresholds had to be written. The shape scales the peak, not the RMS
static bool learn(State& state, float voltage, Thresholds& thresholds, float shape = 1.0f) {
    bool isChanged = false;
    for (uint32_t i = 0; i < REFERENCE_WINDOWS; i++) isChanged = onWindow(state, voltage, (uint32_t)(peakOf(voltage) * shape), thresholds);
    return isChanged;
}

static State readyState(float voltage = 231.0f) {
    State state;
    Thresholds thresholds;
    learn(state, voltage, thresholds);
    return state;
}

// An interrupt at 10000, one cycle per voltage, then normal cycles until the event closes. Returns how many events were reported
static uint32_t run(State& state, Kind kind, const std::vector<float>& voltages, float normal, Event* events) {
    uint64_t nowMs = 10000;
    onInterrupt(state, kind, nowMs - (kind == Kind::DIP ? 10 : 0), nowMs);
    uint32_t count = 0;
    for (float voltage : voltages) {
        if (onCycle(state, peakOf(voltage), nowMs += CYCLE, events[count])) count++;
    }
    for (uint32_t i = 0; i < NORMAL_CYCLES; i++) {
        if (onCycle(state, peakOf(normal), nowMs += CYCLE, events[count])) count++;
    }
    return count;
}

// ---------------------------------------------------------------------------
// Nominal voltage
// ---------------------------------------------------------------------------

void test_nominal_is_the_closest(void) {
    TEST_ASSERT_EQUAL_UINT16(230, nominalFor(231.5f));
    TEST_ASSERT_EQUAL_UINT16(230, nominalFor(220.0f));
    TEST_ASSERT_EQUAL_UINT16(230, nominalFor(240.0f));
    TEST_ASSERT_EQUAL_UINT16(120, nominalFor(127.0f));
    TEST_ASSERT_EQUAL_UINT16(120, nominalFor(117.0f));
    TEST_ASSERT_EQUAL_UINT16(100, nominalFor(101.0f));
}

void test_no_nominal_outside_its_limits(void) {
    TEST_ASSERT_EQUAL_UINT16(0, nominalFor(0.0f));
    TEST_ASSERT_EQUAL_UINT16(0, nominalFor(89.0f));
    TEST_ASSERT_EQUAL_UINT16(0, nominalFor(170.0f)); // 230 V in a brownout is not a 120 V supply
    TEST_ASSERT_EQUAL_UINT16(0, nominalFor(200.0f));
    TEST_ASSERT_EQUAL_UINT16(0, nominalFor(254.0f));
}

// ---------------------------------------------------------------------------
// Reference and thresholds
// ---------------------------------------------------------------------------

void test_thresholds_are_90_and_110_percent_of_nominal(void) {
    State state;
    Thresholds thresholds;
    TEST_ASSERT_TRUE(learn(state, 225.0f, thresholds));
    TEST_ASSERT_EQUAL_UINT16(230, state.nominal);
    // Of the nominal, not of the 225 V measured
    TEST_ASSERT_UINT32_WITHIN(200, peakOf(207.0f), thresholds.dip);
    TEST_ASSERT_UINT32_WITHIN(200, peakOf(253.0f), thresholds.swell);
}

void test_no_reference_before_enough_windows(void) {
    State state;
    Thresholds thresholds;
    for (uint32_t i = 0; i < REFERENCE_WINDOWS - 1; i++) TEST_ASSERT_FALSE(onWindow(state, 230.0f, peakOf(230.0f), thresholds));
    TEST_ASSERT_EQUAL_UINT16(0, state.nominal);
    TEST_ASSERT_TRUE(onWindow(state, 230.0f, peakOf(230.0f), thresholds));
}

void test_abnormal_window_restarts_the_reference(void) {
    State state;
    Thresholds thresholds;
    for (uint32_t i = 0; i < REFERENCE_WINDOWS - 1; i++) onWindow(state, 230.0f, peakOf(230.0f), thresholds);
    TEST_ASSERT_FALSE(onWindow(state, 180.0f, peakOf(180.0f), thresholds));
    TEST_ASSERT_FALSE(onWindow(state, 230.0f, peakOf(230.0f), thresholds));
    TEST_ASSERT_EQUAL_UINT16(0, state.nominal);
}

void test_no_voltage_never_makes_a_reference(void) {
    State state;
    Thresholds thresholds;
    for (uint32_t i = 0; i < REFERENCE_WINDOWS * 3; i++) TEST_ASSERT_FALSE(onWindow(state, 0.0f, 0, thresholds));
    TEST_ASSERT_EQUAL_UINT16(0, state.nominal);
}

void test_thresholds_are_rewritten_only_when_the_waveform_changes(void) {
    State state;
    Thresholds thresholds;
    TEST_ASSERT_TRUE(learn(state, 230.0f, thresholds));
    TEST_ASSERT_FALSE(learn(state, 236.0f, thresholds)); // Another voltage, same shape
    TEST_ASSERT_TRUE(learn(state, 230.0f, thresholds, 0.98f));
    TEST_ASSERT_UINT32_WITHIN(5000, (uint32_t)(peakOf(207.0f) * 0.98f), thresholds.dip);
}

// ---------------------------------------------------------------------------
// Pairing of start and end
// ---------------------------------------------------------------------------

void test_dip_has_start_duration_and_lowest_voltage(void) {
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(1, run(state, Kind::DIP, {150.0f, 140.0f, 160.0f}, 230.0f, events));
    TEST_ASSERT_TRUE(events[0].kind == Kind::DIP);
    TEST_ASSERT_EQUAL_UINT64(9990, events[0].startMs);
    TEST_ASSERT_EQUAL_UINT32(70, events[0].durationMs); // Without the normal cycles that close it
    TEST_ASSERT_EQUAL_UINT16(230, events[0].nominal);
    TEST_ASSERT_FLOAT_WITHIN(0.5f, 140.0f, events[0].voltage);
    TEST_ASSERT_FALSE(state.isOpen);
}

void test_swell_has_start_duration_and_highest_voltage(void) {
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(1, run(state, Kind::SWELL, {260.0f, 270.0f, 255.0f}, 231.0f, events));
    TEST_ASSERT_TRUE(events[0].kind == Kind::SWELL);
    TEST_ASSERT_EQUAL_UINT64(10000, events[0].startMs);
    TEST_ASSERT_EQUAL_UINT32(60, events[0].durationMs);
    TEST_ASSERT_FLOAT_WITHIN(0.5f, 270.0f, events[0].voltage);
}

void test_dip_shorter_than_a_cycle_has_no_depth(void) {
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(1, run(state, Kind::DIP, {}, 230.0f, events));
    TEST_ASSERT_EQUAL_UINT32(10, events[0].durationMs);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, events[0].voltage);
}

void test_switching_spike_is_not_a_swell(void) {
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(0, run(state, Kind::SWELL, {}, 231.0f, events));
    TEST_ASSERT_FALSE(state.isOpen);
    // Nor where the voltage is always just below the limit
    state = readyState(250.0f);
    TEST_ASSERT_EQUAL_UINT32(0, run(state, Kind::SWELL, {}, 250.0f, events));
    TEST_ASSERT_FALSE(state.isOpen);
}

void test_partial_cycle_is_not_measured(void) {
    State state = readyState();
    Event event;
    onInterrupt(state, Kind::DIP, 9990, 10000);
    TEST_ASSERT_FALSE(onCycle(state, peakOf(20.0f), 10005, event)); // Not a depth of 20 V
    TEST_ASSERT_FALSE(state.isMeasured);
    TEST_ASSERT_FALSE(onCycle(state, peakOf(180.0f), 10025, event));
    TEST_ASSERT_EQUAL_UINT32(peakOf(180.0f), state.extremePeak);
}

void test_voltage_on_the_limit_is_one_event(void) {
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(1, run(state, Kind::DIP, {206.0f, 208.0f, 206.0f, 210.0f, 206.0f}, 208.0f, events));
    TEST_ASSERT_EQUAL_UINT32(110, events[0].durationMs);
}

void test_disturbed_cycle_does_not_split_a_dip(void) {
    // SAG does not fire again during a dip, so what is closed here would be lost
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(1, run(state, Kind::DIP, {140.0f, 225.0f, 140.0f, 140.0f}, 230.0f, events));
    TEST_ASSERT_EQUAL_UINT32(90, events[0].durationMs);
}

void test_dip_after_a_spike_is_not_lost(void) {
    // The only SAG came while the spike was open
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(1, run(state, Kind::SWELL, {140.0f, 140.0f}, 230.0f, events));
    TEST_ASSERT_TRUE(events[0].kind == Kind::DIP);
    TEST_ASSERT_EQUAL_UINT64(10000, events[0].startMs);
    TEST_ASSERT_EQUAL_UINT32(40, events[0].durationMs);
}

void test_dip_that_turns_into_a_swell_is_two_events(void) {
    State state = readyState();
    Event events[2];
    TEST_ASSERT_EQUAL_UINT32(2, run(state, Kind::DIP, {140.0f, 140.0f, 262.0f}, 230.0f, events));
    TEST_ASSERT_TRUE(events[0].kind == Kind::DIP);
    TEST_ASSERT_EQUAL_UINT32(50, events[0].durationMs);
    TEST_ASSERT_TRUE(events[1].kind == Kind::SWELL);
    TEST_ASSERT_EQUAL_UINT64(10040, events[1].startMs);
    TEST_ASSERT_EQUAL_UINT32(20, events[1].durationMs);
    TEST_ASSERT_FLOAT_WITHIN(0.5f, 262.0f, events[1].voltage);
}

void test_second_interrupt_does_not_restart_an_open_event(void) {
    State state = readyState();
    onInterrupt(state, Kind::DIP, 9990, 10000);
    onInterrupt(state, Kind::SWELL, 10040, 10040);
    TEST_ASSERT_TRUE(state.kind == Kind::DIP);
    TEST_ASSERT_EQUAL_UINT64(9990, state.startMs);
}

void test_long_deep_dip_is_not_another_nominal(void) {
    State state = readyState();
    Thresholds thresholds;
    onInterrupt(state, Kind::DIP, 9990, 10000);
    TEST_ASSERT_FALSE(learn(state, 120.0f, thresholds));
    TEST_ASSERT_TRUE(state.isOpen);
    TEST_ASSERT_EQUAL_UINT16(230, state.nominal);
}

void test_event_with_a_normal_rms_drops_the_reference(void) {
    // The mains goes from a flat to a normal waveform: every peak is above the limit, the RMS is not
    State state = readyState();
    Thresholds thresholds;
    onInterrupt(state, Kind::SWELL, 10000, 10000);
    TEST_ASSERT_FALSE(learn(state, 230.0f, thresholds));
    TEST_ASSERT_FALSE(state.isOpen);
    TEST_ASSERT_EQUAL_UINT16(0, state.nominal);
    TEST_ASSERT_TRUE(learn(state, 230.0f, thresholds));
}

// ---------------------------------------------------------------------------
// Loss of supply
// ---------------------------------------------------------------------------

void test_no_event_without_a_reference(void) {
    State state;
    onInterrupt(state, Kind::DIP, 9990, 10000);
    TEST_ASSERT_FALSE(state.isOpen);
}

void test_dip_that_ends_in_a_loss_of_supply_is_dropped(void) {
    State state = readyState();
    Event event;
    onInterrupt(state, Kind::DIP, 9990, 10000);
    TEST_ASSERT_FALSE(onCycle(state, peakOf(150.0f), 10020, event));
    TEST_ASSERT_FALSE(onSupplyLost(state, event));
    TEST_ASSERT_FALSE(state.isOpen);

    // The voltage coming back crosses the threshold too
    onInterrupt(state, Kind::DIP, 10590, 10600);
    TEST_ASSERT_FALSE(state.isOpen);

    // The chip keeps the old thresholds, but they are written again with the new reference
    Thresholds thresholds;
    TEST_ASSERT_TRUE(learn(state, 230.0f, thresholds));
    onInterrupt(state, Kind::DIP, 30000, 30010);
    TEST_ASSERT_TRUE(state.isOpen);
}

void test_swell_that_ends_in_a_loss_of_supply_is_reported(void) {
    State state = readyState();
    Event event;
    onInterrupt(state, Kind::SWELL, 10000, 10000);
    TEST_ASSERT_FALSE(onCycle(state, peakOf(290.0f), 10020, event));
    TEST_ASSERT_TRUE(onSupplyLost(state, event));
    TEST_ASSERT_TRUE(event.kind == Kind::SWELL);
    TEST_ASSERT_FLOAT_WITHIN(0.5f, 290.0f, event.voltage);
    TEST_ASSERT_FALSE(onSupplyLost(state, event)); // ZXTO fires again until the supply is back
}

// ---------------------------------------------------------------------------
// Log budget
// ---------------------------------------------------------------------------

void test_logs_are_capped_per_hour(void) {
    LogBudget budget;
    const uint64_t start = 5000;
    for (uint32_t i = 0; i < MAX_LOGS_PER_HOUR; i++) TEST_ASSERT_TRUE(takeLog(budget, start + i));
    TEST_ASSERT_FALSE(takeLog(budget, start + 1000));
    TEST_ASSERT_FALSE(takeLog(budget, start + 3599999));
    TEST_ASSERT_TRUE(takeLog(budget, start + 3600000));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_nominal_is_the_closest);
    RUN_TEST(test_no_nominal_outside_its_limits);
    RUN_TEST(test_thresholds_are_90_and_110_percent_of_nominal);
    RUN_TEST(test_no_reference_before_enough_windows);
    RUN_TEST(test_abnormal_window_restarts_the_reference);
    RUN_TEST(test_no_voltage_never_makes_a_reference);
    RUN_TEST(test_thresholds_are_rewritten_only_when_the_waveform_changes);
    RUN_TEST(test_dip_has_start_duration_and_lowest_voltage);
    RUN_TEST(test_swell_has_start_duration_and_highest_voltage);
    RUN_TEST(test_dip_shorter_than_a_cycle_has_no_depth);
    RUN_TEST(test_switching_spike_is_not_a_swell);
    RUN_TEST(test_partial_cycle_is_not_measured);
    RUN_TEST(test_voltage_on_the_limit_is_one_event);
    RUN_TEST(test_disturbed_cycle_does_not_split_a_dip);
    RUN_TEST(test_dip_after_a_spike_is_not_lost);
    RUN_TEST(test_dip_that_turns_into_a_swell_is_two_events);
    RUN_TEST(test_second_interrupt_does_not_restart_an_open_event);
    RUN_TEST(test_long_deep_dip_is_not_another_nominal);
    RUN_TEST(test_event_with_a_normal_rms_drops_the_reference);
    RUN_TEST(test_no_event_without_a_reference);
    RUN_TEST(test_dip_that_ends_in_a_loss_of_supply_is_dropped);
    RUN_TEST(test_swell_that_ends_in_a_loss_of_supply_is_reported);
    RUN_TEST(test_logs_are_capped_per_hour);
    return UNITY_END();
}
