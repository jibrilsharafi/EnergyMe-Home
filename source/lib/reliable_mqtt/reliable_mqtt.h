// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

#include <MqttClientSetup.h>

// Session with an MQTT broker on top of espMqttClient, which keeps a QoS 1 publish until its
// PUBACK and sends it again after a reconnect. What this adds:
//  - One QoS 1 publish in flight at a time. The library only matches a PUBACK with its oldest
//    publish, and AWS IoT does not guarantee their order.
//  - An outcome for every QoS 1 publish, including giving up: a message the broker answers by
//    closing the connection would otherwise be resent forever and keep the device offline.
//  - Whole inbound messages, handed over one at a time: the library splits them at its read buffer
//    and reads many per loop, while commands and shadow deltas have a single slot each.
// One task owns the session: pump(), the inbox and the QoS 1 publishes are its own. Any other task may
// only call online(), state() and publish(), which wait for a connect() or pump() in progress.
class ReliableMqtt {
public:
    enum State : int32_t { // Same values as PubSubClient, already known from the logs
        CONNECTION_TIMEOUT = -4,
        CONNECTION_LOST = -3,
        CONNECT_FAILED = -2,
        DISCONNECTED = -1,
        CONNECTED = 0,
        // 1 to 5: CONNACK return code
        BAD_CREDENTIALS = 4,
        UNAUTHORIZED = 5
    };

    struct Limits {
        uint32_t connackTimeoutMs = 15 * 1000;
        uint32_t ackTimeoutMs = 120 * 1000; // Online without a PUBACK, resends included, before giving up
        uint32_t maxLostSessions = 10;      // Sessions lost with the same publish in flight before giving up
        size_t maxInboundBytes = 32 * 1024;
        size_t inboxPauseAt = 8;            // Messages waiting before the socket is left unread
    };

    enum class AfterDrop : uint8_t {
        Resend, // The only copy is in RAM
        Fail    // The caller has a durable copy and will offer it again
    };

    // `payload` is followed by a NUL. Null if the message was too large or there was no memory for it
    typedef void (*InboundHandler)(const char* topic, const uint8_t* payload, size_t length);
    typedef bool (*FastInboundHandler)(const char* topic, const uint8_t* payload, size_t length);

    explicit ReliableMqtt(espMqttClientInternals::Transport& transport);
    ReliableMqtt(const ReliableMqtt&) = delete;
    ReliableMqtt& operator=(const ReliableMqtt&) = delete;

    // The strings are not copied: they must last until connect() returns. Null credentials for none
    void begin(const char* host, uint16_t port, const char* clientId, uint16_t keepAliveSeconds,
               const char* username = nullptr, const char* password = nullptr);
    void setLimits(const Limits& limits) { _limits = limits; }
    // Offered every complete message as it arrives; one it takes never reaches the inbox
    void onFastInbound(FastInboundHandler handler) { _onFastInbound = handler; }

    bool connect();    // Blocks until the CONNACK
    void disconnect(); // An unconfirmed AfterDrop::Resend publish survives it
    bool online();
    int32_t state();
    bool pump();       // Sends, receives, keeps alive. False once the session is gone
    void reset();      // disconnect(), and forgets the unconfirmed publish and the inbox

    bool subscribe(const char* topic, uint8_t qos);
    bool unsubscribe(const char* topic);

    // Both copy the payload, which cannot be empty.
    bool publish(const char* topic, const uint8_t* payload, size_t length, bool retain = false); // QoS 0, false if not written
    // QoS 1, sent by the next pump(). True once accepted: takeOutcome() then gives its outcome, once
    bool publishReliable(const char* topic, const uint8_t* payload, size_t length, AfterDrop afterDrop);
    bool readyForReliable();
    bool isInFlight() const { return _inFlight.active; }
    bool takeOutcome(bool* delivered); // Polled, so it never nests in a publish on a small stack

    bool hasInbound() const { return _inboxHead != nullptr; }
    bool dispatchInbound(InboundHandler handler); // One message; false if there was none
    void discardInbound();

private:
    class Gate : public espMqttClientInternals::Transport {
    public:
        explicit Gate(espMqttClientInternals::Transport& inner) : _inner(inner) {}
        bool connect(IPAddress ip, uint16_t port) override { return linkUp = _inner.connect(ip, port); }
        bool connect(const char* host, uint16_t port) override { return linkUp = _inner.connect(host, port); }
        size_t write(const uint8_t* buffer, size_t size) override {
            size_t written = _inner.write(buffer, size);
            writeFailed = written == 0 && size > 0; // Plain TCP can recover from a stall in the same session
            bytesWritten += written;
            return written;
        }
        int read(uint8_t* buffer, size_t size) override {
            int count = paused ? 0 : _inner.read(buffer, size);
            if (count > 0) received = true;
            return count;
        }
        void stop() override { _inner.stop(); }
        bool connected() override { return _inner.connected(); }
        bool disconnected() override { return _inner.disconnected(); }

        bool linkUp = false;
        bool writeFailed = false;
        size_t bytesWritten = 0;
        bool received = false;
        bool paused = false;

    private:
        espMqttClientInternals::Transport& _inner;
    };

    class Client : public MqttClientSetup<Client> {
    public:
        explicit Client(espMqttClientInternals::Transport& transport)
            : MqttClientSetup(espMqttClientTypes::UseInternalTask::NO) { _transport = &transport; }
    };

    struct Inbound {
        Inbound* next;
        size_t length;
        size_t topicSize; // With the terminator; the topic and then the payload follow the struct
        bool skipped;     // Only the topic is here
        char* topic() { return reinterpret_cast<char*>(this + 1); }
        uint8_t* payload() { return reinterpret_cast<uint8_t*>(this + 1) + topicSize; }
    };

    struct InFlight {
        bool active = false;
        bool done = false; // Outcome not taken yet
        bool delivered = false;
        AfterDrop afterDrop = AfterDrop::Resend;
        uint16_t packetId = 0;
        uint32_t onlineSinceMs = 0;
        uint32_t lostSessions = 0;
    };

    void _settle();
    void _finish(bool delivered);
    void _onDown(espMqttClientTypes::DisconnectReason reason);
    void _onMessage(const char* topic, const uint8_t* data, size_t length, size_t index, size_t total);

    std::recursive_mutex _mutex;
    Gate _gate;
    Client _client;
    Limits _limits;
    FastInboundHandler _onFastInbound = nullptr;
    int32_t _state = DISCONNECTED;
    InFlight _inFlight;
    Inbound* _assembling = nullptr;
    Inbound* _inboxHead = nullptr;
    Inbound* _inboxTail = nullptr;
    size_t _inboxCount = 0;
};
