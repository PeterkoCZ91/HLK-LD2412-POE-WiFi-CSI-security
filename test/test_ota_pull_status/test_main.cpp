// Native testy OtaPullStatus.h (seqlock stav pull OTA).
// Run: pio test -e native -f test_ota_pull_status
#include <unity.h>
#include <atomic>
#include <string.h>
#include <thread>
#include "services/OtaPullStatus.h"

void setUp() {}
void tearDown() {}

void test_initial_not_valid() {
    OtaPullStatus s;
    OtaPullStatus::Snapshot snap;
    TEST_ASSERT_TRUE(s.read(snap));
    TEST_ASSERT_FALSE(snap.valid);
    TEST_ASSERT_EQUAL_STRING("", snap.phase);
}
void test_roundtrip() {
    OtaPullStatus s;
    s.set("failed", "MD5 Check Failed", -7, 1234);
    OtaPullStatus::Snapshot snap;
    TEST_ASSERT_TRUE(s.read(snap));
    TEST_ASSERT_TRUE(snap.valid);
    TEST_ASSERT_EQUAL_STRING("failed", snap.phase);
    TEST_ASSERT_EQUAL_STRING("MD5 Check Failed", snap.msg);
    TEST_ASSERT_EQUAL_INT32(-7, snap.err);
    TEST_ASSERT_EQUAL_UINT32(1234, snap.tsS);
}
void test_overwrite_shorter_message_has_no_leftovers() {
    OtaPullStatus s;
    s.set("failed", "a long message here", 1, 1);
    s.set("idle", "x", 0, 2);
    OtaPullStatus::Snapshot snap;
    TEST_ASSERT_TRUE(s.read(snap));
    TEST_ASSERT_EQUAL_STRING("x", snap.msg);
    TEST_ASSERT_EQUAL_STRING("idle", snap.phase);
}
void test_truncation_is_terminated() {
    OtaPullStatus s;
    char big[200];
    memset(big, 'A', sizeof(big) - 1);
    big[sizeof(big) - 1] = 0;
    s.set("fetching", big, 0, 0);
    OtaPullStatus::Snapshot snap;
    TEST_ASSERT_TRUE(s.read(snap));
    TEST_ASSERT_EQUAL(OtaPullStatus::MSG_MAX - 1, strlen(snap.msg));
}
void test_null_strings_are_empty() {
    OtaPullStatus s;
    s.set(nullptr, nullptr, 0, 0);
    OtaPullStatus::Snapshot snap;
    TEST_ASSERT_TRUE(s.read(snap));
    TEST_ASSERT_EQUAL_STRING("", snap.phase);
    TEST_ASSERT_EQUAL_STRING("", snap.msg);
}
// Souběh: zapisovatel střídá dva konzistentní stavy, čtenář nesmí nikdy
// vidět směs (phase z jednoho a msg/err z druhého).
void test_concurrent_reader_never_sees_torn_snapshot() {
    OtaPullStatus s;
    s.set("alpha", "alpha-msg", 1, 1);
    std::atomic<bool> stop{false};
    std::thread w([&] {
        bool a = false;
        while (!stop.load()) {
            if (a) s.set("alpha", "alpha-msg", 1, 1);
            else   s.set("beta-long-phase", "beta-message-which-is-longer", 2, 2);
            a = !a;
        }
    });
    int torn = 0;
    for (int i = 0; i < 200000; ++i) {
        OtaPullStatus::Snapshot snap;
        if (!s.read(snap)) continue;  // odmítnutý snímek je v pořádku
        bool okA = !strcmp(snap.phase, "alpha") && !strcmp(snap.msg, "alpha-msg") &&
                   snap.err == 1 && snap.tsS == 1;
        bool okB = !strcmp(snap.phase, "beta-long-phase") &&
                   !strcmp(snap.msg, "beta-message-which-is-longer") &&
                   snap.err == 2 && snap.tsS == 2;
        if (!okA && !okB) ++torn;
    }
    stop = true;
    w.join();
    TEST_ASSERT_EQUAL_INT(0, torn);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_initial_not_valid);
    RUN_TEST(test_roundtrip);
    RUN_TEST(test_overwrite_shorter_message_has_no_leftovers);
    RUN_TEST(test_truncation_is_terminated);
    RUN_TEST(test_null_strings_are_empty);
    RUN_TEST(test_concurrent_reader_never_sees_torn_snapshot);
    return UNITY_END();
}
