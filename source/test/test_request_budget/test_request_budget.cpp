// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include <unity.h>

#include "request_budget.h"

static constexpr size_t MAX_BYTES = RequestBudget::MAX_BYTES;
static constexpr size_t ENTRY_BYTES = RequestBudget::ENTRY_BYTES;
static constexpr size_t FREE_BYTES = RequestBudget::FREE_BYTES;
static constexpr size_t MAX_SERVER_BYTES = RequestBudget::MAX_SERVER_BYTES;

void setUp() {}
void tearDown() {}

static void test_bytes_add_up_to_the_limit() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(MAX_BYTES - 1, 0));
    TEST_ASSERT_TRUE(budget.fits(1, 0));
    TEST_ASSERT_TRUE(budget.fits(0, 0));
    TEST_ASSERT_FALSE(budget.fits(1, 0));
    TEST_ASSERT_FALSE(budget.fits(0, 0));  // and stays over
    TEST_ASSERT_FALSE(budget.isServerFull());
}

static void test_entries_count_as_bytes() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(0, MAX_BYTES / ENTRY_BYTES));
    TEST_ASSERT_FALSE(budget.fits(1, MAX_BYTES / ENTRY_BYTES));
}

static void test_dropping_does_not_raise_the_request_limit() {
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(MAX_BYTES, 0));
    budget.drop(MAX_BYTES);
    TEST_ASSERT_FALSE(budget.fits(1, 0));
}

// Takes the whole shared budget, 1 KB per request
struct FullServer {
    RequestBudget requests[MAX_SERVER_BYTES / 1024];
    FullServer() {
        for (RequestBudget &request : requests) TEST_ASSERT_TRUE(request.fits(FREE_BYTES + 1024, 0));
    }
};

static void test_requests_share_one_limit() {
    {
        FullServer full;
        RequestBudget budget;
        TEST_ASSERT_FALSE(budget.fits(FREE_BYTES + 1, 0));
        TEST_ASSERT_TRUE(budget.isServerFull());
        TEST_ASSERT_FALSE(budget.fits(0, 0));  // and stays refused
    }
    FullServer again;  // everything was given back, also by the refused one
}

static void test_small_requests_pass_on_a_full_server() {
    FullServer full;
    RequestBudget budgets[20];
    for (RequestBudget &budget : budgets) TEST_ASSERT_TRUE(budget.fits(FREE_BYTES, 0));
}

static void test_dropped_bytes_are_given_back() {
    FullServer full;
    full.requests[0].drop(1);
    TEST_ASSERT_TRUE(full.requests[0].fits(0, 0));
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(FREE_BYTES + 1, 0));
}

static void test_a_browser_only_pays_for_what_is_kept() {
    FullServer full;
    RequestBudget budget;
    TEST_ASSERT_TRUE(budget.fits(60, 0));                                // request line
    for (int i = 0; i < 30; i++) {
        TEST_ASSERT_TRUE(budget.fits(90, 0));
        budget.drop(90);
    }
    TEST_ASSERT_TRUE(budget.fits(350, 0));                               // Authorization
    TEST_ASSERT_TRUE(budget.fits(0, 1));                                 // If-None-Match
}

static void test_kept_headers() {
    TEST_ASSERT_TRUE(RequestBudget::keepsHeader("If-None-Match"));
    TEST_ASSERT_TRUE(RequestBudget::keepsHeader("x-md5"));
    TEST_ASSERT_FALSE(RequestBudget::keepsHeader("Cookie"));
    TEST_ASSERT_FALSE(RequestBudget::keepsHeader(""));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_bytes_add_up_to_the_limit);
    RUN_TEST(test_entries_count_as_bytes);
    RUN_TEST(test_dropping_does_not_raise_the_request_limit);
    RUN_TEST(test_requests_share_one_limit);
    RUN_TEST(test_small_requests_pass_on_a_full_server);
    RUN_TEST(test_dropped_bytes_are_given_back);
    RUN_TEST(test_a_browser_only_pays_for_what_is_kept);
    RUN_TEST(test_kept_headers);
    return UNITY_END();
}
