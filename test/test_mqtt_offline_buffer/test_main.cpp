// MQTTOfflineBuffer on a host: real .cpp against an in-memory LittleFS stub.
// Covers: alarm-sized payloads fit a slot, telemetry never evicts alarms,
// FIFO overwrite on overflow, replay order.
#include <unity.h>
#include <cstdio>
#include <string>
#include <vector>
#include "../../src/services/MQTTOfflineBuffer.cpp"

void setUp() { stubFs().files.clear(); }
void tearDown() {}

// Worst-case alarm/event JSON measured with ArduinoJson (10-sample pre_trigger
// ring + mesh fields) is ~980 B; the no-ring variant ~335 B.
static std::string makePayload(size_t n, char c) { return std::string(n, c); }

void test_alarm_payload_sizes_fit_slot() {
    MQTTOfflineBuffer b; b.begin();
    TEST_ASSERT_TRUE(b.available());
    TEST_ASSERT_TRUE(b.store("security/x/alarm/event", makePayload(335, 'a').c_str(), false, 1));
    TEST_ASSERT_TRUE(b.store("security/x/alarm/event", makePayload(982, 'b').c_str(), false, 2));
    TEST_ASSERT_EQUAL_UINT32(2, b.count());
    // genuinely oversized payload is still refused
    TEST_ASSERT_FALSE(b.store("security/x/alarm/event", makePayload(1100, 'c').c_str(), false, 3));
    TEST_ASSERT_EQUAL_UINT32(2, b.count());
}

void test_replay_returns_full_payload_fifo() {
    MQTTOfflineBuffer b; b.begin();
    std::string p1 = makePayload(335, 'a'), p2 = makePayload(982, 'b');
    b.store("t1", p1.c_str(), false, 1);
    b.store("t2", p2.c_str(), false, 2);
    std::vector<std::string> got;
    b.replay([&](const char* t, const char* p, bool) { got.push_back(std::string(t) + ":" + p); return true; }, 10);
    TEST_ASSERT_EQUAL_UINT32(2, got.size());
    TEST_ASSERT_TRUE(got[0] == "t1:" + p1);
    TEST_ASSERT_TRUE(got[1] == "t2:" + p2);
    TEST_ASSERT_EQUAL_UINT32(0, b.count());
}

void test_telemetry_never_displaces_alarms() {
    MQTTOfflineBuffer b; b.begin();
    for (uint64_t i = 1; i <= MQTT_BUF_CAPACITY; i++)
        TEST_ASSERT_TRUE(b.store("alarm", "{}", false, i));
    TEST_ASSERT_EQUAL_UINT32(MQTT_BUF_CAPACITY, b.count());
    for (int i = 0; i < 100; i++) TEST_ASSERT_FALSE(b.store("tele", "ON", true, 0));
    TEST_ASSERT_EQUAL_UINT32(MQTT_BUF_CAPACITY, b.count());
    uint64_t seen = 0;
    b.replay([&](const char* t, const char*, bool) { TEST_ASSERT_EQUAL_STRING("alarm", t); seen++; return true; },
             MQTT_BUF_CAPACITY);
    TEST_ASSERT_EQUAL_UINT32(MQTT_BUF_CAPACITY, seen);
}

void test_overflow_drops_oldest_alarm_first() {
    MQTTOfflineBuffer b; b.begin();
    const uint64_t total = MQTT_BUF_CAPACITY + 5;
    for (uint64_t i = 1; i <= total; i++) {
        char pl[16]; snprintf(pl, sizeof pl, "%llu", (unsigned long long)i);
        TEST_ASSERT_TRUE(b.store("alarm", pl, false, i));
    }
    TEST_ASSERT_EQUAL_UINT32(MQTT_BUF_CAPACITY, b.count());
    std::vector<unsigned long long> ids;
    b.replay([&](const char*, const char* p, bool) { ids.push_back(strtoull(p, nullptr, 10)); return true; },
             MQTT_BUF_CAPACITY);
    TEST_ASSERT_EQUAL_UINT32(MQTT_BUF_CAPACITY, ids.size());
    TEST_ASSERT_EQUAL_UINT64(6, ids.front());       // 1..5 overwritten
    TEST_ASSERT_EQUAL_UINT64(total, ids.back());    // newest kept
}

void test_duplicate_event_id_not_stored_twice() {
    MQTTOfflineBuffer b; b.begin();
    TEST_ASSERT_TRUE(b.store("alarm", "{}", false, 42));
    TEST_ASSERT_TRUE(b.store("alarm", "{}", false, 42));
    TEST_ASSERT_EQUAL_UINT32(1, b.count());
}

void test_slot_layout_constants() {
    TEST_ASSERT_EQUAL_UINT32(1120, sizeof(BufferedMsg));
    TEST_ASSERT_TRUE(sizeof(BufferedMsg) * MQTT_BUF_CAPACITY <= 64 * 1024);  // flash footprint stays <= old 59 KB
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_alarm_payload_sizes_fit_slot);
    RUN_TEST(test_replay_returns_full_payload_fifo);
    RUN_TEST(test_telemetry_never_displaces_alarms);
    RUN_TEST(test_overflow_drops_oldest_alarm_first);
    RUN_TEST(test_duplicate_event_id_not_stored_twice);
    RUN_TEST(test_slot_layout_constants);
    return UNITY_END();
}
