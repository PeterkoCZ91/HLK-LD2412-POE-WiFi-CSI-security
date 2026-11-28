// Native unit tests for fwBuildId formatting. Run: pio test -e native -f test_fw_build_id
#include <unity.h>
#include <string.h>
#include "services/FirmwareBuildId.h"

void setUp() {}
void tearDown() {}

void test_clean() {
    char b[32];
    fwBuildId(b, sizeof b, "abc12345", false);
    TEST_ASSERT_EQUAL_STRING("abc12345", b);
}
void test_dirty() {
    char b[32];
    fwBuildId(b, sizeof b, "abc12345", true);
    TEST_ASSERT_EQUAL_STRING("abc12345-dirty", b);
}
void test_null_or_empty_is_unknown() {
    char b[32];
    fwBuildId(b, sizeof b, nullptr, false);
    TEST_ASSERT_EQUAL_STRING("unknown", b);
    fwBuildId(b, sizeof b, "", true);
    TEST_ASSERT_EQUAL_STRING("unknown-dirty", b);
}
void test_truncates_and_terminates() {
    char b[6];
    fwBuildId(b, sizeof b, "abc12345", true);
    TEST_ASSERT_EQUAL_STRING("abc12", b);
    TEST_ASSERT_EQUAL_UINT32(0, fwBuildId(nullptr, 4, "x", false));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_clean);
    RUN_TEST(test_dirty);
    RUN_TEST(test_null_or_empty_is_unknown);
    RUN_TEST(test_truncates_and_terminates);
    return UNITY_END();
}
