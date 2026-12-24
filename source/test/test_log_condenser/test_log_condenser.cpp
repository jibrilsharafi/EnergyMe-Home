// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi
//
// Host unit tests for LogCondenser. Run with:
//   pio test -e native          (from WSL - Windows native toolchain is unreliable)

#include <unity.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>

#include "log_condenser.h"

using namespace LogCondenser;

static State state;

void setUp(void) { state = State(); }
void tearDown(void) {}

static constexpr uint8_t INFO = 2;
static constexpr uint8_t WARNING = 3;

static constexpr uint64_t MINUTE = 60ULL * 1000;
static constexpr uint64_t HOUR = 60 * MINUTE;
static constexpr uint64_t DAY = 24 * HOUR;

static int count(uint64_t key, uint64_t nowMs) { return countLine(state, key, nowMs, true); }

// Takes every summary due, as the firmware does before each line. Returns the lines they stand for.
static uint32_t takeDue(uint64_t nowMs, uint32_t* messages = nullptr) {
    uint32_t total = 0, held = 0;
    while (takeSummary(state, nowMs, true, held) != NOT_HELD) {
        total += held;
        if (messages != nullptr) (*messages)++;
    }
    return total;
}

static uint64_t keyOf(const char* message, uint8_t level = INFO) {
    return lineKey(level, "src/customwifi.cpp", "_startStaAttempt", message);
}

// ============================================================================
// Which lines are the same
// ============================================================================

void test_key_ignores_numbers(void) {
    TEST_ASSERT_EQUAL_UINT64(keyOf("Attempt 9 after 0.5 s"), keyOf("Attempt 1234 after 12.75 s"));
}

void test_key_ignores_hex_addresses(void) {
    TEST_ASSERT_EQUAL_UINT64(keyOf("register 5 (0x0005)"), keyOf("register 799 (0x031F)"));
    TEST_ASSERT_TRUE(keyOf("0x1F failed") != keyOf("0x1F passed"));
}

void test_key_differs_by_text(void) {
    TEST_ASSERT_TRUE(keyOf("Channel 1 (Oven) lost") != keyOf("Channel 1 (Fridge) lost"));
    TEST_ASSERT_TRUE(keyOf("Attempt 1") != keyOf("Attempt "));
}

void test_key_differs_by_level_and_origin(void) {
    TEST_ASSERT_TRUE(keyOf("Failed", INFO) != keyOf("Failed", WARNING));
    TEST_ASSERT_TRUE(lineKey(INFO, "a.cpp", "f", "m") != lineKey(INFO, "b.cpp", "f", "m"));
    TEST_ASSERT_TRUE(lineKey(INFO, "a.cpp", "f", "m") != lineKey(INFO, "a.cpp", "g", "m"));
    TEST_ASSERT_TRUE(lineKey(INFO, "ab", "c", "m") != lineKey(INFO, "a", "bc", "m"));
}

// ============================================================================
// Sending and holding
// ============================================================================

// Sends all the whole lines of a key at nowMs, then holds `held` more. Returns the slot.
static int fill(uint64_t key, uint64_t nowMs, uint32_t held) {
    for (uint32_t i = 0; i < WHOLE_LINES; i++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(key, nowMs));
    int slot = NOT_HELD;
    for (uint32_t i = 0; i < held; i++) slot = count(key, nowMs);
    return slot;
}

struct Totals {
    uint32_t lines;     // Logged
    uint32_t messages;  // Sent to the cloud
    uint32_t accounted; // Lines that those messages stand for
};

// Logs `kinds` different lines every `stepMs` for a day, summaries first as the firmware does
static Totals floodForADay(uint32_t kinds, uint64_t stepMs) {
    Totals totals = {0, 0, 0};
    for (uint64_t now = 0; now < DAY; now += stepMs) {
        totals.accounted += takeDue(now, &totals.messages);
        for (uint32_t kind = 1; kind <= kinds; kind++) {
            totals.lines++;
            if (count(kind, now) == NOT_HELD) { totals.messages++; totals.accounted++; }
        }
    }
    return totals;
}

void test_first_lines_are_sent_then_held(void) {
    int slot = fill(42, 0, 1);
    TEST_ASSERT_TRUE(slot != NOT_HELD);
    TEST_ASSERT_EQUAL_INT(slot, count(42, 101));
    TEST_ASSERT_EQUAL_INT(NOT_HELD, count(43, 102)); // Another line is not affected
}

void test_summaries_get_rarer_while_the_line_goes_on(void) {
    fill(42, 0, 0);
    uint64_t now = 0;
    for (uint64_t period : {MINUTE, 4 * MINUTE, 16 * MINUTE, HOUR, HOUR}) {
        const uint64_t due = now + period;
        count(42, now);
        for (; now < due - 1000; now += 1000) count(42, now);
        TEST_ASSERT_EQUAL_UINT32(0, takeDue(due - 1));
        TEST_ASSERT_GREATER_THAN_UINT32(0, takeDue(due));
        TEST_ASSERT_EQUAL_UINT32(0, takeDue(due)); // Reported once
        now = due;
    }
}

void test_line_counts_as_new_after_a_quiet_time(void) {
    fill(42, 0, 1);
    takeDue(MINUTE);
    takeDue(QUIET_MS);
    fill(42, QUIET_MS, 1);
    TEST_ASSERT_EQUAL_UINT32(1, takeDue(QUIET_MS + MINUTE)); // The schedule restarted too
}

void test_line_older_than_the_first_held_does_not_make_the_summary_due(void) {
    fill(42, 5000, 1);
    TEST_ASSERT_EQUAL_UINT32(0, takeDue(4999));
}

void test_repeating_line_stays_tracked_among_one_off_lines(void) {
    uint64_t oneOff = 100;
    for (uint32_t i = 1; i <= WHOLE_LINES; i++) {
        TEST_ASSERT_EQUAL_INT(NOT_HELD, count(42, i * HOUR));
        for (size_t j = 0; j < (size_t)OTHERS_SLOT - 1; j++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(oneOff++, i * HOUR + 1));
        state.creditMs = CREDIT_MAX_MS;
    }
    TEST_ASSERT_TRUE(count(42, WHOLE_LINES * HOUR + 2) != NOT_HELD);
}

void test_lines_are_held_from_the_first_when_there_is_no_room(void) {
    TEST_ASSERT_TRUE(countLine(state, 42, 0, false) != NOT_HELD);
    countLine(state, 42, 1, false);
    TEST_ASSERT_EQUAL_INT(NOT_HELD, count(42, 2)); // Room again: still within the lines to send
    uint32_t held = 0;
    for (int i = 0; i < 2; i++) TEST_ASSERT_EQUAL_INT(NOT_HELD, takeSummary(state, 10 * MINUTE, false, held));
    TEST_ASSERT_EQUAL_UINT64(CREDIT_MAX_MS - MESSAGE_COST_MS, state.creditMs); // Only the line sent cost something
    TEST_ASSERT_EQUAL_UINT32(2, takeDue(10 * MINUTE));
}

void test_restart_makes_every_summary_due(void) {
    fill(42, 1000, 5);
    TEST_ASSERT_EQUAL_UINT32(5, takeDue(UINT64_MAX));
}

// ============================================================================
// Total
// ============================================================================

void test_line_that_never_stops_costs_one_message_per_hour(void) {
    const Totals day = floodForADay(1, 1000);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(WHOLE_LINES + 3 + 24, day.messages);
    TEST_ASSERT_EQUAL_UINT32(day.lines, day.accounted + takeDue(UINT64_MAX));
}

void test_day_is_capped_whatever_the_number_of_kinds(void) {
    for (uint32_t kinds : {(uint32_t)SLOT_COUNT, 100U}) {
        state = State();
        const Totals day = floodForADay(kinds, 10 * 1000);
        TEST_ASSERT_LESS_OR_EQUAL_UINT32((CREDIT_MAX_MS + DAY) / MESSAGE_COST_MS, day.messages);
        TEST_ASSERT_EQUAL_UINT32(day.lines, day.accounted + takeDue(UINT64_MAX));
    }
}

void test_credit_comes_back_one_message_at_a_time(void) {
    for (uint64_t key = 1; key <= CREDIT_MAX_MS / MESSAGE_COST_MS; key++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(key, 0));
    TEST_ASSERT_TRUE(count(1001, 0) != NOT_HELD);
    TEST_ASSERT_TRUE(count(1002, MESSAGE_COST_MS - 1) != NOT_HELD);
    TEST_ASSERT_EQUAL_INT(NOT_HELD, count(1003, MESSAGE_COST_MS));
    TEST_ASSERT_TRUE(count(1004, MESSAGE_COST_MS) != NOT_HELD);
    TEST_ASSERT_TRUE(count(1005, 0) != NOT_HELD); // A line slightly out of order earns nothing
    TEST_ASSERT_TRUE(count(1006, MESSAGE_COST_MS) != NOT_HELD);
}

void test_credit_does_not_pile_up_beyond_the_reserve(void) {
    uint32_t sent = 0;
    for (uint64_t key = 1; key <= 1000; key++) {
        if (count(key, 30 * DAY) == NOT_HELD) sent++;
    }
    TEST_ASSERT_EQUAL_UINT32(CREDIT_MAX_MS / MESSAGE_COST_MS, sent);
}

void test_every_slot_has_its_turn_when_credit_is_short(void) {
    state.creditMs = 0;
    bool served[SLOT_COUNT] = {};
    uint32_t held = 0;
    for (uint64_t now = 0; now < 4 * HOUR; now += MINUTE) {
        for (int slot; (slot = takeSummary(state, now, true, held)) != NOT_HELD;) served[slot] = true;
        for (uint64_t key = 1; key <= 100; key++) count(key, now);
    }
    for (bool slot : served) TEST_ASSERT_TRUE(slot);
}

void test_lines_without_a_slot_get_their_whole_lines_too(void) {
    for (uint64_t key = 1; key <= (uint64_t)OTHERS_SLOT; key++) countLine(state, key, 0, false);
    for (uint32_t i = 0; i < WHOLE_LINES; i++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(1001 + i, 0));
    TEST_ASSERT_EQUAL_INT(OTHERS_SLOT, count(2000, 0));
}

void test_lines_without_a_slot_are_counted_together(void) {
    for (uint64_t key = 1; key <= (uint64_t)OTHERS_SLOT; key++) TEST_ASSERT_TRUE(countLine(state, key, 0, false) != OTHERS_SLOT);
    TEST_ASSERT_EQUAL_INT(OTHERS_SLOT, countLine(state, 1001, 0, false));
    TEST_ASSERT_EQUAL_INT(OTHERS_SLOT, countLine(state, 1002, 0, false));
    TEST_ASSERT_EQUAL_UINT32(2, state.slots[OTHERS_SLOT].held);
}

// ============================================================================
// Count in the message
// ============================================================================

void test_repeat_count_is_appended(void) {
    char message[128] = "WiFi attempt 260";
    appendCount(message, sizeof(message), 0, 240, 1000, 1000 + 9 * 60 * 1000);
    TEST_ASSERT_EQUAL_STRING("WiFi attempt 260 (repeated 239 more times in 9 min)", message);
}

void test_count_of_other_kinds_is_appended(void) {
    char message[128] = "Channel lost";
    appendCount(message, sizeof(message), OTHERS_SLOT, 240, 0, 9 * MINUTE);
    TEST_ASSERT_EQUAL_STRING("Channel lost (and 239 more lines of other kinds in 9 min)", message);
}

void test_single_held_line_is_unchanged(void) {
    char message[128] = "WiFi attempt 21";
    appendCount(message, sizeof(message), 0, 1, 0, 1000);
    TEST_ASSERT_EQUAL_STRING("WiFi attempt 21", message);
}

void test_last_line_older_than_the_first_held_gives_no_huge_duration(void) {
    char message[128] = "x";
    appendCount(message, sizeof(message), 0, 3, 1000, 999);
    TEST_ASSERT_EQUAL_STRING("x (repeated 2 more times in 0 ms)", message);
}

void test_long_message_is_shortened_to_fit(void) {
    char message[64];
    memset(message, 'a', sizeof(message) - 1);
    message[sizeof(message) - 1] = '\0';
    appendCount(message, sizeof(message), 0, 4294967295U, 0, 5000);
    TEST_ASSERT_EQUAL_size_t(sizeof(message) - 1, strlen(message));
    TEST_ASSERT_NOT_NULL(strstr(message, "a (repeated 4294967294 more times in 5 s)"));
}

void test_shortening_does_not_split_a_utf8_character(void) {
    // Two-byte characters, at both alignments
    for (size_t offset = 0; offset < 2; offset++) {
        char message[64] = "";
        if (offset == 1) message[0] = 'a';
        for (size_t i = offset; i + 2 < sizeof(message); i += 2) memcpy(message + i, "\xC3\xA8", 3);
        appendCount(message, sizeof(message), 0, 10, 0, 5000);
        const char* suffix = strstr(message, " (repeated 9 more times in 5 s)");
        TEST_ASSERT_NOT_NULL(suffix);
        TEST_ASSERT_EQUAL_size_t(0, ((size_t)(suffix - message) - offset) % 2);
    }
}

void test_buffer_too_small_for_the_count_is_left_alone(void) {
    char message[16] = "short";
    appendCount(message, sizeof(message), 0, 10, 0, 5000);
    TEST_ASSERT_EQUAL_STRING("short", message);
}

int main(int, char **) {
    UNITY_BEGIN();

    RUN_TEST(test_key_ignores_numbers);
    RUN_TEST(test_key_ignores_hex_addresses);
    RUN_TEST(test_key_differs_by_text);
    RUN_TEST(test_key_differs_by_level_and_origin);

    RUN_TEST(test_first_lines_are_sent_then_held);
    RUN_TEST(test_summaries_get_rarer_while_the_line_goes_on);
    RUN_TEST(test_line_counts_as_new_after_a_quiet_time);
    RUN_TEST(test_line_older_than_the_first_held_does_not_make_the_summary_due);
    RUN_TEST(test_repeating_line_stays_tracked_among_one_off_lines);
    RUN_TEST(test_lines_are_held_from_the_first_when_there_is_no_room);
    RUN_TEST(test_restart_makes_every_summary_due);

    RUN_TEST(test_line_that_never_stops_costs_one_message_per_hour);
    RUN_TEST(test_day_is_capped_whatever_the_number_of_kinds);
    RUN_TEST(test_credit_comes_back_one_message_at_a_time);
    RUN_TEST(test_credit_does_not_pile_up_beyond_the_reserve);
    RUN_TEST(test_every_slot_has_its_turn_when_credit_is_short);
    RUN_TEST(test_lines_without_a_slot_get_their_whole_lines_too);
    RUN_TEST(test_lines_without_a_slot_are_counted_together);

    RUN_TEST(test_repeat_count_is_appended);
    RUN_TEST(test_count_of_other_kinds_is_appended);
    RUN_TEST(test_single_held_line_is_unchanged);
    RUN_TEST(test_last_line_older_than_the_first_held_gives_no_huge_duration);
    RUN_TEST(test_long_message_is_shortened_to_fit);
    RUN_TEST(test_shortening_does_not_split_a_utf8_character);
    RUN_TEST(test_buffer_too_small_for_the_count_is_left_alone);

    return UNITY_END();
}
