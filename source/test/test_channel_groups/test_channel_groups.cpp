// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi
//
// Host unit tests for ChannelGroups. Run with:
//   pio test -e native -f test_channel_groups   (from WSL - Windows native toolchain is unreliable)

#include <unity.h>

#include "channel_groups.h"

using namespace ChannelGroups;

static constexpr size_t COUNT = 6;
static Member live[COUNT];
static Member wanted[COUNT];

static constexpr uint32_t bit(uint8_t channel) { return 1UL << channel; }

static void both(uint8_t channel, Member member) {
    live[channel] = member;
    wanted[channel] = member;
}

// 0: the grid. 1, 2, 3: an active load group. 4: a load on its own. 5: off, with a leftover label.
void setUp(void) {
    both(0, {true, CHANNEL_ROLE_GRID, "Mains"});
    both(1, {true, CHANNEL_ROLE_LOAD, "Oven"});
    both(2, {true, CHANNEL_ROLE_LOAD, "Oven"});
    both(3, {true, CHANNEL_ROLE_LOAD, "Oven"});
    both(4, {true, CHANNEL_ROLE_LOAD, "Lights"});
    both(5, {false, CHANNEL_ROLE_LOAD, "Mains"});
}
void tearDown(void) {}

void test_an_inactive_channel_is_outside_the_rule(void) {
    wanted[5].role = CHANNEL_ROLE_PV;
    TEST_ASSERT_EQUAL_HEX32(bit(5), settle(live, wanted, COUNT, bit(5)));
    wanted[5].active = true;
    TEST_ASSERT_EQUAL_HEX32(0, settle(live, wanted, COUNT, bit(5)));
}

void test_labels_match_exactly(void) {
    wanted[1].role = CHANNEL_ROLE_PV;
    wanted[1].groupLabel = "Oven ";
    TEST_ASSERT_EQUAL_HEX32(bit(1), settle(live, wanted, COUNT, bit(1)));
    wanted[1].groupLabel = "oven";
    TEST_ASSERT_EQUAL_HEX32(bit(1), settle(live, wanted, COUNT, bit(1)));
}

void test_a_whole_group_changes_role(void) {
    for (uint8_t i = 1; i <= 3; i++) wanted[i].role = CHANNEL_ROLE_BATTERY;
    const uint32_t mask = bit(1) | bit(2) | bit(3);
    TEST_ASSERT_EQUAL_HEX32(mask, settle(live, wanted, COUNT, mask));
}

// 3 is in the same write for another field, say its label: that one still applies.
void test_part_of_a_group_is_refused_and_its_unchanged_sibling_is_not(void) {
    wanted[1].role = wanted[2].role = CHANNEL_ROLE_BATTERY;
    TEST_ASSERT_EQUAL_HEX32(bit(3), settle(live, wanted, COUNT, bit(1) | bit(2) | bit(3)));
}

void test_a_group_already_mixed_takes_other_edits_and_can_be_repaired(void) {
    both(1, {true, CHANNEL_ROLE_PV, "Oven"});
    TEST_ASSERT_EQUAL_HEX32(bit(1) | bit(2), settle(live, wanted, COUNT, bit(1) | bit(2)));
    wanted[2].role = CHANNEL_ROLE_PV;
    TEST_ASSERT_EQUAL_HEX32(0, settle(live, wanted, COUNT, bit(2)));
    wanted[2].role = CHANNEL_ROLE_LOAD;
    wanted[1].role = CHANNEL_ROLE_LOAD;
    TEST_ASSERT_EQUAL_HEX32(bit(1), settle(live, wanted, COUNT, bit(1)));
}

// Channel 3 was refused for another reason (say a bad phase), so it is not in the mask.
void test_a_group_does_not_split_when_one_channel_cannot_follow(void) {
    for (uint8_t i = 1; i <= 3; i++) wanted[i].role = CHANNEL_ROLE_BATTERY;
    wanted[4].role = CHANNEL_ROLE_PV;
    TEST_ASSERT_EQUAL_HEX32(bit(4), settle(live, wanted, COUNT, bit(1) | bit(2) | bit(4)));
}

void test_contradicting_roles_in_one_write_are_refused(void) {
    wanted[1].role = CHANNEL_ROLE_BATTERY;
    wanted[2].role = CHANNEL_ROLE_BATTERY;
    wanted[3].role = CHANNEL_ROLE_PV;
    TEST_ASSERT_EQUAL_HEX32(0, settle(live, wanted, COUNT, bit(1) | bit(2) | bit(3)));
}

void test_a_channel_switched_on_joins_the_group_with_its_new_role(void) {
    live[3].active = false;
    for (uint8_t i = 1; i <= 3; i++) wanted[i].role = CHANNEL_ROLE_BATTERY;
    const uint32_t mask = bit(1) | bit(2) | bit(3);
    TEST_ASSERT_EQUAL_HEX32(mask, settle(live, wanted, COUNT, mask));
}

void test_a_channel_switched_on_with_the_old_role_is_refused(void) {
    both(3, {false, CHANNEL_ROLE_PV, "Oven"});
    wanted[3].active = true;
    TEST_ASSERT_EQUAL_HEX32(0, settle(live, wanted, COUNT, bit(3)));
}

void test_a_sibling_switched_off_in_the_same_write_no_longer_counts(void) {
    wanted[1].role = wanted[2].role = CHANNEL_ROLE_BATTERY;
    wanted[3].active = false;
    const uint32_t mask = bit(1) | bit(2) | bit(3);
    TEST_ASSERT_EQUAL_HEX32(mask, settle(live, wanted, COUNT, mask));
}

// 4 cannot join the grid group; without it leaving, "Lights" keeps a load, so 5 cannot be pv there.
void test_a_refusal_carries_on_to_the_channels_that_relied_on_it(void) {
    wanted[4] = {true, CHANNEL_ROLE_LOAD, "Mains"};
    wanted[5] = {true, CHANNEL_ROLE_PV, "Lights"};
    TEST_ASSERT_EQUAL_HEX32(0, settle(live, wanted, COUNT, bit(4) | bit(5)));
}

int main(int, char **) {
    UNITY_BEGIN();
    RUN_TEST(test_an_inactive_channel_is_outside_the_rule);
    RUN_TEST(test_labels_match_exactly);
    RUN_TEST(test_a_whole_group_changes_role);
    RUN_TEST(test_part_of_a_group_is_refused_and_its_unchanged_sibling_is_not);
    RUN_TEST(test_a_group_already_mixed_takes_other_edits_and_can_be_repaired);
    RUN_TEST(test_a_group_does_not_split_when_one_channel_cannot_follow);
    RUN_TEST(test_contradicting_roles_in_one_write_are_refused);
    RUN_TEST(test_a_channel_switched_on_joins_the_group_with_its_new_role);
    RUN_TEST(test_a_channel_switched_on_with_the_old_role_is_refused);
    RUN_TEST(test_a_sibling_switched_off_in_the_same_write_no_longer_counts);
    RUN_TEST(test_a_refusal_carries_on_to_the_channels_that_relied_on_it);
    return UNITY_END();
}
