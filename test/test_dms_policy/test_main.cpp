// Native unit tests for DMS counter-reset policy (pure, no Arduino).
// Root cause 2026-07-18: dms_count se nuloval hned po bootu, protože
// _lastPublish je inicializovaný na millis() — cap 3 restartů nikdy nenastal.
// Run: pio test -e native -f test_dms_policy
#include <unity.h>
#include "services/DmsPolicy.h"
#include "constants.h"
#include <stdio.h>
#include <string>

void setUp() {}
void tearDown() {}

void test_no_reset_without_real_publish() {
    // Stav po bootu do mrtvého brokeru: čítač > 0, publish jen "inicializovaný"
    TEST_ASSERT_FALSE(dmsShouldResetCounter(2, /*publishedSinceBoot=*/false, /*stale=*/false));
}

void test_no_reset_when_stale() {
    TEST_ASSERT_FALSE(dmsShouldResetCounter(2, true, /*stale=*/true));
}

void test_reset_after_real_publish() {
    TEST_ASSERT_TRUE(dmsShouldResetCounter(2, true, false));
}

void test_no_reset_when_counter_zero() {
    TEST_ASSERT_FALSE(dmsShouldResetCounter(0, true, false));
}

// --- dmsPublishAgeMs: late stamp (publisher task stamps after loop() sampled now) ---
void test_age_zero_when_publish_stamped_after_now() {
    // loop() sampled now=1000, MQTT task stamped _lastPublish=1003 afterwards
    TEST_ASSERT_EQUAL_UINT32(0, dmsPublishAgeMs(1000, 1003));
}

void test_age_zero_when_stamp_equals_now() {
    TEST_ASSERT_EQUAL_UINT32(0, dmsPublishAgeMs(1000, 1000));
}

void test_late_stamp_tolerance_boundary() {
    // exactly at the tolerance: still a late stamp -> 0
    TEST_ASSERT_EQUAL_UINT32(0, dmsPublishAgeMs(1000, 1000 + DMS_LATE_STAMP_TOLERANCE_MS));
    // one ms beyond: no longer a late stamp, must not read as fresh
    TEST_ASSERT_TRUE(dmsPublishAgeMs(1000, 1000 + DMS_LATE_STAMP_TOLERANCE_MS + 1) > TIMEOUT_DMS_NO_PUBLISH_MS);
}

void test_late_stamp_across_millis_wrap() {
    // now just before the 32-bit wrap, stamp just after it (a few ms late)
    TEST_ASSERT_EQUAL_UINT32(0, dmsPublishAgeMs(0xFFFFFFFEu, 3u));
}

// --- dmsPublishAgeMs: real ages ---
void test_age_normal() {
    TEST_ASSERT_EQUAL_UINT32(1800001u, dmsPublishAgeMs(1900001u, 100000u));
}

void test_age_across_millis_wrap() {
    TEST_ASSERT_EQUAL_UINT32(20u, dmsPublishAgeMs(10u, 0xFFFFFFF6u));
}

void test_age_from_boot_stamp_zero() {
    // _lastPublish==0 must still give the real uptime, not 0
    TEST_ASSERT_EQUAL_UINT32(123456u, dmsPublishAgeMs(123456u, 0u));
}

void test_age_beyond_int32_stays_stale() {
    // Regression for the review finding: ages >= 2^31 ms (24.8 d) were clamped
    // to 0 and made a dead broker look healthy. They must stay stale.
    TEST_ASSERT_EQUAL_UINT32(0x7FFFFFFFu, dmsPublishAgeMs(0x7FFFFFFFu, 0u));
    TEST_ASSERT_EQUAL_UINT32(0x80000000u, dmsPublishAgeMs(0x80000000u, 0u));
    TEST_ASSERT_TRUE(dmsPublishAgeMs(0x80000000u, 0u) > TIMEOUT_DMS_NO_PUBLISH_MS);
    TEST_ASSERT_TRUE(dmsPublishAgeMs(0xC0000000u, 0u) > TIMEOUT_MQTT_SOFT_RECOVERY_MS);
}

// --- thresholds as main.cpp uses them: strict '>' ---
void test_stale_threshold_is_strict() {
    uint32_t last = 50000u;
    TEST_ASSERT_FALSE(dmsPublishAgeMs(last + TIMEOUT_DMS_NO_PUBLISH_MS, last) > TIMEOUT_DMS_NO_PUBLISH_MS);
    TEST_ASSERT_TRUE(dmsPublishAgeMs(last + TIMEOUT_DMS_NO_PUBLISH_MS + 1, last) > TIMEOUT_DMS_NO_PUBLISH_MS);
}

void test_soft_recovery_threshold_precedes_dms() {
    TEST_ASSERT_TRUE(TIMEOUT_MQTT_SOFT_RECOVERY_MS < TIMEOUT_DMS_NO_PUBLISH_MS);
}

// --- every loop() site must go through the helper (guards against a silent
// regression back to plain `now - getLastPublishTime()`) ---
static std::string readFile(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return "";
    std::string out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return out;
}

void test_main_uses_helper_for_every_publish_age() {
    std::string src = readFile("src/main.cpp");
    TEST_ASSERT_TRUE_MESSAGE(!src.empty(), "src/main.cpp not readable from test cwd");
    size_t uses = 0, pos = 0;
    while ((pos = src.find("dmsPublishAgeMs(now, mqttService.getLastPublishTime())", pos)) != std::string::npos) { uses++; pos++; }
    TEST_ASSERT_EQUAL_UINT32(3, uses);  // soft-recovery, DMS, DMS phase 2
    TEST_ASSERT_TRUE(src.find("now - mqttService.getLastPublishTime()") == std::string::npos);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_no_reset_without_real_publish);
    RUN_TEST(test_no_reset_when_stale);
    RUN_TEST(test_reset_after_real_publish);
    RUN_TEST(test_no_reset_when_counter_zero);
    RUN_TEST(test_age_zero_when_publish_stamped_after_now);
    RUN_TEST(test_age_zero_when_stamp_equals_now);
    RUN_TEST(test_late_stamp_tolerance_boundary);
    RUN_TEST(test_late_stamp_across_millis_wrap);
    RUN_TEST(test_age_normal);
    RUN_TEST(test_age_across_millis_wrap);
    RUN_TEST(test_age_from_boot_stamp_zero);
    RUN_TEST(test_age_beyond_int32_stays_stale);
    RUN_TEST(test_stale_threshold_is_strict);
    RUN_TEST(test_soft_recovery_threshold_precedes_dms);
    RUN_TEST(test_main_uses_helper_for_every_publish_age);
    return UNITY_END();
}
