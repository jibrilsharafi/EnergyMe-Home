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

static void test_static_addressing_must_form_a_reachable_network(void) {
    constexpr uint32_t mask24 = 0xFFFFFF00u;
    constexpr uint32_t host = 0xC0A80215u;     // 192.168.2.21
    constexpr uint32_t gateway = 0xC0A80201u;  // 192.168.2.1

    TEST_ASSERT_TRUE(isUsableStaticAddressing(host, gateway, mask24));
    TEST_ASSERT_TRUE(isUsableStaticAddressing(0xAC1005F7u, 0xAC100001u, 0xFFFF0000u));  // 172.16.5.247/16 via 172.16.0.1
    TEST_ASSERT_TRUE(isUsableStaticAddressing(0x0A000001u, 0x0A000002u, 0xFFFFFFFCu));  // /30 point-to-point

    TEST_ASSERT_FALSE(isUsableStaticAddressing(host, 0x0A000001u, mask24));     // Gateway on another LAN
    TEST_ASSERT_FALSE(isUsableStaticAddressing(host, gateway, 0xFF00FF00u));    // Non-contiguous mask
    TEST_ASSERT_FALSE(isUsableStaticAddressing(host, gateway, 0xFFFFFFFFu));    // /32 leaves no gateway
    TEST_ASSERT_FALSE(isUsableStaticAddressing(host, gateway, 0xFFFFFFFEu));    // /31
    TEST_ASSERT_FALSE(isUsableStaticAddressing(gateway, gateway, mask24));      // Address is the gateway
    TEST_ASSERT_FALSE(isUsableStaticAddressing(0xC0A80200u, gateway, mask24));  // Network address
    TEST_ASSERT_FALSE(isUsableStaticAddressing(0xC0A802FFu, gateway, mask24));  // Broadcast address
    TEST_ASSERT_FALSE(isUsableStaticAddressing(host, 0xC0A802FFu, mask24));     // Gateway is the broadcast
}

static void test_ethernet_setup_is_accepted_only_on_products_with_ethernet(void) {
    TEST_ASSERT_EQUAL(EthernetSetupDecision::NOT_REQUESTED, decideEthernetSetup(false, true));
    TEST_ASSERT_EQUAL(EthernetSetupDecision::NOT_REQUESTED, decideEthernetSetup(false, false));
    TEST_ASSERT_EQUAL(EthernetSetupDecision::ACCEPT, decideEthernetSetup(true, true));
    TEST_ASSERT_EQUAL(EthernetSetupDecision::REJECT_NO_ETHERNET, decideEthernetSetup(true, false));
}

void runStaticIpSetupTests(void) {
    RUN_TEST(test_setup_defaults_to_dhcp_with_the_page_subnet);
    RUN_TEST(test_blank_subnet_and_dns_take_the_defaults);
    RUN_TEST(test_explicit_subnet_and_dns_are_kept);
    RUN_TEST(test_setup_static_ip_always_keeps_dhcp_fallback);
    RUN_TEST(test_disabled_setup_is_left_untouched);
    RUN_TEST(test_ap_overlap_with_setup_static_network_is_detected);
    RUN_TEST(test_static_addressing_must_form_a_reachable_network);
    RUN_TEST(test_ethernet_setup_is_accepted_only_on_products_with_ethernet);
}