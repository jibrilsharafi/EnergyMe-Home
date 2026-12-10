// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#include "mqtt_delivery_probe.h"

namespace MqttDeliveryProbe {

static constexpr uint8_t MAX_LENGTH_BYTES = 4;

void PacketFramer::reset() {
    _state = State::Header;
    _type = 0;
    _lengthBytes = 0;
    _multiplier = 1;
    _remaining = 0;
}

int PacketFramer::feed(uint8_t byte) {
    switch (_state) {
        case State::Header:
            _type = byte >> 4;
            _lengthBytes = 0;
            _multiplier = 1;
            _remaining = 0;
            _state = State::Length;
            return NO_PACKET;

        case State::Length:
            _remaining += (uint32_t)(byte & 0x7F) * _multiplier;
            _multiplier *= 128;
            _lengthBytes++;
            if (byte & 0x80) {
                if (_lengthBytes >= MAX_LENGTH_BYTES) _state = State::Broken;
                return NO_PACKET;
            }
            if (_remaining == 0) {
                _state = State::Header;
                return _type;
            }
            _state = State::Body;
            return NO_PACKET;

        case State::Body:
            if (--_remaining > 0) return NO_PACKET;
            _state = State::Header;
            return _type;

        case State::Broken:
            return NO_PACKET;
    }
    return NO_PACKET;
}

void Probe::onConnectionReset() {
    _outbound.reset();
    _inbound.reset();
    _connection++;
    _pingsSent = 0;
    _pongsReceived = 0;
}

void Probe::onOutbound(const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (_outbound.feed(data[i]) == PACKET_PINGREQ) _pingsSent++;
    }
}

void Probe::onInbound(const uint8_t* data, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (_inbound.feed(data[i]) == PACKET_PINGRESP) _pongsReceived++;
    }
}

bool Probe::isConfirmed(const Ticket& ticket) const {
    return !isLost(ticket) && ticket.ping > 0 && _pongsReceived >= ticket.ping;
}

bool Probe::isLost(const Ticket& ticket) const {
    return ticket.connection != _connection || _outbound.isBroken() || _inbound.isBroken();
}

}  // namespace MqttDeliveryProbe
