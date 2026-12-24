// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi
//
// Host unit tests for the clock trust rules. Run with:
//   pio test -e native          (from WSL - Windows native toolchain is unreliable)

#include <unity.h>
#include "clock_trust.h"

using namespace ClockTrust;

void setUp(void) {}
void tearDown(void) {}

static const int64_t SECOND = 1000000LL;
static const int64_t REAL = 1794262000LL * SECOND; // the genuine offset: unix time at uptime 0
static const int64_t WRONG = REAL + 2026 * SECOND; // the answer of issue #305
static const uint32_t HOUR = 3600;
static const uint32_t MINUTE = 60;
static const int64_t LOST = -1;

// The running clock, stepped by the decisions as src/customtime.cpp does
struct Clock {
    State state;
    bool valid = false;
    int64_t offset = 0;
    uint32_t uptime = 5;

    Decision answer(Source source, int64_t answerOffset) {
        Decision decision = onAnswer(state, source, answerOffset, valid, offset, uptime);
        if (decision.apply) {
            offset = answerOffset;
            valid = true;
        }
        return decision;
    }
    Verification verification() const { return currentVerification(state, uptime); }

    // One sync round as src/customtime.cpp runs it: each source once, until settled.
    // LOST: the source does not answer.
    void round(int64_t gateway, int64_t pool, int64_t cloudflare) {
        const Source sources[] = {Source::GATEWAY, Source::POOL, Source::CLOUDFLARE};
        const int64_t answers[] = {gateway, pool, cloudflare};
        for (int i = 0; i < 3; i++) {
            if (answers[i] != LOST && answer(sources[i], answers[i]).settled) return;
            int64_t error = offset > REAL ? offset - REAL : REAL - offset;
            if (error > worstError) worstError = error;
        }
    }
    int64_t worstError = 0;
};

static Clock verifiedByNtp(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, REAL);
    clock.answer(Source::POOL, REAL);
    return clock;
}

static Clock verifiedByCloud(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, REAL);
    clock.answer(Source::CLOUD, REAL);
    return clock;
}

#define ASSERT_DECISION(expectedApply, expectedSettled, decision) \
    do {                                                          \
        Decision d = (decision);                                  \
        TEST_ASSERT_EQUAL(expectedApply, d.apply);                \
        TEST_ASSERT_EQUAL(expectedSettled, d.settled);            \
    } while (0)
#define ASSERT_VERIFICATION(expected, clock) \
    TEST_ASSERT_EQUAL(static_cast<int>(expected), static_cast<int>((clock).verification()))

// ============================================================================
// Agreement
// ============================================================================

void test_agree_within_tolerance_both_ways(void) {
    TEST_ASSERT_TRUE(agree(REAL, REAL + AGREEMENT_TOLERANCE_MICROS));
    TEST_ASSERT_TRUE(agree(REAL + AGREEMENT_TOLERANCE_MICROS, REAL));
    TEST_ASSERT_FALSE(agree(REAL, REAL + AGREEMENT_TOLERANCE_MICROS + 1));
    TEST_ASSERT_FALSE(agree(REAL + AGREEMENT_TOLERANCE_MICROS + 1, REAL));
}

// ============================================================================
// Cold boot
// ============================================================================

void test_first_answer_sets_the_clock_but_asks_another_source(void) {
    Clock clock;
    ASSERT_DECISION(true, false, clock.answer(Source::GATEWAY, REAL));
    ASSERT_VERIFICATION(Verification::NONE, clock);
}

void test_second_source_agreeing_verifies_the_clock(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, REAL);
    ASSERT_DECISION(true, true, clock.answer(Source::POOL, REAL + SECOND));
    ASSERT_VERIFICATION(Verification::NTP, clock);
}

void test_same_source_twice_does_not_verify(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, REAL);
    ASSERT_DECISION(true, false, clock.answer(Source::GATEWAY, REAL));
    ASSERT_VERIFICATION(Verification::NONE, clock);
}

void test_wrong_gateway_at_cold_boot_is_outvoted(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, WRONG);
    ASSERT_DECISION(true, false, clock.answer(Source::POOL, REAL));
    ASSERT_DECISION(true, true, clock.answer(Source::CLOUDFLARE, REAL));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    ASSERT_VERIFICATION(Verification::NTP, clock);
}

void test_wrong_second_source_at_cold_boot_is_outvoted(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, REAL);
    clock.answer(Source::POOL, WRONG);
    // Agrees with the gateway reading the pool displaced
    ASSERT_DECISION(true, true, clock.answer(Source::CLOUDFLARE, REAL));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    ASSERT_VERIFICATION(Verification::NTP, clock);
}

void test_clock_kept_across_a_reset_does_not_verify_its_own_source(void) {
    Clock clock;
    clock.valid = true;
    clock.offset = WRONG; // set by this same gateway before the reset
    ASSERT_DECISION(true, false, clock.answer(Source::GATEWAY, WRONG));
    ASSERT_VERIFICATION(Verification::NONE, clock);
}

void test_clock_kept_across_a_reset_never_outvotes_an_answer(void) {
    Clock clock;
    clock.valid = true;
    clock.offset = WRONG;
    clock.answer(Source::GATEWAY, REAL);
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    TEST_ASSERT_EQUAL(static_cast<int>(Source::NONE), static_cast<int>(clock.state.heldSource));
}

// ============================================================================
// Verified clock
// ============================================================================

void test_single_wrong_answer_is_held(void) {
    Clock clock = verifiedByNtp();
    clock.uptime += HOUR;
    ASSERT_DECISION(false, false, clock.answer(Source::GATEWAY, WRONG));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    // The second opinion agrees with the clock: the wrong answer is dropped
    ASSERT_DECISION(true, true, clock.answer(Source::POOL, REAL));
    TEST_ASSERT_EQUAL(static_cast<int>(Source::NONE), static_cast<int>(clock.state.heldSource));
}

void test_a_source_cannot_second_itself(void) {
    Clock clock = verifiedByNtp();
    ASSERT_DECISION(false, false, clock.answer(Source::GATEWAY, WRONG));
    ASSERT_DECISION(false, false, clock.answer(Source::GATEWAY, WRONG));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_two_wrong_sources_that_disagree_are_both_held(void) {
    Clock clock = verifiedByNtp();
    ASSERT_DECISION(false, false, clock.answer(Source::GATEWAY, WRONG));
    ASSERT_DECISION(false, false, clock.answer(Source::POOL, WRONG + 600 * SECOND));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_two_sources_agreeing_step_an_ntp_verified_clock(void) {
    Clock clock = verifiedByNtp();
    clock.answer(Source::GATEWAY, WRONG);
    ASSERT_DECISION(true, true, clock.answer(Source::POOL, WRONG));
    TEST_ASSERT_EQUAL_INT64(WRONG, clock.offset);
}

void test_small_corrections_are_applied(void) {
    Clock clock = verifiedByNtp();
    ASSERT_DECISION(true, true, clock.answer(Source::GATEWAY, REAL + SECOND / 4));
    TEST_ASSERT_EQUAL_INT64(REAL + SECOND / 4, clock.offset);
}

// ============================================================================
// Cloud time
// ============================================================================

void test_cloud_agreeing_verifies_without_touching_the_clock(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, REAL);
    ASSERT_DECISION(false, true, clock.answer(Source::CLOUD, REAL + SECOND));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    ASSERT_VERIFICATION(Verification::CLOUD, clock);
}

void test_cloud_corrects_an_ntp_verified_clock(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, WRONG);
    clock.answer(Source::POOL, WRONG);
    ASSERT_DECISION(true, true, clock.answer(Source::CLOUD, REAL));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_ntp_sources_agreeing_never_step_a_cloud_verified_clock(void) {
    // A network that redirects every NTP request to one wrong server
    Clock clock = verifiedByCloud();
    ASSERT_DECISION(false, false, clock.answer(Source::GATEWAY, WRONG));
    ASSERT_DECISION(false, false, clock.answer(Source::POOL, WRONG));
    ASSERT_DECISION(false, false, clock.answer(Source::CLOUDFLARE, WRONG));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_wrong_gateway_alone_stays_corrected_while_the_cloud_is_reachable(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, WRONG);
    for (int hour = 0; hour < 72; hour++) {
        clock.answer(Source::CLOUD, REAL);
        clock.uptime += HOUR;
        clock.answer(Source::GATEWAY, WRONG);
        TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    }
}

// ============================================================================
// Verification lifetime
// ============================================================================

void test_verification_lapses(void) {
    Clock clock = verifiedByNtp();
    clock.uptime += VERIFIED_LIFETIME_SECONDS;
    ASSERT_VERIFICATION(Verification::NTP, clock);
    clock.uptime += 1;
    ASSERT_VERIFICATION(Verification::NONE, clock);
}

void test_gateway_only_network_can_always_correct_itself(void) {
    Clock clock;
    clock.answer(Source::GATEWAY, WRONG);
    clock.uptime += HOUR;
    clock.answer(Source::GATEWAY, REAL);
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_lapsed_verification_lets_a_single_source_correct_the_clock(void) {
    Clock clock = verifiedByCloud();
    clock.offset += 60 * SECOND; // drifted while everything was unreachable
    clock.uptime += VERIFIED_LIFETIME_SECONDS + 1;
    ASSERT_DECISION(true, false, clock.answer(Source::GATEWAY, REAL));
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_one_source_does_not_renew_the_verification(void) {
    Clock clock = verifiedByNtp();
    clock.answer(Source::GATEWAY, REAL);
    for (int hour = 0; hour < 25; hour++) {
        clock.uptime += HOUR;
        clock.answer(Source::GATEWAY, REAL);
    }
    ASSERT_VERIFICATION(Verification::NONE, clock);
    // so the round goes on, and another source renews it
    ASSERT_DECISION(true, true, clock.answer(Source::POOL, REAL));
}

void test_slowly_drifting_gateway_is_caught(void) {
    // 5 s/h fast: every answer agrees with a clock that follows it, until the verification lapses.
    // From then on the gateway must not get the clock back, not even at the later lapses.
    Clock clock = verifiedByNtp();
    for (int hour = 1; hour <= 24 * 30; hour++) {
        clock.uptime += HOUR;
        clock.round(REAL + hour * 5 * SECOND, REAL, REAL);
        if (hour == 26) clock.worstError = 0;
        TEST_ASSERT_TRUE(clock.worstError < 26 * 5 * SECOND);
    }
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    TEST_ASSERT_EQUAL_INT64(0, clock.worstError);
}

// ============================================================================
// Disputes between unverified sources
// ============================================================================

void test_wrong_pool_with_no_third_source_is_settled_by_the_retry(void) {
    Clock clock;
    clock.round(REAL, WRONG, LOST);
    TEST_ASSERT_TRUE(isDisputed(clock.state, clock.uptime));
    clock.uptime += MINUTE;
    clock.round(REAL, WRONG, LOST); // same bad server, still in the DNS cache
    TEST_ASSERT_TRUE(isDisputed(clock.state, clock.uptime));
    clock.uptime += MINUTE;
    clock.round(REAL, REAL, LOST);
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    ASSERT_VERIFICATION(Verification::NTP, clock);
    TEST_ASSERT_FALSE(isDisputed(clock.state, clock.uptime));
}

void test_wrong_gateway_with_one_public_server_never_flaps(void) {
    Clock clock;
    clock.round(WRONG, REAL, LOST);
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
    clock.worstError = 0;
    for (int hour = 0; hour < 24 * 7; hour++) {
        clock.uptime += HOUR;
        clock.round(WRONG, REAL, LOST);
    }
    TEST_ASSERT_EQUAL_INT64(0, clock.worstError);
}

void test_gateway_replaces_a_public_server_unheard_for_a_day(void) {
    Clock clock;
    clock.round(LOST, WRONG, LOST);
    clock.uptime += HOUR;
    clock.round(REAL, LOST, LOST);
    TEST_ASSERT_EQUAL_INT64(WRONG, clock.offset);
    clock.uptime += VERIFIED_LIFETIME_SECONDS;
    clock.round(REAL, LOST, LOST);
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_single_source_is_not_a_dispute(void) {
    Clock clock;
    clock.round(REAL, LOST, LOST);
    TEST_ASSERT_FALSE(isDisputed(clock.state, clock.uptime));
}

// ============================================================================
// Manual set
// ============================================================================

void test_manual_set_drops_the_verification(void) {
    Clock clock = verifiedByCloud();
    onManualSet(clock.state);
    clock.offset = WRONG;
    ASSERT_VERIFICATION(Verification::NONE, clock);
    clock.answer(Source::GATEWAY, REAL);
    TEST_ASSERT_EQUAL_INT64(REAL, clock.offset);
}

void test_manual_set_does_not_verify_an_agreeing_source(void) {
    Clock clock;
    clock.valid = true;
    clock.offset = WRONG;
    onManualSet(clock.state);
    ASSERT_DECISION(true, false, clock.answer(Source::GATEWAY, WRONG));
    ASSERT_VERIFICATION(Verification::NONE, clock);
}

void test_manual_set_is_never_seconded(void) {
    Clock clock;
    clock.valid = true;
    clock.offset = WRONG;
    onManualSet(clock.state);
    clock.answer(Source::GATEWAY, REAL);
    TEST_ASSERT_EQUAL(static_cast<int>(Source::NONE), static_cast<int>(clock.state.heldSource));
}

void test_names(void) {
    TEST_ASSERT_EQUAL_STRING("gateway", sourceName(Source::GATEWAY));
    TEST_ASSERT_EQUAL_STRING("none", sourceName(Source::NONE));
    TEST_ASSERT_EQUAL_STRING("cloud", verificationName(Verification::CLOUD));
    TEST_ASSERT_EQUAL_STRING("none", verificationName(Verification::NONE));
}

int main(int, char**) {
    UNITY_BEGIN();

    RUN_TEST(test_agree_within_tolerance_both_ways);

    RUN_TEST(test_first_answer_sets_the_clock_but_asks_another_source);
    RUN_TEST(test_second_source_agreeing_verifies_the_clock);
    RUN_TEST(test_same_source_twice_does_not_verify);
    RUN_TEST(test_wrong_gateway_at_cold_boot_is_outvoted);
    RUN_TEST(test_wrong_second_source_at_cold_boot_is_outvoted);
    RUN_TEST(test_clock_kept_across_a_reset_does_not_verify_its_own_source);
    RUN_TEST(test_clock_kept_across_a_reset_never_outvotes_an_answer);

    RUN_TEST(test_single_wrong_answer_is_held);
    RUN_TEST(test_a_source_cannot_second_itself);
    RUN_TEST(test_two_wrong_sources_that_disagree_are_both_held);
    RUN_TEST(test_two_sources_agreeing_step_an_ntp_verified_clock);
    RUN_TEST(test_small_corrections_are_applied);

    RUN_TEST(test_cloud_agreeing_verifies_without_touching_the_clock);
    RUN_TEST(test_cloud_corrects_an_ntp_verified_clock);
    RUN_TEST(test_ntp_sources_agreeing_never_step_a_cloud_verified_clock);
    RUN_TEST(test_wrong_gateway_alone_stays_corrected_while_the_cloud_is_reachable);

    RUN_TEST(test_verification_lapses);
    RUN_TEST(test_gateway_only_network_can_always_correct_itself);
    RUN_TEST(test_lapsed_verification_lets_a_single_source_correct_the_clock);
    RUN_TEST(test_one_source_does_not_renew_the_verification);
    RUN_TEST(test_slowly_drifting_gateway_is_caught);

    RUN_TEST(test_wrong_pool_with_no_third_source_is_settled_by_the_retry);
    RUN_TEST(test_wrong_gateway_with_one_public_server_never_flaps);
    RUN_TEST(test_gateway_replaces_a_public_server_unheard_for_a_day);
    RUN_TEST(test_single_source_is_not_a_dispute);

    RUN_TEST(test_manual_set_drops_the_verification);
    RUN_TEST(test_manual_set_does_not_verify_an_agreeing_source);
    RUN_TEST(test_manual_set_is_never_seconded);
    RUN_TEST(test_names);

    return UNITY_END();
}
