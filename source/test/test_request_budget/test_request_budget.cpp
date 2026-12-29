// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include <unity.h>

#include <cstdint>

#include "request_budget.h"

void setUp() {}
void tearDown() {}

static void test_bytes_up_to_the_limit() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.addBytes(RequestBudget::MAX_BYTES - 1));
    TEST_ASSERT_TRUE(budget.addBytes(1));
    TEST_ASSERT_FALSE(budget.exceeded());
    TEST_ASSERT_FALSE(budget.addBytes(1));
    TEST_ASSERT_TRUE(budget.exceeded());
}

static void test_entries_up_to_the_limit() {
    RequestBudget budget;
    for (size_t i = 0; i < RequestBudget::MAX_ENTRIES; i++) TEST_ASSERT_TRUE(budget.addEntry());
    TEST_ASSERT_FALSE(budget.exceeded());
    TEST_ASSERT_FALSE(budget.addEntry());
    TEST_ASSERT_TRUE(budget.exceeded());
}

static void test_stays_exceeded() {
    RequestBudget budget;
    TEST_ASSERT_FALSE(budget.addBytes(RequestBudget::MAX_BYTES + 1));
    TEST_ASSERT_FALSE(budget.addBytes(0));
    TEST_ASSERT_FALSE(budget.addEntry());
}

static void test_a_huge_count_does_not_wrap() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.addBytes(10));
    TEST_ASSERT_FALSE(budget.addBytes(SIZE_MAX));
}

// Chrome on /api/v1 with Digest credentials, behind a reverse proxy that adds its own headers.
static void test_a_real_request_fits() {
    RequestBudget budget;
    for (int i = 0; i < 32; i++) TEST_ASSERT_TRUE(budget.addEntry());
    TEST_ASSERT_TRUE(budget.addBytes(2500));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_bytes_up_to_the_limit);
    RUN_TEST(test_entries_up_to_the_limit);
    RUN_TEST(test_stays_exceeded);
    RUN_TEST(test_a_huge_count_does_not_wrap);
    RUN_TEST(test_a_real_request_fits);
    return UNITY_END();
}
