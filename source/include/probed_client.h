// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025 Jibril Sharafi

#pragma once

#include <Arduino.h>
#include <Client.h>

#include "mqtt_delivery_probe.h"

// Pass-through Client between PubSubClient and the TLS client that feeds every
// byte actually written and read to a MqttDeliveryProbe, so a QoS 0 publish can
// be confirmed by a later PINGRESP. Single task: PubSubClient and the probe
// users all run in the MQTT task.
class ProbedClient : public Client {
public:
    explicit ProbedClient(Client& inner) : _inner(inner) {}

    int connect(IPAddress ip, uint16_t port) override {
        _probe.onConnectionReset();
        return _inner.connect(ip, port);
    }

    int connect(const char* host, uint16_t port) override {
        _probe.onConnectionReset();
        return _inner.connect(host, port);
    }

    size_t write(uint8_t byte) override { return write(&byte, 1); }

    size_t write(const uint8_t* buffer, size_t size) override {
        size_t written = _inner.write(buffer, size);
        if (written > size) written = size;
        _probe.onOutbound(buffer, written);
        _bytesWritten += written;
        return written;
    }

    // PubSubClient::connect() spins on this for up to 15 s waiting for the CONNACK, without ever
    // yielding: a broker that takes over 5 s, or hangs up without answering, starved the idle
    // task and tripped the task watchdog
    int available() override {
        int count = _inner.available();
        if (count <= 0) delay(1);
        return count;
    }

    int read() override {
        int value = _inner.read();
        if (value >= 0) {
            uint8_t byte = (uint8_t)value;
            _probe.onInbound(&byte, 1);
        }
        return value;
    }

    int read(uint8_t* buffer, size_t size) override {
        int count = _inner.read(buffer, size);
        if (count > 0) _probe.onInbound(buffer, (size_t)count);
        return count;
    }

    int peek() override { return _inner.peek(); }
    void flush() override { _inner.flush(); }

    void stop() override {
        _inner.stop();
        _probe.onConnectionReset();
    }

    uint8_t connected() override { return _inner.connected(); }
    operator bool() override { return (bool)_inner; }

    // Writes a PINGREQ; `ticket` is confirmed once the broker has read every byte sent before it
    bool sendProbe(MqttDeliveryProbe::Ticket& ticket) {
        static const uint8_t PINGREQ[] = {MqttDeliveryProbe::PACKET_PINGREQ << 4, 0x00};
        uint32_t pingsBefore = _probe.ticketForLastPing().ping;
        if (write(PINGREQ, sizeof(PINGREQ)) != sizeof(PINGREQ)) return false;
        ticket = _probe.ticketForLastPing();
        return ticket.ping != pingsBefore; // Unchanged: the bytes landed inside a partly written packet
    }

    bool isConfirmed(const MqttDeliveryProbe::Ticket& ticket) const { return _probe.isConfirmed(ticket); }
    bool isLost(const MqttDeliveryProbe::Ticket& ticket) const { return _probe.isLost(ticket); }

    // Bytes the inner client accepted, to catch a short write inside a streamed publish
    uint64_t bytesWritten() const { return _bytesWritten; }

private:
    Client& _inner;
    MqttDeliveryProbe::Probe _probe;
    uint64_t _bytesWritten = 0;
};
