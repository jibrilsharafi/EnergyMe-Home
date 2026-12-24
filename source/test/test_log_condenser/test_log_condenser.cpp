// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi
//
// Host unit tests for LogCondenser. Run with:
//   pio test -e native          (from WSL - Windows native toolchain is unreliable)

#include <unity.h>

#include <cstdint>
#include <cstring>

#include "log_condenser.h"

using namespace LogCondenser;

static Slot slots[SLOT_COUNT];

void setUp(void) { memset(slots, 0, sizeof(slots)); }
void tearDown(void) {}

static constexpr uint8_t INFO = 2;
static constexpr uint8_t WARNING = 3;

static int count(uint64_t key, uint64_t nowMs) { return countLine(slots, key, nowMs, true); }

static uint64_t keyOf(const char* message, uint8_t level = INFO) {
    return lineKey(level, "src/customwifi.cpp", "_startStaAttempt", message);
}

// ============================================================================
// Which lines are the same
// ============================================================================

void test_key_ignores_numbers(void) {
    TEST_ASSERT_EQUAL_UINT64(keyOf("Attempt 9 after 0.5 s"), keyOf("Attempt 1234 after 12.75 s"));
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

void test_first_lines_are_sent_then_held(void) {
    for (uint32_t i = 0; i < MAX_LINES_PER_WINDOW; i++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(42, i));
    int slot = count(42, 100);
    TEST_ASSERT_TRUE(slot != NOT_HELD);
    TEST_ASSERT_EQUAL_INT(slot, count(42, 101));
    TEST_ASSERT_EQUAL_INT(NOT_HELD, count(43, 102)); // Another line is not affected
}

void test_window_closes_with_the_held_count_and_starts_over(void) {
    int slot = NOT_HELD;
    for (uint32_t i = 0; i < MAX_LINES_PER_WINDOW + 240; i++) slot = count(42, 1000 + i);

    TEST_ASSERT_EQUAL_UINT32(0, closeIfExpired(slots[slot], 1000 + WINDOW_MS - 1));
    TEST_ASSERT_EQUAL_UINT32(240, closeIfExpired(slots[slot], 1000 + WINDOW_MS));
    TEST_ASSERT_EQUAL_UINT32(0, closeIfExpired(slots[slot], 1000 + WINDOW_MS)); // Reported once
    TEST_ASSERT_EQUAL_INT(NOT_HELD, count(42, 1000 + WINDOW_MS));
}

void test_window_without_held_lines_closes_silently(void) {
    count(42, 0);
    for (Slot& slot : slots) TEST_ASSERT_EQUAL_UINT32(0, closeIfExpired(slot, WINDOW_MS));
    for (Slot& slot : slots) TEST_ASSERT_EQUAL_UINT32(0, slot.sent);
}

void test_line_older_than_the_window_start_does_not_close_it(void) {
    count(42, 5000);
    closeIfExpired(slots[0], 4999);
    TEST_ASSERT_EQUAL_UINT32(1, slots[0].sent);
}

void test_repeating_line_survives_a_crowd_of_one_off_lines(void) {
    for (uint32_t i = 0; i < 5; i++) count(42, 0);
    for (uint64_t key = 100; key < 100 + 10 * SLOT_COUNT; key++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(key, 1));
    for (uint32_t i = 5; i < MAX_LINES_PER_WINDOW; i++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(42, 2));
    TEST_ASSERT_TRUE(count(42, 3) != NOT_HELD);
}

void test_line_is_sent_when_every_slot_is_holding(void) {
    for (uint64_t key = 1; key <= SLOT_COUNT; key++) {
        for (uint32_t i = 0; i <= MAX_LINES_PER_WINDOW; i++) count(key, 0);
    }
    for (uint32_t i = 0; i < 3 * MAX_LINES_PER_WINDOW; i++) TEST_ASSERT_EQUAL_INT(NOT_HELD, count(999, 1));
    for (Slot& slot : slots) TEST_ASSERT_EQUAL_UINT32(1, closeIfExpired(slot, WINDOW_MS)); // No held line was lost
}

void test_lines_are_held_from_the_first_when_there_is_no_room(void) {
    int slot = countLine(slots, 42, 0, false);
    TEST_ASSERT_TRUE(slot != NOT_HELD);
    countLine(slots, 42, 1, false);
    TEST_ASSERT_EQUAL_INT(NOT_HELD, count(42, 2)); // Room again: still within the lines to send
    TEST_ASSERT_EQUAL_UINT32(2, closeIfExpired(slots[slot], WINDOW_MS));
}

void test_restart_closes_every_window(void) {
    int slot = NOT_HELD;
    for (uint32_t i = 0; i < MAX_LINES_PER_WINDOW + 5; i++) slot = count(42, 1000 + i);
    TEST_ASSERT_EQUAL_UINT32(5, closeIfExpired(slots[slot], UINT64_MAX));
}

// ============================================================================
// Repeat count
// ============================================================================

void test_repeat_count_is_appended(void) {
    char message[128] = "WiFi attempt 260";
    appendRepeatCount(message, sizeof(message), 240, 1000, 1000 + 9 * 60 * 1000);
    TEST_ASSERT_EQUAL_STRING("WiFi attempt 260 (repeated 240 more times in 9 min)", message);
}

void test_single_held_line_is_unchanged(void) {
    char message[128] = "WiFi attempt 21";
    appendRepeatCount(message, sizeof(message), 1, 0, 1000);
    TEST_ASSERT_EQUAL_STRING("WiFi attempt 21", message);
}

void test_last_line_older_than_the_window_start_gives_no_huge_duration(void) {
    char message[128] = "x";
    appendRepeatCount(message, sizeof(message), 3, 1000, 999);
    TEST_ASSERT_EQUAL_STRING("x (repeated 3 more times in 0 ms)", message);
}

void test_long_message_is_shortened_to_fit(void) {
    char message[64];
    memset(message, 'a', sizeof(message) - 1);
    message[sizeof(message) - 1] = '\0';
    appendRepeatCount(message, sizeof(message), 4294967295U, 0, 5000);
    TEST_ASSERT_EQUAL_size_t(sizeof(message) - 1, strlen(message));
    TEST_ASSERT_NOT_NULL(strstr(message, "a (repeated 4294967295 more times in 5 s)"));
}

void test_shortening_does_not_split_a_utf8_character(void) {
    // Two-byte characters, at both alignments
    for (size_t offset = 0; offset < 2; offset++) {
        char message[64] = "";
        if (offset == 1) message[0] = 'a';
        for (size_t i = offset; i + 2 < sizeof(message); i += 2) memcpy(message + i, "\xC3\xA8", 3);
        appendRepeatCount(message, sizeof(message), 10, 0, 5000);
        const char* suffix = strstr(message, " (repeated 10 more times in 5 s)");
        TEST_ASSERT_NOT_NULL(suffix);
        TEST_ASSERT_EQUAL_size_t(0, ((size_t)(suffix - message) - offset) % 2);
    }
}

void test_buffer_too_small_for_the_count_is_left_alone(void) {
    char message[16] = "short";
    appendRepeatCount(message, sizeof(message), 10, 0, 5000);
    TEST_ASSERT_EQUAL_STRING("short", message);
}

int main(int, char **) {
    UNITY_BEGIN();

    RUN_TEST(test_key_ignores_numbers);
    RUN_TEST(test_key_differs_by_text);
    RUN_TEST(test_key_differs_by_level_and_origin);

    RUN_TEST(test_first_lines_are_sent_then_held);
    RUN_TEST(test_window_closes_with_the_held_count_and_starts_over);
    RUN_TEST(test_window_without_held_lines_closes_silently);
    RUN_TEST(test_line_older_than_the_window_start_does_not_close_it);
    RUN_TEST(test_repeating_line_survives_a_crowd_of_one_off_lines);
    RUN_TEST(test_line_is_sent_when_every_slot_is_holding);
    RUN_TEST(test_lines_are_held_from_the_first_when_there_is_no_room);
    RUN_TEST(test_restart_closes_every_window);

    RUN_TEST(test_repeat_count_is_appended);
    RUN_TEST(test_single_held_line_is_unchanged);
    RUN_TEST(test_last_line_older_than_the_window_start_gives_no_huge_duration);
    RUN_TEST(test_long_message_is_shortened_to_fit);
    RUN_TEST(test_shortening_does_not_split_a_utf8_character);
    RUN_TEST(test_buffer_too_small_for_the_count_is_left_alone);

    return UNITY_END();
}
