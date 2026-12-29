// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi

#pragma once

#include <cstddef>
#include <cstdint>

// Pure MQTT 3.1.1 framing for the gateway `mqtt` module: one CONNECT and one
// PUBLISH to a LAN broker, and the two replies it can wait for. The meter's own
// MQTT clients (cloud and custom broker) do not use it.

namespace GatewayLogic {

inline constexpr size_t MQTT_TOPIC_MAX = 128;
inline constexpr size_t MQTT_CLIENT_ID_MAX = 23; // what every 3.1.1 broker must accept
inline constexpr size_t MQTT_CREDENTIAL_MAX = 128;
inline constexpr size_t MQTT_PAYLOAD_MAX = 4096;
inline constexpr uint16_t MQTT_PACKET_ID = 1; // one publish per connection
inline constexpr size_t MQTT_REPLY_BYTES = 4; // CONNACK and PUBACK
inline constexpr uint8_t MQTT_DISCONNECT[] = {0xE0, 0x00};
// Fixed header (5), protocol name to keep alive (10), three length-prefixed strings.
inline constexpr size_t MQTT_CONNECT_MAX = 15 + (2 + MQTT_CLIENT_ID_MAX) + 2 * (2 + MQTT_CREDENTIAL_MAX);
// Fixed header (5), topic, packet id, payload.
inline constexpr size_t MQTT_PUBLISH_MAX = 5 + 2 + MQTT_TOPIC_MAX + 2 + MQTT_PAYLOAD_MAX;

// 1-128 bytes of UTF-8 text without control characters, wildcards (+ #) or a
// leading `$` (broker-internal topics).
bool isValidMqttTopic(const char *topic);
bool isValidMqttClientId(const char *clientId); // 1-23 of [0-9a-zA-Z_-]

// Return the packet length, or 0 when an argument is invalid or `cap` too small.
// Clean session. `username` may be null; `password` needs a username.
size_t buildMqttConnect(const char *clientId, const char *username, const uint8_t *password, size_t passwordLength, uint16_t keepAliveS,
                        uint8_t *out, size_t cap);
size_t buildMqttPublish(const char *topic, const uint8_t *payload, size_t length, uint8_t qos, bool retain, uint8_t *out, size_t cap);

// `reply` holds MQTT_REPLY_BYTES. False when it is not a CONNACK.
bool parseMqttConnack(const uint8_t *reply, uint8_t *returnCode);
const char *mqttConnackText(uint8_t returnCode);
bool isMqttPuback(const uint8_t *reply); // for MQTT_PACKET_ID

} // namespace GatewayLogic
