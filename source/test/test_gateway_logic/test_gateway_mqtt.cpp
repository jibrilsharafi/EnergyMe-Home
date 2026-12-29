// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi
//
// Host unit tests for the gateway mqtt framing and its write grants.

#include <unity.h>

#include <cstring>
#include <string>

#include "gateway_mqtt.h"
#include "gateway_policy.h"

using namespace GatewayLogic;

static void test_mqtt_topic(void) {
    TEST_ASSERT_TRUE(isValidMqttTopic("a"));
    TEST_ASSERT_TRUE(isValidMqttTopic("zigbee2mqtt/caff\xc3\xa8 lamp/set"));
    TEST_ASSERT_TRUE(isValidMqttTopic(std::string(MQTT_TOPIC_MAX, 'a').c_str()));
    TEST_ASSERT_FALSE(isValidMqttTopic(std::string(MQTT_TOPIC_MAX + 1, 'a').c_str()));
    TEST_ASSERT_FALSE(isValidMqttTopic(nullptr));
    TEST_ASSERT_FALSE(isValidMqttTopic(""));
    TEST_ASSERT_FALSE(isValidMqttTopic("a/+/b"));
    TEST_ASSERT_FALSE(isValidMqttTopic("a/#"));
    TEST_ASSERT_FALSE(isValidMqttTopic("$SYS/x"));
    TEST_ASSERT_FALSE(isValidMqttTopic("a\nb"));
    TEST_ASSERT_FALSE(isValidMqttTopic("a\xff"));
    TEST_ASSERT_FALSE(isValidMqttTopic("a\xc2\x85" "b")); // U+0085, a control character
}

static void test_mqtt_client_id(void) {
    TEST_ASSERT_TRUE(isValidMqttClientId("emgw-907069875394"));
    TEST_ASSERT_TRUE(isValidMqttClientId("12345678901234567890123"));
    TEST_ASSERT_FALSE(isValidMqttClientId("123456789012345678901234"));
    TEST_ASSERT_FALSE(isValidMqttClientId(""));
    TEST_ASSERT_FALSE(isValidMqttClientId("a b"));
    TEST_ASSERT_FALSE(isValidMqttClientId(nullptr));
}

static void test_mqtt_connect(void) {
    uint8_t out[MQTT_CONNECT_MAX];
    const uint8_t anonymous[] = {0x10, 14, 0, 4, 'M', 'Q', 'T', 'T', 4, 0x02, 0, 20, 0, 2, 'i', 'd'};
    TEST_ASSERT_EQUAL_size_t(sizeof(anonymous), buildMqttConnect("id", nullptr, nullptr, 0, 20, out, sizeof(out)));
    TEST_ASSERT_EQUAL_MEMORY(anonymous, out, sizeof(anonymous));

    const uint8_t password[] = {'p', 0, 'q'};
    const uint8_t full[] = {0x10, 22, 0, 4, 'M', 'Q', 'T', 'T', 4, 0xC2, 0, 20, 0, 2, 'i', 'd', 0, 1, 'u', 0, 3, 'p', 0, 'q'};
    TEST_ASSERT_EQUAL_size_t(sizeof(full), buildMqttConnect("id", "u", password, 3, 20, out, sizeof(out)));
    TEST_ASSERT_EQUAL_MEMORY(full, out, sizeof(full));

    TEST_ASSERT_EQUAL_size_t(0, buildMqttConnect("id", nullptr, password, 3, 20, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(0, buildMqttConnect("id", "u", password, 3, 20, out, sizeof(full) - 1));
    std::string longest(MQTT_CREDENTIAL_MAX, 'x'), client(MQTT_CLIENT_ID_MAX, 'c');
    size_t length = buildMqttConnect(client.c_str(), longest.c_str(), (const uint8_t *)longest.data(), longest.size(), 20, out, sizeof(out));
    TEST_ASSERT_GREATER_THAN(0, length);
    TEST_ASSERT_EQUAL_size_t(0, buildMqttConnect("id", (longest + "x").c_str(), nullptr, 0, 20, out, sizeof(out)));
}

static void test_mqtt_publish(void) {
    static uint8_t out[MQTT_PUBLISH_MAX];
    const uint8_t payload[] = {'o', 'n'};
    const uint8_t qos0[] = {0x30, 7, 0, 3, 'a', '/', 'b', 'o', 'n'};
    TEST_ASSERT_EQUAL_size_t(sizeof(qos0), buildMqttPublish("a/b", payload, 2, 0, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_MEMORY(qos0, out, sizeof(qos0));
    const uint8_t qos1Retain[] = {0x33, 9, 0, 3, 'a', '/', 'b', 0, 1, 'o', 'n'};
    TEST_ASSERT_EQUAL_size_t(sizeof(qos1Retain), buildMqttPublish("a/b", payload, 2, 1, true, out, sizeof(out)));
    TEST_ASSERT_EQUAL_MEMORY(qos1Retain, out, sizeof(qos1Retain));
    TEST_ASSERT_EQUAL_size_t(7, buildMqttPublish("a/b", nullptr, 0, 0, true, out, sizeof(out))); // clears a retained message

    // Two-byte remaining length from 128 on.
    static uint8_t big[MQTT_PAYLOAD_MAX + 1];
    TEST_ASSERT_EQUAL_size_t(2 + 127, buildMqttPublish("a/b", big, 122, 0, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(3 + 128, buildMqttPublish("a/b", big, 123, 0, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_HEX8(0x80, out[1]);
    TEST_ASSERT_EQUAL_HEX8(0x01, out[2]);
    std::string topic(MQTT_TOPIC_MAX, 't');
    TEST_ASSERT_GREATER_THAN(0, buildMqttPublish(topic.c_str(), big, MQTT_PAYLOAD_MAX, 1, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(0, buildMqttPublish("a/b", big, MQTT_PAYLOAD_MAX + 1, 0, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(0, buildMqttPublish("a/b", payload, 2, 2, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(0, buildMqttPublish("a/+", payload, 2, 0, false, out, sizeof(out)));
    TEST_ASSERT_EQUAL_size_t(0, buildMqttPublish("a/b", payload, 2, 0, false, out, 8));
}

static void test_mqtt_replies(void) {
    uint8_t code = 99;
    const uint8_t accepted[] = {0x20, 2, 0, 0}, refused[] = {0x20, 2, 0, 5}, puback[] = {0x40, 2, 0, 1}, other[] = {0x40, 2, 0, 2};
    TEST_ASSERT_TRUE(parseMqttConnack(accepted, &code));
    TEST_ASSERT_EQUAL_UINT8(0, code);
    TEST_ASSERT_TRUE(parseMqttConnack(refused, &code));
    TEST_ASSERT_EQUAL_STRING("not authorized", mqttConnackText(code));
    TEST_ASSERT_FALSE(parseMqttConnack(puback, &code));
    TEST_ASSERT_FALSE(parseMqttConnack((const uint8_t *)"HTTP", &code));
    TEST_ASSERT_TRUE(isMqttPuback(puback));
    TEST_ASSERT_FALSE(isMqttPuback(other));
    TEST_ASSERT_FALSE(isMqttPuback(accepted));
}

static const char *grant(GrantEntry *out, const char *allow) {
    GrantInput input = {"192.168.1.5", 1883, "mqtt", nullptr, nullptr, &allow, 1};
    return validateGrant(input, out);
}

static bool admitted(const GrantEntry &entry, const char *topic, uint16_t port = 1883) {
    PolicyRequest request = {};
    request.module = Module::MQTT;
    const uint8_t ip[4] = {192, 168, 1, 5};
    memcpy(request.ip, ip, 4);
    request.port = port;
    request.access = Access::READ;
    request.declaredRead = true;
    request.topic = topic;
    TEST_ASSERT_TRUE(classify(request) == Verdict::WRITE); // whatever the caller declares
    int index = -1;
    return matchWriteGrant(request, &entry, 1, &index) == GrantMatch::ALLOWED;
}

static void test_mqtt_grants(void) {
    GrantEntry e;
    TEST_ASSERT_NULL(grant(&e, "home/lamp/set"));
    TEST_ASSERT_TRUE(admitted(e, "home/lamp/set"));
    TEST_ASSERT_FALSE(admitted(e, "home/lamp/set2"));
    TEST_ASSERT_FALSE(admitted(e, "home/lamp"));
    TEST_ASSERT_FALSE(admitted(e, "home/lamp/set", 1884));
    TEST_ASSERT_FALSE(admitted(e, nullptr));

    TEST_ASSERT_NULL(grant(&e, "home/*"));
    TEST_ASSERT_TRUE(admitted(e, "home/lamp/set"));
    TEST_ASSERT_FALSE(admitted(e, "homes/lamp"));

    uint8_t blob[GRANT_BLOB_MAX_BYTES];
    size_t length = serializeGrants(&e, 1, blob, sizeof(blob)), count = 0;
    GrantEntry back;
    TEST_ASSERT_TRUE(deserializeGrants(blob, length, &back, 1, &count));
    TEST_ASSERT_TRUE(admitted(back, "home/lamp/set"));

    TEST_ASSERT_NULL(grant(&e, "*"));
    TEST_ASSERT_TRUE(admitted(e, "anything"));

    TEST_ASSERT_NOT_NULL(grant(&e, "home/+/set"));
    TEST_ASSERT_NOT_NULL(grant(&e, "home/#"));
    TEST_ASSERT_NOT_NULL(grant(&e, "home/*/set"));
    TEST_ASSERT_NOT_NULL(grant(&e, "$SYS/*"));
    TEST_ASSERT_NOT_NULL(grant(&e, ""));
}

void run_gateway_mqtt_tests(void) {
    RUN_TEST(test_mqtt_topic);
    RUN_TEST(test_mqtt_client_id);
    RUN_TEST(test_mqtt_connect);
    RUN_TEST(test_mqtt_publish);
    RUN_TEST(test_mqtt_replies);
    RUN_TEST(test_mqtt_grants);
}
