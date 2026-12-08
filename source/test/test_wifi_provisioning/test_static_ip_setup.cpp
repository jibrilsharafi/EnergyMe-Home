// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

// Host tests for the static-IP block of the WiFi setup request. Address validation
// itself lives in the firmware configuration module; these cover the setup-specific
// defaults and the safety policy that must hold before it is handed over.

#include <unity.h>

#include <cstring>

#include "wifi_provisioning.h"

using namespace WifiProvisioning;

static void test_setup_defaults_to_dhcp_with_the_page_subnet(void) {
    StaticIpSetup setup;
    initStaticIpSetup(setup);

    TEST_ASSERT_FALSE(setup.enabled);
    TEST_ASSERT_EQUAL_STRING("255.255.255.0", setup.subnet);
    TEST_ASSERT_TRUE(setup.fallbackToDhcp);
    TEST_ASSERT_EQUAL_STRING("", setup.ip);
    TEST_ASSERT_EQUAL_STRING("", setup.gateway);
    TEST_ASSERT_EQUAL_STRING("", setup.dns1);
}

static void test_blank_subnet_and_dns_take_the_defaults(void) {
    StaticIpSetup setup;
    initStaticIpSetup(setup);
    setup.enabled = true;
    std::strcpy(setup.ip, "192.168.1.50");
    std::strcpy(setup.gateway, "192.168.1.1");
    setup.subnet[0] = '\0';

    normalizeStaticIpSetup(setup);

    TEST_ASSERT_EQUAL_STRING("255.255.255.0", setup.subnet);
    TEST_ASSERT_EQUAL_STRING("192.168.1.1", setup.dns1);
    TEST_ASSERT_EQUAL_STRING("", setup.dns2);
}

static void test_explicit_subnet_and_dns_are_kept(void) {
    StaticIpSetup setup;
    initStaticIpSetup(setup);
    setup.enabled = true;
    std::strcpy(setup.ip, "10.0.0.50");
    std::strcpy(setup.gateway, "10.0.0.1");
    std::strcpy(setup.subnet, "255.255.0.0");
    std::strcpy(setup.dns1, "1.1.1.1");
    std::strcpy(setup.dns2, "8.8.8.8");

    normalizeStaticIpSetup(setup);

    TEST_ASSERT_EQUAL_STRING("255.255.0.0", setup.subnet);
    TEST_ASSERT_EQUAL_STRING("1.1.1.1", setup.dns1);
    TEST_ASSERT_EQUAL_STRING("8.8.8.8", setup.dns2);
}

static void test_setup_static_ip_always_keeps_dhcp_fallback(void) {
    StaticIpSetup setup;
    initStaticIpSetup(setup);
    setup.enabled = true;
    setup.fallbackToDhcp = false;  // Never offered by the setup page

    normalizeStaticIpSetup(setup);

    TEST_ASSERT_TRUE(setup.fallbackToDhcp);
}

static void test_disabled_setup_is_left_untouched(void) {
    StaticIpSetup setup;
    initStaticIpSetup(setup);
    setup.fallbackToDhcp = false;

    normalizeStaticIpSetup(setup);

    TEST_ASSERT_FALSE(setup.fallbackToDhcp);
    TEST_ASSERT_EQUAL_STRING("255.255.255.0", setup.subnet);
}

static void test_ap_overlap_with_setup_static_network_is_detected(void) {
    constexpr uint32_t ap = 0xAC1F2A01u;          // 172.31.42.1
    constexpr uint32_t sameLan = 0xAC1F2A32u;     // 172.31.42.50
    constexpr uint32_t otherLan = 0xC0A80132u;    // 192.168.1.50
    constexpr uint32_t widerLan = 0xAC1F2B01u;    // 172.31.43.1, inside 172.31.0.0/16

    TEST_ASSERT_FALSE(shouldMoveApForStatic(0u, 24u, sameLan, 24u));  // No AP is up
    TEST_ASSERT_TRUE(shouldMoveApForStatic(ap, 24u, sameLan, 24u));
    TEST_ASSERT_FALSE(shouldMoveApForStatic(ap, 24u, otherLan, 24u));
    TEST_ASSERT_TRUE(shouldMoveApForStatic(ap, 24u, widerLan, 16u));
}

void runStaticIpSetupTests(void) {
    RUN_TEST(test_setup_defaults_to_dhcp_with_the_page_subnet);
    RUN_TEST(test_blank_subnet_and_dns_take_the_defaults);
    RUN_TEST(test_explicit_subnet_and_dns_are_kept);
    RUN_TEST(test_setup_static_ip_always_keeps_dhcp_fallback);
    RUN_TEST(test_disabled_setup_is_left_untouched);
    RUN_TEST(test_ap_overlap_with_setup_static_network_is_detected);
}