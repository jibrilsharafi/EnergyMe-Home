// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Jibril Sharafi
//
// Host unit tests for ReliableMqtt, against a fake broker behind the transport. Run with:
//   pio test -e native          (from WSL - Windows native toolchain is unreliable)

#include <unity.h>

#include <deque>
#include <string>
#include <thread>
#include <vector>

#include "reliable_mqtt.h"

struct Publish {
    std::string topic;
    std::string payload;
    uint8_t qos;
    bool dup;
    uint16_t id;
};

// Speaks just enough MQTT for the client: frames what it gets, answers when told to
class FakeBroker : public espMqttClientInternals::Transport {
public:
    virtual ~FakeBroker() = default;

    bool acceptTcp = true;
    int connackCode = 0; // -1: never answers
    bool ack = true;
    size_t acceptBytes = SIZE_MAX; // Then the connection dies
    size_t maxWrite = SIZE_MAX;
    bool stalled = false; // Takes nothing, but the connection stays up
    int dropAfterChecks = 0; // The connection is found closed at the n-th look
    int cleanDisconnects = 0;
    std::string connectPayload; // Client ID, username and password, each after its two length bytes
    std::vector<Publish> publishes;
    std::deque<uint8_t> toClient;

    bool connect(IPAddress, uint16_t) override { return open(); }
    bool connect(const char*, uint16_t) override { return open(); }
    size_t write(const uint8_t* data, size_t size) override {
        if (!_up || stalled) return 0;
        size = std::min({size, maxWrite, acceptBytes});
        if (acceptBytes != SIZE_MAX) acceptBytes -= size;
        if (size == 0) {
            drop();
            return 0;
        }
        _received.insert(_received.end(), data, data + size);
        while (parse()) {}
        return size;
    }
    int read(uint8_t* data, size_t size) override {
        size_t count = std::min(size, toClient.size());
        for (size_t i = 0; i < count; i++) {
            data[i] = toClient.front();
            toClient.pop_front();
        }
        return (int)count;
    }
    void stop() override { drop(); }
    bool connected() override {
        if (dropAfterChecks > 0 && --dropAfterChecks == 0) drop();
        return _up;
    }
    bool disconnected() override { return !_up; }

    void drop() {
        _up = false;
        _received.clear();
        toClient.clear();
    }
    void puback(uint16_t id) { reply({0x40, 0x02, (uint8_t)(id >> 8), (uint8_t)id}); }
    void message(const std::string& topic, const std::string& payload) {
        size_t remaining = 2 + topic.size() + payload.size();
        std::vector<uint8_t> packet = {0x30};
        do {
            uint8_t byte = remaining % 128;
            remaining /= 128;
            packet.push_back(remaining > 0 ? byte | 0x80 : byte);
        } while (remaining > 0);
        packet.push_back(topic.size() >> 8);
        packet.push_back(topic.size() & 0xFF);
        packet.insert(packet.end(), topic.begin(), topic.end());
        packet.insert(packet.end(), payload.begin(), payload.end());
        reply(packet);
    }

private:
    bool _up = false;
    std::vector<uint8_t> _received;

    void reply(const std::vector<uint8_t>& bytes) { toClient.insert(toClient.end(), bytes.begin(), bytes.end()); }
    bool open() {
        drop();
        return _up = acceptTcp;
    }
    bool parse() {
        size_t pos = 1, remaining = 0;
        for (int shift = 0;; shift += 7) {
            if (pos >= _received.size()) return false;
            uint8_t byte = _received[pos++];
            remaining |= (size_t)(byte & 0x7F) << shift;
            if (!(byte & 0x80)) break;
        }
        if (_received.size() < pos + remaining) return false;
        std::vector<uint8_t> packet(_received.begin(), _received.begin() + pos + remaining);
        _received.erase(_received.begin(), _received.begin() + pos + remaining);
        handle(packet, pos);
        return true;
    }
    void handle(const std::vector<uint8_t>& packet, size_t pos) {
        uint8_t type = packet[0] >> 4;
        if (type == 1) connectPayload.assign(packet.begin() + pos + 10, packet.end());
        if (type == 1 && connackCode >= 0) reply({0x20, 0x02, 0x00, (uint8_t)connackCode});
        if (type == 8) reply({0x90, 0x03, packet[pos], packet[pos + 1], 0x01});
        if (type == 12) reply({0xD0, 0x00});
        if (type == 14) cleanDisconnects++;
        if (type != 3) return;
        Publish p;
        p.qos = (packet[0] >> 1) & 0x03;
        p.dup = packet[0] & 0x08;
        size_t topicLength = packet[pos] << 8 | packet[pos + 1];
        pos += 2;
        p.topic.assign(packet.begin() + pos, packet.begin() + pos + topicLength);
        pos += topicLength;
        p.id = 0;
        if (p.qos > 0) {
            p.id = packet[pos] << 8 | packet[pos + 1];
            pos += 2;
        }
        p.payload.assign(packet.begin() + pos, packet.end());
        publishes.push_back(p);
        if (p.qos == 1 && ack) puback(p.id);
    }
};

static FakeBroker* broker;
static ReliableMqtt* mqtt;
static std::vector<bool> outcomes; // Delivered or not
static std::vector<std::pair<std::string, std::string>> inbound;
static std::vector<std::string> fastInbound;

static void onInbound(const char* topic, const uint8_t* payload, size_t length) {
    if (payload) TEST_ASSERT_EQUAL(0, payload[length]);
    inbound.emplace_back(topic, payload ? std::string((const char*)payload, length) : "skipped");
}

void setUp(void) {
    outcomes.clear();
    inbound.clear();
    fastInbound.clear();
    broker = new FakeBroker();
    mqtt = new ReliableMqtt(*broker);
    mqtt->begin("host", 8883, "device", 30);
    mqtt->onFastInbound([](const char* topic, const uint8_t* payload, size_t length) {
        if (strcmp(topic, "fast") != 0) return false;
        fastInbound.emplace_back((const char*)payload, length);
        return true;
    });
}

void tearDown(void) {
    mqtt->discardInbound();
    delete mqtt;
    delete broker;
}

static bool publish(const std::string& text) { return mqtt->publish("topic", (const uint8_t*)text.data(), text.size()); }

static std::string pattern(size_t length) {
    std::string text(length, 0);
    for (size_t i = 0; i < length; i++) text[i] = (char)('a' + (i * 7 + i / 251) % 26);
    return text;
}

static bool reliable(const std::string& text, ReliableMqtt::AfterDrop afterDrop = ReliableMqtt::AfterDrop::Resend) {
    return mqtt->publishReliable("data", (const uint8_t*)text.data(), text.size(), afterDrop);
}

static void pump(int times = 5) {
    for (int i = 0; i < times; i++) mqtt->pump();
    bool delivered;
    while (mqtt->takeOutcome(&delivered)) outcomes.push_back(delivered);
}

static void dropAndNotice() {
    broker->drop();
    pump(1);
    TEST_ASSERT_FALSE(mqtt->online());
}

// ============================================================================
// Session
// ============================================================================

void test_connect_reports_each_failure(void) {
    broker->acceptTcp = false;
    TEST_ASSERT_FALSE(mqtt->connect());
    TEST_ASSERT_EQUAL(ReliableMqtt::CONNECT_FAILED, mqtt->state());

    broker->acceptTcp = true;
    broker->connackCode = 5;
    TEST_ASSERT_FALSE(mqtt->connect());
    TEST_ASSERT_EQUAL(ReliableMqtt::UNAUTHORIZED, mqtt->state());

    broker->connackCode = -1;
    ReliableMqtt::Limits limits;
    limits.connackTimeoutMs = 20;
    mqtt->setLimits(limits);
    TEST_ASSERT_FALSE(mqtt->connect());
    TEST_ASSERT_EQUAL(ReliableMqtt::CONNECTION_TIMEOUT, mqtt->state());

    broker->connackCode = 0;
    TEST_ASSERT_TRUE(mqtt->connect());
    TEST_ASSERT_EQUAL(ReliableMqtt::CONNECTED, mqtt->state());
    TEST_ASSERT_TRUE(mqtt->online());
}

void test_credentials_are_sent_only_when_given(void) {
    mqtt->begin("host", 1883, "id", 15, "me", "pw");
    TEST_ASSERT_TRUE(mqtt->connect());
    TEST_ASSERT_TRUE(broker->connectPayload == std::string("\0\2id\0\2me\0\2pw", 12));

    mqtt->begin("host", 1883, "id", 15);
    TEST_ASSERT_TRUE(mqtt->connect());
    TEST_ASSERT_TRUE(broker->connectPayload == std::string("\0\2id", 4));
}

void test_lost_session_is_noticed_and_replaced(void) {
    mqtt->connect();
    broker->drop();
    TEST_ASSERT_FALSE(mqtt->online());
    TEST_ASSERT_EQUAL(ReliableMqtt::CONNECTION_LOST, mqtt->state());
    TEST_ASSERT_TRUE(mqtt->connect()); // Without a pump in between: the stale session is closed first
    TEST_ASSERT_TRUE(mqtt->online());
}

void test_disconnect_tells_the_broker_even_with_a_publish_unconfirmed(void) {
    mqtt->connect();
    broker->ack = false;
    TEST_ASSERT_TRUE(reliable("x"));
    pump();
    mqtt->disconnect();
    TEST_ASSERT_EQUAL(1, broker->cleanDisconnects);
    TEST_ASSERT_EQUAL(ReliableMqtt::DISCONNECTED, mqtt->state());
    TEST_ASSERT_TRUE(mqtt->isInFlight());
}

void test_reset_leaves_nothing_for_the_next_session(void) {
    for (bool dropFirst : {false, true}) {
        broker->ack = false;
        mqtt->connect();
        broker->message("old", "1");
        TEST_ASSERT_TRUE(reliable("old"));
        pump();
        if (dropFirst) dropAndNotice();
        mqtt->reset();
        broker->publishes.clear();
        broker->ack = true;

        TEST_ASSERT_FALSE(mqtt->hasInbound());
        TEST_ASSERT_TRUE(mqtt->connect());
        TEST_ASSERT_TRUE(mqtt->readyForReliable());
        pump(10);
        TEST_ASSERT_EQUAL(0, broker->publishes.size());
        TEST_ASSERT_EQUAL(0, outcomes.size());
    }
}

// ============================================================================
// Publishing
// ============================================================================

void test_payload_arrives_whole_at_every_size(void) {
    mqtt->connect();
    for (size_t size : {1u, 100u, 127u, 128u, 1439u, 1440u, 1441u, 5000u, 16370u, 16384u, 60000u}) {
        broker->publishes.clear();
        std::string text = pattern(size);
        TEST_ASSERT_TRUE(publish(text));
        TEST_ASSERT_TRUE(reliable(text));
        pump();
        TEST_ASSERT_EQUAL(2, broker->publishes.size());
        TEST_ASSERT_TRUE(broker->publishes[0].payload == text);
        TEST_ASSERT_TRUE(broker->publishes[1].payload == text);
        TEST_ASSERT_EQUAL_STRING("topic", broker->publishes[0].topic.c_str());
    }
}

void test_payload_survives_short_writes(void) {
    mqtt->connect();
    std::string text = pattern(4000);
    for (size_t step : {1u, 3u, 7u, 1000u}) {
        broker->publishes.clear();
        broker->maxWrite = step;
        TEST_ASSERT_TRUE(publish(text));
        TEST_ASSERT_EQUAL(1, broker->publishes.size());
        TEST_ASSERT_TRUE(broker->publishes[0].payload == text);
    }
}

void test_qos0_publish_cut_by_the_link_is_a_failure(void) {
    mqtt->connect();
    broker->acceptBytes = 2000;
    std::string text = pattern(5000);
    TEST_ASSERT_FALSE(publish(text));
    pump();
    TEST_ASSERT_FALSE(publish("x")); // Offline: refused
}

void test_qos0_publish_is_a_success_only_if_written(void) {
    int written = 0, lost = 0;
    for (int checks = 1; checks <= 8; checks++) {
        broker->publishes.clear();
        TEST_ASSERT_TRUE(mqtt->connect());
        broker->dropAfterChecks = checks;
        bool sent = publish("x");
        broker->dropAfterChecks = 0;
        TEST_ASSERT_EQUAL(sent ? 1 : 0, broker->publishes.size());
        sent ? written++ : lost++;
        dropAndNotice();
    }
    TEST_ASSERT_GREATER_THAN(1, lost); // Also past the first check, publish()'s own
    TEST_ASSERT_GREATER_THAN(0, written);
}

void test_qos0_publish_after_a_stall_is_a_success_again(void) {
    mqtt->connect();
    broker->stalled = true;
    TEST_ASSERT_FALSE(publish("one"));
    broker->stalled = false;
    pump();
    TEST_ASSERT_TRUE(publish("two"));
    TEST_ASSERT_EQUAL(2, broker->publishes.size());
    mqtt->disconnect();
    TEST_ASSERT_EQUAL(1, broker->cleanDisconnects);
}

void test_reliable_publish_is_confirmed_by_its_puback(void) {
    mqtt->connect();
    broker->ack = false;
    TEST_ASSERT_TRUE(reliable("one"));
    pump();
    TEST_ASSERT_EQUAL(0, outcomes.size());
    TEST_ASSERT_FALSE(mqtt->readyForReliable());
    TEST_ASSERT_FALSE(reliable("two")); // One at a time

    broker->puback(broker->publishes[0].id + 1); // Someone else's
    pump();
    TEST_ASSERT_EQUAL(0, outcomes.size());

    broker->puback(broker->publishes[0].id);
    mqtt->pump();
    TEST_ASSERT_FALSE(mqtt->readyForReliable()); // Until the outcome is taken
    pump();
    TEST_ASSERT_EQUAL(1, outcomes.size());
    TEST_ASSERT_TRUE(outcomes[0]);
    TEST_ASSERT_TRUE(mqtt->readyForReliable());
    TEST_ASSERT_EQUAL(1, broker->publishes.size());
}

void test_unconfirmed_publish_is_resent_whole_after_reconnect(void) {
    mqtt->connect();
    broker->ack = false;
    std::string text = pattern(5000);
    TEST_ASSERT_TRUE(reliable(text));
    pump();
    dropAndNotice();
    TEST_ASSERT_EQUAL(0, outcomes.size());

    broker->ack = true;
    TEST_ASSERT_TRUE(mqtt->connect());
    TEST_ASSERT_TRUE(mqtt->subscribe("commands", 1));
    pump();
    TEST_ASSERT_EQUAL(2, broker->publishes.size());
    TEST_ASSERT_TRUE(broker->publishes[1].payload == text);
    TEST_ASSERT_TRUE(broker->publishes[1].dup);
    TEST_ASSERT_EQUAL(1, outcomes.size());
    TEST_ASSERT_TRUE(outcomes[0]);
}

void test_publish_cut_at_any_byte_is_resent_whole(void) {
    std::string text = pattern(3000);
    for (size_t cut : {0u, 1u, 4u, 11u, 12u, 1000u, 1451u, 1452u, 2900u}) {
        TEST_ASSERT_TRUE(mqtt->connect());
        broker->publishes.clear();
        outcomes.clear();
        broker->acceptBytes = cut;
        TEST_ASSERT_TRUE(reliable(text));
        pump();
        TEST_ASSERT_FALSE(mqtt->online());
        TEST_ASSERT_EQUAL(0, broker->publishes.size());

        broker->acceptBytes = SIZE_MAX;
        TEST_ASSERT_TRUE(mqtt->connect());
        pump();
        TEST_ASSERT_EQUAL(1, broker->publishes.size());
        TEST_ASSERT_TRUE(broker->publishes[0].payload == text);
        TEST_ASSERT_EQUAL(1, outcomes.size());
        mqtt->disconnect();
    }
}

void test_publish_with_a_durable_copy_fails_on_drop_and_is_not_resent(void) {
    mqtt->connect();
    broker->ack = false;
    TEST_ASSERT_TRUE(reliable("energy", ReliableMqtt::AfterDrop::Fail));
    pump();
    dropAndNotice();
    TEST_ASSERT_EQUAL(1, outcomes.size());
    TEST_ASSERT_FALSE(outcomes[0]);

    mqtt->connect();
    pump();
    TEST_ASSERT_EQUAL(1, broker->publishes.size());
    TEST_ASSERT_TRUE(mqtt->readyForReliable());
}

void test_publish_that_kills_every_session_is_given_up(void) {
    ReliableMqtt::Limits limits;
    limits.maxLostSessions = 3;
    mqtt->setLimits(limits);
    broker->ack = false;
    mqtt->connect();
    TEST_ASSERT_TRUE(reliable("poison"));
    for (int session = 1; session <= 3; session++) {
        TEST_ASSERT_EQUAL(0, outcomes.size());
        pump();
        TEST_ASSERT_EQUAL(session, broker->publishes.size());
        dropAndNotice();
        broker->acceptTcp = false;
        TEST_ASSERT_FALSE(mqtt->connect()); // A failed attempt is not a lost session
        broker->acceptTcp = true;
        TEST_ASSERT_TRUE(mqtt->connect());
    }
    TEST_ASSERT_EQUAL(1, outcomes.size());
    TEST_ASSERT_FALSE(outcomes[0]);
    pump();
    TEST_ASSERT_EQUAL(3, broker->publishes.size());
}

void test_publish_never_confirmed_while_online_is_given_up(void) {
    ReliableMqtt::Limits limits;
    limits.ackTimeoutMs = 20;
    mqtt->setLimits(limits);
    mqtt->connect();
    broker->ack = false;
    TEST_ASSERT_TRUE(reliable("x"));
    pump();
    uint32_t start = millis();
    while (outcomes.empty() && (uint32_t)millis() - start < 1000) pump(1);
    TEST_ASSERT_EQUAL(1, outcomes.size());
    TEST_ASSERT_FALSE(outcomes[0]);
    TEST_ASSERT_FALSE(mqtt->online());

    broker->ack = true;
    TEST_ASSERT_TRUE(mqtt->connect());
    TEST_ASSERT_TRUE(reliable("y"));
    pump();
    TEST_ASSERT_EQUAL(2, outcomes.size());
    TEST_ASSERT_TRUE(outcomes[1]);
}

void test_another_task_can_publish_meanwhile(void) {
    mqtt->connect();
    std::string text = pattern(3000);
    std::thread other([&text]() {
        for (int i = 0; i < 200; i++) publish(text);
    });
    for (int i = 0; i < 200; i++) {
        TEST_ASSERT_TRUE(reliable(text));
        while (!mqtt->readyForReliable()) pump(1);
    }
    other.join();
    pump();
    TEST_ASSERT_EQUAL(200, outcomes.size());
    TEST_ASSERT_EQUAL(400, broker->publishes.size());
    for (const Publish& p : broker->publishes) TEST_ASSERT_TRUE(p.payload == text);
}

// ============================================================================
// Inbound
// ============================================================================

void test_messages_read_together_are_handed_over_one_at_a_time(void) {
    mqtt->connect();
    broker->message("a", "1");
    broker->message("b", "2");
    broker->message("empty", "");
    pump();
    TEST_ASSERT_EQUAL(0, inbound.size());
    TEST_ASSERT_TRUE(mqtt->dispatchInbound(onInbound));
    TEST_ASSERT_EQUAL(1, inbound.size());
    TEST_ASSERT_TRUE(mqtt->dispatchInbound(onInbound));
    TEST_ASSERT_TRUE(mqtt->dispatchInbound(onInbound));
    TEST_ASSERT_FALSE(mqtt->dispatchInbound(onInbound));
    TEST_ASSERT_EQUAL_STRING("a", inbound[0].first.c_str());
    TEST_ASSERT_EQUAL_STRING("2", inbound[1].second.c_str());
    TEST_ASSERT_EQUAL(0, inbound[2].second.size());
}

void test_long_message_is_reassembled(void) {
    mqtt->connect();
    std::string text = pattern(10000);
    broker->message("long", text);
    broker->message("next", "n");
    mqtt->pump(); // One is enough: it reads until the socket is empty
    while (mqtt->dispatchInbound(onInbound)) {}
    TEST_ASSERT_EQUAL(2, inbound.size());
    TEST_ASSERT_TRUE(inbound[0].second == text);
    TEST_ASSERT_EQUAL_STRING("n", inbound[1].second.c_str());
}

void test_message_over_the_limit_is_reported_without_losing_the_next(void) {
    mqtt->connect();
    std::string text = pattern(40000);
    broker->message("huge", text);
    broker->message("next", "n");
    pump(60);
    while (mqtt->dispatchInbound(onInbound)) {}
    TEST_ASSERT_EQUAL(2, inbound.size());
    TEST_ASSERT_EQUAL_STRING("skipped", inbound[0].second.c_str());
    TEST_ASSERT_EQUAL_STRING("next", inbound[1].first.c_str());
}

void test_message_cut_by_a_drop_does_not_leak_into_the_next_session(void) {
    mqtt->connect();
    std::string text = pattern(20000);
    broker->message("cut", text);
    mqtt->pump();
    TEST_ASSERT_GREATER_THAN(0, broker->toClient.size());
    dropAndNotice();
    mqtt->connect();
    broker->message("whole", text);
    pump(10);
    while (mqtt->dispatchInbound(onInbound)) {}
    TEST_ASSERT_EQUAL(1, inbound.size());
    TEST_ASSERT_EQUAL_STRING("whole", inbound[0].first.c_str());
    TEST_ASSERT_TRUE(inbound[0].second == text);
}

void test_fast_messages_skip_the_inbox(void) {
    mqtt->connect();
    std::string text = pattern(3000);
    broker->message("fast", "1");
    broker->message("fast", text); // Split by the read buffer
    broker->message("slow", "2");
    pump(10);
    TEST_ASSERT_EQUAL(2, fastInbound.size());
    TEST_ASSERT_TRUE(fastInbound[1] == text);
    TEST_ASSERT_TRUE(mqtt->dispatchInbound(onInbound));
    TEST_ASSERT_FALSE(mqtt->hasInbound());
}

void test_full_inbox_leaves_the_rest_in_the_socket(void) {
    mqtt->connect();
    std::string text = pattern(1500); // One per read at most
    for (int i = 0; i < 20; i++) broker->message(std::to_string(i), text);
    pump(100);
    TEST_ASSERT_GREATER_THAN(0, broker->toClient.size());
    for (int i = 0; i < 200; i++) {
        mqtt->dispatchInbound(onInbound);
        mqtt->pump();
    }
    TEST_ASSERT_EQUAL(20, inbound.size());
    for (int i = 0; i < 20; i++) TEST_ASSERT_EQUAL_STRING(std::to_string(i).c_str(), inbound[i].first.c_str());
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_connect_reports_each_failure);
    RUN_TEST(test_credentials_are_sent_only_when_given);
    RUN_TEST(test_lost_session_is_noticed_and_replaced);
    RUN_TEST(test_disconnect_tells_the_broker_even_with_a_publish_unconfirmed);
    RUN_TEST(test_reset_leaves_nothing_for_the_next_session);
    RUN_TEST(test_payload_arrives_whole_at_every_size);
    RUN_TEST(test_payload_survives_short_writes);
    RUN_TEST(test_qos0_publish_cut_by_the_link_is_a_failure);
    RUN_TEST(test_qos0_publish_is_a_success_only_if_written);
    RUN_TEST(test_qos0_publish_after_a_stall_is_a_success_again);
    RUN_TEST(test_reliable_publish_is_confirmed_by_its_puback);
    RUN_TEST(test_unconfirmed_publish_is_resent_whole_after_reconnect);
    RUN_TEST(test_publish_cut_at_any_byte_is_resent_whole);
    RUN_TEST(test_publish_with_a_durable_copy_fails_on_drop_and_is_not_resent);
    RUN_TEST(test_publish_that_kills_every_session_is_given_up);
    RUN_TEST(test_publish_never_confirmed_while_online_is_given_up);
    RUN_TEST(test_another_task_can_publish_meanwhile);
    RUN_TEST(test_messages_read_together_are_handed_over_one_at_a_time);
    RUN_TEST(test_long_message_is_reassembled);
    RUN_TEST(test_message_over_the_limit_is_reported_without_losing_the_next);
    RUN_TEST(test_message_cut_by_a_drop_does_not_leak_into_the_next_session);
    RUN_TEST(test_fast_messages_skip_the_inbox);
    RUN_TEST(test_full_inbox_leaves_the_rest_in_the_socket);
    return UNITY_END();
}
