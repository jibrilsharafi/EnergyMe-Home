// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi
//
// Host unit tests for MqttDeliveryProbe. Run with:
//   pio test -e native          (from WSL - Windows native toolchain is unreliable)

#include <unity.h>
#include <vector>
#include "mqtt_delivery_probe.h"

using namespace MqttDeliveryProbe;

void setUp(void) {}
void tearDown(void) {}

static const uint8_t PINGREQ[] = {0xC0, 0x00};
static const uint8_t PINGRESP[] = {0xD0, 0x00};

// QoS 0 PUBLISH with a 2-byte topic and `payload` bytes of `filler` 0x00 pairs, which look like pings
static std::vector<uint8_t> publish(size_t payload, uint8_t filler = 0xC0) {
    size_t remaining = 2 + 2 + payload;
    std::vector<uint8_t> packet = {0x30};
    do {
        uint8_t byte = remaining % 128;
        remaining /= 128;
        if (remaining > 0) byte |= 0x80;
        packet.push_back(byte);
    } while (remaining > 0);
    packet.insert(packet.end(), {0x00, 0x02, 'a', 'b'});
    for (size_t i = 0; i < payload; i++) packet.push_back(i % 2 == 0 ? filler : 0x00);
    return packet;
}

static void send(Probe& probe, const std::vector<uint8_t>& bytes) { probe.onOutbound(bytes.data(), bytes.size()); }

// ============================================================================
// PacketFramer
// ============================================================================

void test_framer_reports_zero_length_packet_on_its_length_byte(void) {
    PacketFramer framer;
    TEST_ASSERT_EQUAL_INT(PacketFramer::NO_PACKET, framer.feed(0xD0));
    TEST_ASSERT_EQUAL_INT(PACKET_PINGRESP, framer.feed(0x00));
}

void test_framer_reports_packet_on_its_last_body_byte(void) {
    PacketFramer framer;
    std::vector<uint8_t> packet = publish(3);
    for (size_t i = 0; i + 1 < packet.size(); i++) TEST_ASSERT_EQUAL_INT(PacketFramer::NO_PACKET, framer.feed(packet[i]));
    TEST_ASSERT_EQUAL_INT(3, framer.feed(packet.back()));
}

void test_framer_follows_multi_byte_remaining_length(void) {
    PacketFramer framer;
    std::vector<uint8_t> packet = publish(48 * 1024);
    int completed = 0;
    for (uint8_t byte : packet) {
        if (framer.feed(byte) != PacketFramer::NO_PACKET) completed++;
    }
    TEST_ASSERT_EQUAL_INT(1, completed);
    TEST_ASSERT_EQUAL_INT(PacketFramer::NO_PACKET, framer.feed(0xC0));
    TEST_ASSERT_EQUAL_INT(PACKET_PINGREQ, framer.feed(0x00));
}

void test_framer_breaks_on_five_length_bytes(void) {
    PacketFramer framer;
    framer.feed(0x30);
    for (int i = 0; i < 4; i++) framer.feed(0xFF);
    TEST_ASSERT_TRUE(framer.isBroken());
    TEST_ASSERT_EQUAL_INT(PacketFramer::NO_PACKET, framer.feed(0x00));
    framer.reset();
    TEST_ASSERT_FALSE(framer.isBroken());
}

// ============================================================================
// Probe
// ============================================================================

void test_ping_bytes_inside_a_payload_are_not_counted(void) {
    Probe probe;
    probe.onConnectionReset();
    send(probe, publish(100));
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    TEST_ASSERT_EQUAL_UINT32(1, ticket.ping);
}

void test_confirmed_only_after_its_ping_is_answered(void) {
    Probe probe;
    probe.onConnectionReset();
    send(probe, publish(10));
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
    probe.onInbound(PINGRESP, sizeof(PINGRESP));
    TEST_ASSERT_TRUE(probe.isConfirmed(ticket));
}

void test_answer_to_an_earlier_ping_does_not_confirm(void) {
    Probe probe;
    probe.onConnectionReset();
    probe.onOutbound(PINGREQ, sizeof(PINGREQ)); // Keep-alive ping sent before the publish
    send(probe, publish(10));
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    probe.onInbound(PINGRESP, sizeof(PINGRESP));
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
    probe.onInbound(PINGRESP, sizeof(PINGRESP));
    TEST_ASSERT_TRUE(probe.isConfirmed(ticket));
}

void test_inbound_publish_does_not_confirm(void) {
    Probe probe;
    probe.onConnectionReset();
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    std::vector<uint8_t> inbound = publish(20, 0xD0);
    probe.onInbound(inbound.data(), inbound.size());
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
}

void test_byte_by_byte_inbound_confirms(void) {
    Probe probe;
    probe.onConnectionReset();
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    probe.onInbound(&PINGRESP[0], 1);
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
    probe.onInbound(&PINGRESP[1], 1);
    TEST_ASSERT_TRUE(probe.isConfirmed(ticket));
}

void test_reconnect_loses_outstanding_ticket(void) {
    Probe probe;
    probe.onConnectionReset();
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    probe.onConnectionReset();
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    probe.onInbound(PINGRESP, sizeof(PINGRESP));
    TEST_ASSERT_TRUE(probe.isLost(ticket));
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
}

void test_short_write_breaking_the_stream_loses_ticket(void) {
    Probe probe;
    probe.onConnectionReset();
    probe.onOutbound(PINGREQ, sizeof(PINGREQ));
    Ticket ticket = probe.ticketForLastPing();
    const uint8_t garbage[] = {0x30, 0xFF, 0xFF, 0xFF, 0xFF};
    probe.onInbound(garbage, sizeof(garbage));
    TEST_ASSERT_TRUE(probe.isLost(ticket));
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
}

void test_ticket_without_any_ping_never_confirms(void) {
    Probe probe;
    probe.onConnectionReset();
    Ticket ticket = probe.ticketForLastPing();
    TEST_ASSERT_FALSE(probe.isConfirmed(ticket));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_framer_reports_zero_length_packet_on_its_length_byte);
    RUN_TEST(test_framer_reports_packet_on_its_last_body_byte);
    RUN_TEST(test_framer_follows_multi_byte_remaining_length);
    RUN_TEST(test_framer_breaks_on_five_length_bytes);
    RUN_TEST(test_ping_bytes_inside_a_payload_are_not_counted);
    RUN_TEST(test_confirmed_only_after_its_ping_is_answered);
    RUN_TEST(test_answer_to_an_earlier_ping_does_not_confirm);
    RUN_TEST(test_inbound_publish_does_not_confirm);
    RUN_TEST(test_byte_by_byte_inbound_confirms);
    RUN_TEST(test_reconnect_loses_outstanding_ticket);
    RUN_TEST(test_short_write_breaking_the_stream_loses_ticket);
    RUN_TEST(test_ticket_without_any_ping_never_confirms);
    return UNITY_END();
}
