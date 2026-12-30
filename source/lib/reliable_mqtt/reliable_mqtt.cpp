// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include "reliable_mqtt.h"

#include <cstdlib>
#include <cstring>

static constexpr uint16_t RESEND_AFTER_SECONDS = 30; // On the same connection
static constexpr int MAX_READS_PER_PUMP = 8;         // Of 1440 bytes at most
static constexpr int SETTLE_MAX_LOOPS = 10;          // The library needs 3 to close a session
static constexpr uint8_t DISCONNECT_PACKET[] = {0xE0, 0x00};

typedef std::lock_guard<std::recursive_mutex> Lock;

static uint8_t* allocate(size_t size) {
#ifdef ARDUINO_ARCH_ESP32
    return static_cast<uint8_t*>(ps_malloc(size));
#else
    return static_cast<uint8_t*>(malloc(size));
#endif
}

ReliableMqtt::ReliableMqtt(espMqttClientInternals::Transport& transport) : _gate(transport), _client(_gate) {
    _client.setTimeout(RESEND_AFTER_SECONDS);
    _client.onDisconnect([this](espMqttClientTypes::DisconnectReason reason) { _onDown(reason); });
    _client.onPublish([this](uint16_t packetId) {
        if (_inFlight.active && _inFlight.packetId == packetId) _finish(true);
    });
    _client.onMessage([this](const espMqttClientTypes::MessageProperties&, const char* topic, const uint8_t* data,
                             size_t length, size_t index, size_t total) { _onMessage(topic, data, length, index, total); });
}

void ReliableMqtt::begin(const char* host, uint16_t port, const char* clientId, uint16_t keepAliveSeconds,
                         const char* username, const char* password) {
    Lock lock(_mutex);
    _client.setServer(host, port).setClientId(clientId).setKeepAlive(keepAliveSeconds).setCredentials(username, password);
}

// Session
// =======

bool ReliableMqtt::connect() {
    Lock lock(_mutex);
    _settle();
    _gate.linkUp = false;
    _gate.writeFailed = false;
    _gate.paused = false;
    _state = CONNECT_FAILED;
    if (!_client.connect()) return false;

    _client.loop(); // The TCP and TLS connect, blocking
    if (!_gate.linkUp) {
        _settle();
        return false;
    }

    _state = CONNECTION_LOST; // Replaced by _onDown() if the broker refuses
    uint32_t start = millis();
    while (!_client.connected() && !_client.disconnected()) {
        if (static_cast<uint32_t>(millis()) - start > _limits.connackTimeoutMs) {
            _settle();
            _state = CONNECTION_TIMEOUT;
            return false;
        }
        _client.loop();
    }
    if (!_client.connected()) return false;

    _state = CONNECTED;
    _inFlight.onlineSinceMs = millis();
    return true;
}

void ReliableMqtt::disconnect() {
    Lock lock(_mutex);
    // Written here: the library's own disconnect waits for every PUBACK first
    if (online() && !_gate.writeFailed) _gate.write(DISCONNECT_PACKET, sizeof(DISCONNECT_PACKET));
    _settle();
    _state = DISCONNECTED;
}

void ReliableMqtt::reset() {
    Lock lock(_mutex);
    disconnect();
    _client.clearQueue(true);
    _inFlight = InFlight();
    discardInbound();
}

bool ReliableMqtt::online() {
    Lock lock(_mutex);
    return _client.connected() && _gate.connected();
}

int32_t ReliableMqtt::state() {
    Lock lock(_mutex);
    return _state == CONNECTED && !online() ? CONNECTION_LOST : _state;
}

bool ReliableMqtt::pump() {
    Lock lock(_mutex);
    for (int reads = 0; reads < MAX_READS_PER_PUMP; reads++) {
        _gate.paused = _inboxCount >= _limits.inboxPauseAt;
        _gate.received = false;
        _client.loop();
        if (!_gate.received) break;
    }

    if (_inFlight.active && _client.connected() &&
        static_cast<uint32_t>(millis()) - _inFlight.onlineSinceMs > _limits.ackTimeoutMs) {
        _inFlight.afterDrop = AfterDrop::Fail;
        _settle(); // The library cannot drop a packet it may be halfway through while connected
    }
    if (online()) return true;
    _settle(); // Here, so that the outcome of a lost publish is known at once
    return false;
}

// Closes whatever is open and brings the library back to its disconnected state
void ReliableMqtt::_settle() {
    if (!_client.disconnected()) _client.disconnect(true);
    for (int i = 0; i < SETTLE_MAX_LOOPS && !_client.disconnected(); i++) _client.loop();
}

void ReliableMqtt::_onDown(espMqttClientTypes::DisconnectReason reason) {
    using Reason = espMqttClientTypes::DisconnectReason;
    free(_assembling);
    _assembling = nullptr;

    bool wasConnected = _state == CONNECTED;
    bool refused = reason >= Reason::MQTT_UNACCEPTABLE_PROTOCOL_VERSION && reason <= Reason::MQTT_NOT_AUTHORIZED;
    if (wasConnected) _state = CONNECTION_LOST;
    else if (refused) _state = static_cast<int32_t>(reason);

    if (!_inFlight.active) return;
    if (wasConnected) _inFlight.lostSessions++;
    if (_inFlight.afterDrop == AfterDrop::Fail || _inFlight.lostSessions >= _limits.maxLostSessions) {
        _client.clearQueue(true);
        _finish(false);
    }
}

bool ReliableMqtt::subscribe(const char* topic, uint8_t qos) {
    Lock lock(_mutex);
    return _client.subscribe(topic, qos) != 0;
}

bool ReliableMqtt::unsubscribe(const char* topic) {
    Lock lock(_mutex);
    return _client.unsubscribe(topic) != 0;
}

// Publishing
// ==========

// Always whole: given a callback instead, espMqttClient 1.7.3 sends the payload in pieces, through a
// buffer one byte too short once the packet reaches 16 KB.
bool ReliableMqtt::publish(const char* topic, const uint8_t* payload, size_t length, bool retain) {
    Lock lock(_mutex);
    if (payload == nullptr || length == 0 || !online()) return false;
    if (_client.publish(topic, 0, retain, payload, length) == 0) return false;
    size_t before = _gate.bytesWritten;
    pump();
    return !_gate.writeFailed && _gate.bytesWritten - before > length; // Nothing is written if the link drops just before
}

bool ReliableMqtt::publishReliable(const char* topic, const uint8_t* payload, size_t length, AfterDrop afterDrop) {
    Lock lock(_mutex);
    if (payload == nullptr || length == 0 || _inFlight.active || _inFlight.done) return false;
    uint16_t packetId = _client.publish(topic, 1, false, payload, length);
    if (packetId == 0) return false;

    _inFlight = InFlight();
    _inFlight.active = true;
    _inFlight.afterDrop = afterDrop;
    _inFlight.packetId = packetId;
    _inFlight.onlineSinceMs = millis();
    return true;
}

bool ReliableMqtt::readyForReliable() {
    Lock lock(_mutex);
    return !_inFlight.active && !_inFlight.done && online();
}

void ReliableMqtt::_finish(bool delivered) {
    _inFlight.active = false;
    _inFlight.done = true;
    _inFlight.delivered = delivered;
}

bool ReliableMqtt::takeOutcome(bool* delivered) {
    Lock lock(_mutex);
    if (!_inFlight.done) return false;
    _inFlight.done = false;
    *delivered = _inFlight.delivered;
    return true;
}

// Inbound
// =======

void ReliableMqtt::_onMessage(const char* topic, const uint8_t* data, size_t length, size_t index, size_t total) {
    bool last = index + length == total;
    if (index == 0) {
        free(_assembling);
        _assembling = nullptr;
        if (last && _onFastInbound && _onFastInbound(topic, data, length)) return;

        size_t topicSize = strlen(topic) + 1;
        size_t header = sizeof(Inbound) + topicSize;
        uint8_t* memory = total <= _limits.maxInboundBytes ? allocate(header + total + 1) : nullptr;
        bool skipped = memory == nullptr;
        if (skipped) memory = allocate(header);
        _assembling = reinterpret_cast<Inbound*>(memory);
        if (_assembling == nullptr) return;
        *_assembling = {nullptr, total, topicSize, skipped};
        memcpy(_assembling->topic(), topic, topicSize);
        if (!skipped) _assembling->payload()[total] = 0;
    }
    if (_assembling == nullptr) return;
    if (!_assembling->skipped) memcpy(_assembling->payload() + index, data, length);
    if (!last) return;

    Inbound* message = _assembling;
    _assembling = nullptr;
    if (index > 0 && !message->skipped && _onFastInbound &&
        _onFastInbound(message->topic(), message->payload(), message->length)) {
        free(message);
        return;
    }
    if (_inboxTail) _inboxTail->next = message;
    else _inboxHead = message;
    _inboxTail = message;
    _inboxCount++;
}

bool ReliableMqtt::dispatchInbound(InboundHandler handler) {
    Inbound* message;
    {
        Lock lock(_mutex); // Not held during the handler
        message = _inboxHead;
        if (message == nullptr) return false;
        _inboxHead = message->next;
        if (_inboxHead == nullptr) _inboxTail = nullptr;
        _inboxCount--;
    }
    if (handler) handler(message->topic(), message->skipped ? nullptr : message->payload(), message->length);
    free(message);
    return true;
}

void ReliableMqtt::discardInbound() {
    while (dispatchInbound(nullptr)) {}
}
