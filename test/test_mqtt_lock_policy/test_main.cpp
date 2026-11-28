#include <unity.h>
#include "services/MqttLockPolicy.h"

struct FakeLock {
    bool available = true;
    int held = 0, takes = 0, gives = 0;
    uint32_t lastWait = 0;
    bool take(uint32_t ms) { takes++; lastWait = ms; if (!available) return false; held++; return true; }
    void give() { gives++; held--; }
};

void setUp() {}
void tearDown() {}

static void test_guard_releases_on_scope_exit() {
    FakeLock l;
    { MqttLockGuard<FakeLock> g(l, 10); TEST_ASSERT_TRUE(g.owns()); TEST_ASSERT_EQUAL(1, l.held); }
    TEST_ASSERT_EQUAL(0, l.held);
    TEST_ASSERT_EQUAL(1, l.gives);
}

static void test_guard_timeout_does_not_release() {
    FakeLock l; l.available = false;
    { MqttLockGuard<FakeLock> g(l, 10); TEST_ASSERT_FALSE(g.owns()); }
    TEST_ASSERT_EQUAL(0, l.gives);
    TEST_ASSERT_EQUAL(10, l.lastWait);
}

static void test_guard_passes_wait_budget() {
    FakeLock l;
    { MqttLockGuard<FakeLock> g(l, MQTT_LOCK_WAIT_PUBLISH_MS); }
    TEST_ASSERT_EQUAL(MQTT_LOCK_WAIT_PUBLISH_MS, l.lastWait);
}

static void test_budgets_stay_far_below_task_watchdog() {
    TEST_ASSERT_TRUE(MQTT_LOCK_WAIT_UPDATE_MS <= MQTT_LOCK_WAIT_PUBLISH_MS);
    TEST_ASSERT_TRUE(MQTT_LOCK_WAIT_PUBLISH_MS < 1000);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_guard_releases_on_scope_exit);
    RUN_TEST(test_guard_timeout_does_not_release);
    RUN_TEST(test_guard_passes_wait_budget);
    RUN_TEST(test_budgets_stay_far_below_task_watchdog);
    return UNITY_END();
}
