// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include <unity.h>

#include "rate_limit.h"

using namespace RateLimit;

void setUp() {}
void tearDown() {}

static const uint32_t MAX = 5;
static const uint32_t WINDOW_S = 10;
static uint32_t retryAfter;

static bool request(Window &window, uint64_t nowMs) { return allow(window, MAX, WINDOW_S, nowMs, retryAfter); }

static void fill(Window &window, uint64_t nowMs) {
    for (uint32_t i = 0; i < MAX; i++) TEST_ASSERT_TRUE(request(window, nowMs));
}

static void test_allows_up_to_the_ceiling() {
    Window window;
    fill(window, 1000);
    TEST_ASSERT_EQUAL(0, retryAfter);
    TEST_ASSERT_FALSE(request(window, 1000));
}

static void test_retry_after_is_the_time_left_and_never_zero() {
    Window window;
    fill(window, 1000);
    TEST_ASSERT_FALSE(request(window, 1000));
    TEST_ASSERT_EQUAL(10, retryAfter);
    TEST_ASSERT_FALSE(request(window, 7500));
    TEST_ASSERT_EQUAL(4, retryAfter);
    TEST_ASSERT_FALSE(request(window, 10999));
    TEST_ASSERT_EQUAL(1, retryAfter);
}

static void test_allows_again_after_the_window() {
    Window window;
    fill(window, 1000);
    TEST_ASSERT_FALSE(request(window, 10999));
    fill(window, 11000);
    TEST_ASSERT_FALSE(request(window, 11000));
}

static void test_refused_requests_do_not_extend_the_wait() {
    Window window;
    fill(window, 0);
    for (uint64_t t = 0; t < 10000; t += 100) TEST_ASSERT_FALSE(request(window, t));
    TEST_ASSERT_TRUE(request(window, 10000));
}

static void test_window_starts_at_the_first_request() {
    Window window;
    TEST_ASSERT_TRUE(request(window, 9000));
    TEST_ASSERT_TRUE(request(window, 18000));  // still the window opened at 9000
    TEST_ASSERT_EQUAL(2, window.count);
    TEST_ASSERT_TRUE(request(window, 19000));
    TEST_ASSERT_EQUAL(1, window.count);
}

static void test_time_beyond_32_bits() {
    Window window;
    const uint64_t late = (1ULL << 32) + 5000;
    fill(window, late);
    TEST_ASSERT_FALSE(request(window, late + 1000));
    TEST_ASSERT_TRUE(request(window, late + 10000));
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    UNITY_BEGIN();
    RUN_TEST(test_allows_up_to_the_ceiling);
    RUN_TEST(test_retry_after_is_the_time_left_and_never_zero);
    RUN_TEST(test_allows_again_after_the_window);
    RUN_TEST(test_refused_requests_do_not_extend_the_wait);
    RUN_TEST(test_window_starts_at_the_first_request);
    RUN_TEST(test_time_beyond_32_bits);
    return UNITY_END();
}
