// Native testy OtaPasswordSync.h (stav hesla ArduinoOTA vs. config).
// Run: pio test -e native -f test_ota_password_sync
#include <unity.h>
#include "services/OtaPasswordSync.h"

void setUp() {}
void tearDown() {}

void test_unknown_before_apply_is_not_pending() {
    OtaPasswordSync s;
    TEST_ASSERT_FALSE(s.restartPending("anything"));
}
void test_same_password_not_pending() {
    OtaPasswordSync s;
    s.markApplied("secret1");
    TEST_ASSERT_FALSE(s.restartPending("secret1"));
}
void test_changed_password_pending() {
    OtaPasswordSync s;
    s.markApplied("secret1");
    TEST_ASSERT_TRUE(s.restartPending("secret2"));
}
void test_reverting_password_clears_pending() {
    OtaPasswordSync s;
    s.markApplied("secret1");
    TEST_ASSERT_TRUE(s.restartPending("secret2"));
    TEST_ASSERT_FALSE(s.restartPending("secret1"));
}
void test_null_and_empty_equal() {
    OtaPasswordSync s;
    s.markApplied("");
    TEST_ASSERT_FALSE(s.restartPending(nullptr));
    TEST_ASSERT_TRUE(s.restartPending("x"));
}
void test_fingerprint_differs() {
    TEST_ASSERT_NOT_EQUAL(otaPasswordFingerprint("admin"), otaPasswordFingerprint("admin1"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_unknown_before_apply_is_not_pending);
    RUN_TEST(test_same_password_not_pending);
    RUN_TEST(test_changed_password_pending);
    RUN_TEST(test_reverting_password_clears_pending);
    RUN_TEST(test_null_and_empty_equal);
    RUN_TEST(test_fingerprint_differs);
    return UNITY_END();
}
