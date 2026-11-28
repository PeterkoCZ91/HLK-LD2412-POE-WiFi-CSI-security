// Native testy OtaRestorePolicy.h (obnova služeb po OTA, vlastnictví Update).
// Run: pio test -e native -f test_ota_restore_policy
#include <unity.h>
#include <initializer_list>
#include "services/OtaRestorePolicy.h"

void setUp() {}
void tearDown() {}

void test_rejected_start_never_restores_services_or_radar() {
    OtaRestorePlan p = otaPlanRestore(OtaRestoreReason::StartRejected, true, false);
    TEST_ASSERT_FALSE(p.restoreServices);
    TEST_ASSERT_FALSE(p.restartRadar);
}
void test_rejected_start_keeps_foreign_update() {
    OtaRestorePlan p = otaPlanRestore(OtaRestoreReason::StartRejected, true, true);
    TEST_ASSERT_FALSE(p.abortUpdate);
}
void test_rejected_start_aborts_own_update() {
    OtaRestorePlan p = otaPlanRestore(OtaRestoreReason::StartRejected, true, false);
    TEST_ASSERT_TRUE(p.abortUpdate);
}
void test_window_closed_keeps_foreign_update() {
    OtaRestorePlan p = otaPlanRestore(OtaRestoreReason::WindowClosed, false, true);
    TEST_ASSERT_FALSE(p.abortUpdate);
    TEST_ASSERT_TRUE(p.restoreServices);
}
void test_error_and_timeout_restore_everything() {
    for (OtaRestoreReason r : {OtaRestoreReason::ArduinoError,
                               OtaRestoreReason::WatchdogTimeout,
                               OtaRestoreReason::OwnerFinished}) {
        OtaRestorePlan p = otaPlanRestore(r, true, true);
        TEST_ASSERT_TRUE(p.abortUpdate);
        TEST_ASSERT_TRUE(p.restoreServices);
        TEST_ASSERT_TRUE(p.restartRadar);
    }
}
void test_radar_restart_only_when_requested() {
    OtaRestorePlan p = otaPlanRestore(OtaRestoreReason::WatchdogTimeout, false, false);
    TEST_ASSERT_FALSE(p.restartRadar);
}

void test_ownership_basic() {
    OtaUpdateOwnership o;
    TEST_ASSERT_FALSE(o.foreignBegun(4));
    o.markBegun(2);
    TEST_ASSERT_TRUE(o.foreignBegun(4));
    TEST_ASSERT_FALSE(o.foreignBegun(2));
    TEST_ASSERT_EQUAL_UINT8(2, o.owner());
}
void test_ownership_clear_only_by_owner() {
    OtaUpdateOwnership o;
    o.markBegun(1);
    TEST_ASSERT_FALSE(o.clear(2));
    TEST_ASSERT_EQUAL_UINT8(1, o.owner());
    TEST_ASSERT_FALSE(o.clear(0));
    TEST_ASSERT_TRUE(o.clear(1));
    TEST_ASSERT_EQUAL_UINT8(0, o.owner());
    TEST_ASSERT_FALSE(o.foreignBegun(4));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_rejected_start_never_restores_services_or_radar);
    RUN_TEST(test_rejected_start_keeps_foreign_update);
    RUN_TEST(test_rejected_start_aborts_own_update);
    RUN_TEST(test_window_closed_keeps_foreign_update);
    RUN_TEST(test_error_and_timeout_restore_everything);
    RUN_TEST(test_radar_restart_only_when_requested);
    RUN_TEST(test_ownership_basic);
    RUN_TEST(test_ownership_clear_only_by_owner);
    return UNITY_END();
}
