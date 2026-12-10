// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

// Delivery evidence for QoS 0 publishes. PubSubClient cannot publish at QoS 1,
// so a publish that "succeeded" only means its bytes were handed to TLS. A
// PINGREQ written after the publish travels on the same TCP stream, so the
// broker can only answer it once it has read every byte before it: its
// PINGRESP proves the publish reached the broker. The broker answers pings in
// order, so the Nth PINGRESP of a connection answers its Nth PINGREQ.
//
// The probe watches both directions of the MQTT byte stream (it sees the
// client's own keep-alive pings too) and counts pings and their responses per
// connection. Host-testable; see test/test_mqtt_delivery_probe.

namespace MqttDeliveryProbe {

constexpr uint8_t PACKET_PINGREQ = 12;
constexpr uint8_t PACKET_PINGRESP = 13;

// Splits a byte stream into MQTT control packets (fixed header, remaining
// length, body) without buffering them.
class PacketFramer {
public:
    static constexpr int NO_PACKET = -1;

    void reset();

    // Returns the packet type (0-15) when `byte` completes a packet, else NO_PACKET
    int feed(uint8_t byte);

    // A remaining length longer than 4 bytes: the stream can no longer be followed
    bool isBroken() const { return _state == State::Broken; }

private:
    enum class State : uint8_t { Header, Length, Body, Broken };

    State _state = State::Header;
    uint8_t _type = 0;
    uint8_t _lengthBytes = 0;
    uint32_t _multiplier = 1;
    uint32_t _remaining = 0;
};

struct Ticket {
    uint32_t connection = 0;
    uint32_t ping = 0; // Ordinal of the PINGREQ whose answer confirms delivery
};

class Probe {
public:
    // A new or closed connection: tickets issued before it can no longer be confirmed
    void onConnectionReset();

    void onOutbound(const uint8_t* data, size_t length);
    void onInbound(const uint8_t* data, size_t length);

    // For the PINGREQ just written: confirmed once the broker answers it
    Ticket ticketForLastPing() const { return {_connection, _pingsSent}; }

    bool isConfirmed(const Ticket& ticket) const;

    // Will never be confirmed: the connection changed or its stream can no longer be followed
    bool isLost(const Ticket& ticket) const;

private:
    PacketFramer _outbound;
    PacketFramer _inbound;
    uint32_t _connection = 0;
    uint32_t _pingsSent = 0;
    uint32_t _pongsReceived = 0;
};

}  // namespace MqttDeliveryProbe
