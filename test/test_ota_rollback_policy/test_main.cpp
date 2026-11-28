// Native tests for OTA rollback validation policy.
// Run: pio test -e native -f test_ota_rollback_policy
#include <unity.h>
#include "services/OtaRollbackPolicy.h"

static const uint32_t HOLD = 60000, DEADLINE = 600000;
static const OtaHealthInput OK{true, true, true};
static const OtaHealthInput NO_NET{true, false, true};
static const OtaHealthInput NO_WEB{true, true, false};
static const OtaHealthInput NO_LOOP{false, true, true};

void setUp() {}
void tearDown() {}

void test_healthy_requires_all_signals() {
    TEST_ASSERT_TRUE(otaHealthy(OK));
    TEST_ASSERT_FALSE(otaHealthy(NO_NET));
    TEST_ASSERT_FALSE(otaHealthy(NO_WEB));
    TEST_ASSERT_FALSE(otaHealthy(NO_LOOP));
}
void test_hold_boundary_60s() {
    OtaValidationPolicy p(0, HOLD, DEADLINE);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(1000, OK));
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(60999, OK));
    TEST_ASSERT_TRUE(OtaDecision::Validate == p.update(61000, OK));
}
void test_unhealthy_sample_restarts_window() {
    OtaValidationPolicy p(0, HOLD, DEADLINE);
    p.update(1000, OK);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(30000, NO_NET));
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(31000, OK));
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(90999, OK));
    TEST_ASSERT_TRUE(OtaDecision::Validate == p.update(91000, OK));
}
void test_mqtt_down_never_blocks() {
    // MQTT is not an input at all: health signals alone validate the image.
    OtaValidationPolicy p(0, HOLD, DEADLINE);
    p.update(0, OK);
    TEST_ASSERT_TRUE(OtaDecision::Validate == p.update(HOLD, OK));
}
void test_rollback_at_10min_if_never_healthy() {
    OtaValidationPolicy p(0, HOLD, DEADLINE);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(1000, NO_WEB));
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(DEADLINE - 1, NO_NET));
    TEST_ASSERT_TRUE(OtaDecision::Rollback == p.update(DEADLINE, NO_NET));
    TEST_ASSERT_FALSE(p.everHealthy());
}
void test_no_rollback_if_health_ever_met() {
    OtaValidationPolicy p(0, HOLD, DEADLINE);
    p.update(5000, OK);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(10000, NO_NET));
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(DEADLINE + 1000, NO_NET));
    TEST_ASSERT_TRUE(p.everHealthy());
}
void test_late_health_after_deadline_validates_not_rolls_back() {
    // First healthy sample at exactly the deadline: health wins over rollback.
    OtaValidationPolicy p(0, HOLD, DEADLINE);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(DEADLINE, OK));
    TEST_ASSERT_TRUE(OtaDecision::Validate == p.update(DEADLINE + HOLD, OK));
}
void test_millis_wrap_hold() {
    OtaValidationPolicy p(0xFFFFFF00u - 5000u, 1000, DEADLINE);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(0xFFFFFF00u, OK));
    TEST_ASSERT_TRUE(OtaDecision::Validate == p.update(0xFFFFFF00u + 1000u, OK));
}
void test_millis_wrap_deadline() {
    const uint32_t boot = 0xFFFFFF00u;
    OtaValidationPolicy p(boot, HOLD, DEADLINE);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(boot + DEADLINE - 1u, NO_NET));
    TEST_ASSERT_TRUE(OtaDecision::Rollback == p.update(boot + DEADLINE, NO_NET));
}
void test_start_at_zero_millis() {
    OtaValidationPolicy p(0, 500, DEADLINE);
    TEST_ASSERT_TRUE(OtaDecision::Wait == p.update(0, OK));
    TEST_ASSERT_TRUE(OtaDecision::Validate == p.update(500, OK));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_healthy_requires_all_signals);
    RUN_TEST(test_hold_boundary_60s);
    RUN_TEST(test_unhealthy_sample_restarts_window);
    RUN_TEST(test_mqtt_down_never_blocks);
    RUN_TEST(test_rollback_at_10min_if_never_healthy);
    RUN_TEST(test_no_rollback_if_health_ever_met);
    RUN_TEST(test_late_health_after_deadline_validates_not_rolls_back);
    RUN_TEST(test_millis_wrap_hold);
    RUN_TEST(test_millis_wrap_deadline);
    RUN_TEST(test_start_at_zero_millis);
    return UNITY_END();
}
