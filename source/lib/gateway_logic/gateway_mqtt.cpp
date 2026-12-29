// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#include "gateway_mqtt.h"

#include <cstring>

#include "gateway_logic.h"

namespace GatewayLogic {

namespace {

// Appends to a fixed buffer; `ok` turns false on overflow and stays so.
struct Writer {
    uint8_t *out;
    size_t cap;
    size_t used = 0;
    bool ok = true;

    void bytes(const void *data, size_t length) {
        if (!ok || length > cap - used) {
            ok = false;
            return;
        }
        if (length > 0) memcpy(out + used, data, length);
        used += length;
    }
    void u8(uint8_t value) { bytes(&value, 1); }
    void u16(uint16_t value) {
        u8(static_cast<uint8_t>(value >> 8));
        u8(static_cast<uint8_t>(value & 0xFF));
    }
    void field(const void *data, size_t length) {
        u16(static_cast<uint16_t>(length));
        bytes(data, length);
    }
    void remainingLength(size_t value) {
        do {
            uint8_t digit = static_cast<uint8_t>(value % 128);
            value /= 128;
            u8(value > 0 ? static_cast<uint8_t>(digit | 0x80) : digit);
        } while (value > 0);
    }
    size_t length() const { return ok ? used : 0; }
};

} // namespace

bool isValidMqttTopic(const char *topic) {
    if (topic == nullptr || topic[0] == '$') return false;
    size_t length = strlen(topic), textLength = 0;
    if (length == 0 || length > MQTT_TOPIC_MAX) return false;
    for (const char *p = topic; *p; p++) {
        uint8_t c = static_cast<uint8_t>(*p);
        if (c < 0x20 || c == 0x7F || c == '+' || c == '#') return false;
        if (c == 0xC2 && static_cast<uint8_t>(p[1]) < 0xA0) return false; // U+0080..U+009F, controls too
    }
    return utf8TextLength(reinterpret_cast<const uint8_t *>(topic), length, false, &textLength);
}

bool isValidMqttClientId(const char *clientId) {
    if (clientId == nullptr) return false;
    size_t length = strlen(clientId);
    if (length == 0 || length > MQTT_CLIENT_ID_MAX) return false;
    for (const char *p = clientId; *p; p++) {
        bool valid = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || *p == '_' || *p == '-';
        if (!valid) return false;
    }
    return true;
}

size_t buildMqttConnect(const char *clientId, const char *username, const uint8_t *password, size_t passwordLength, uint16_t keepAliveS,
                        uint8_t *out, size_t cap) {
    if (!isValidMqttClientId(clientId) || out == nullptr || (password != nullptr && username == nullptr)) return 0;
    size_t clientLength = strlen(clientId);
    size_t userLength = username != nullptr ? strlen(username) : 0;
    if (userLength > MQTT_CREDENTIAL_MAX || passwordLength > MQTT_CREDENTIAL_MAX) return 0;

    size_t remaining = 10 + 2 + clientLength;
    uint8_t flags = 0x02; // clean session
    if (username != nullptr) {
        flags |= 0x80;
        remaining += 2 + userLength;
    }
    if (password != nullptr) {
        flags |= 0x40;
        remaining += 2 + passwordLength;
    }
    Writer w{out, cap};
    w.u8(0x10);
    w.remainingLength(remaining);
    w.field("MQTT", 4);
    w.u8(4); // 3.1.1
    w.u8(flags);
    w.u16(keepAliveS);
    w.field(clientId, clientLength);
    if (username != nullptr) w.field(username, userLength);
    if (password != nullptr) w.field(password, passwordLength);
    return w.length();
}

size_t buildMqttPublish(const char *topic, const uint8_t *payload, size_t length, uint8_t qos, bool retain, uint8_t *out, size_t cap) {
    if (!isValidMqttTopic(topic) || out == nullptr || qos > 1 || length > MQTT_PAYLOAD_MAX || (length > 0 && payload == nullptr)) return 0;
    size_t topicLength = strlen(topic);
    Writer w{out, cap};
    w.u8(static_cast<uint8_t>(0x30 | (qos << 1) | (retain ? 1 : 0)));
    w.remainingLength(2 + topicLength + (qos > 0 ? 2 : 0) + length);
    w.field(topic, topicLength);
    if (qos > 0) w.u16(MQTT_PACKET_ID);
    w.bytes(payload, length);
    return w.length();
}

bool parseMqttConnack(const uint8_t *reply, uint8_t *returnCode) {
    if (reply[0] != 0x20 || reply[1] != 2) return false;
    *returnCode = reply[3];
    return true;
}

const char *mqttConnackText(uint8_t returnCode) {
    switch (returnCode) {
        case 1: return "protocol version not supported";
        case 2: return "client id rejected";
        case 3: return "server unavailable";
        case 4: return "bad user name or password";
        case 5: return "not authorized";
        default: return "unknown code";
    }
}

bool isMqttPuback(const uint8_t *reply) {
    return reply[0] == 0x40 && reply[1] == 2 && reply[2] == (MQTT_PACKET_ID >> 8) && reply[3] == (MQTT_PACKET_ID & 0xFF);
}

} // namespace GatewayLogic
