// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include <unity.h>

#include "request_budget.h"

void setUp() {}
void tearDown() {}

static void test_bytes_add_up_to_the_limit() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(RequestBudget::MAX_BYTES - 1, 0));
    TEST_ASSERT_TRUE(budget.fits(1, 0));
    TEST_ASSERT_TRUE(budget.fits(0, 0));
    TEST_ASSERT_FALSE(budget.fits(1, 0));
    TEST_ASSERT_FALSE(budget.fits(0, 0));  // and stays over
}

static void test_entries_up_to_the_limit() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(1, RequestBudget::MAX_ENTRIES));
    TEST_ASSERT_FALSE(budget.fits(1, RequestBudget::MAX_ENTRIES + 1));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_bytes_add_up_to_the_limit);
    RUN_TEST(test_entries_up_to_the_limit);
    return UNITY_END();
}
