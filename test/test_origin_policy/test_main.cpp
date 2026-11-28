// Native tests for originAllowed() (CSRF guard).
// Run: pio test -e native -f test_origin_policy
#include <unity.h>
#include "services/OriginPolicy.h"

void setUp() {}
void tearDown() {}

void test_missing_origin_passes() {
    TEST_ASSERT_TRUE(originAllowed(nullptr, "192.168.1.5"));
    TEST_ASSERT_TRUE(originAllowed("", "192.168.1.5"));
    TEST_ASSERT_TRUE(originAllowed(nullptr, nullptr));
}
void test_same_host() {
    TEST_ASSERT_TRUE(originAllowed("http://192.168.1.5", "192.168.1.5"));
    TEST_ASSERT_TRUE(originAllowed("https://192.168.1.5", "192.168.1.5"));  // schéma ignorováno
    TEST_ASSERT_TRUE(originAllowed("http://poe.local:8080", "poe.local:8080"));
}
void test_case_insensitive() {
    TEST_ASSERT_TRUE(originAllowed("http://POE.Local", "poe.LOCAL"));
}
void test_host_mismatch() {
    TEST_ASSERT_FALSE(originAllowed("http://evil.example", "192.168.1.5"));
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5.evil.example", "192.168.1.5"));
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.6", "192.168.1.5"));
}
void test_port() {
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5:8080", "192.168.1.5"));
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5", "192.168.1.5:8080"));
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5:81", "192.168.1.5:82"));
    TEST_ASSERT_TRUE(originAllowed("http://192.168.1.5:80", "192.168.1.5"));  // výchozí port
}
void test_null_origin_rejected() {
    TEST_ASSERT_FALSE(originAllowed("null", "192.168.1.5"));
    TEST_ASSERT_FALSE(originAllowed("null", "null"));
}
void test_missing_host_rejected_when_origin_present() {
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5", nullptr));
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5", ""));
}
void test_ipv6() {
    TEST_ASSERT_TRUE(originAllowed("http://[fe80::1]", "[fe80::1]"));
    TEST_ASSERT_TRUE(originAllowed("http://[FE80::1]:8080", "[fe80::1]:8080"));
    TEST_ASSERT_FALSE(originAllowed("http://[fe80::1]:8080", "[fe80::1]"));
    TEST_ASSERT_FALSE(originAllowed("http://[fe80::2]", "[fe80::1]"));
}
void test_malformed() {
    TEST_ASSERT_FALSE(originAllowed("192.168.1.5", "192.168.1.5"));          // bez schématu
    TEST_ASSERT_FALSE(originAllowed("http://user@192.168.1.5", "192.168.1.5"));
    TEST_ASSERT_FALSE(originAllowed("http://192.168.1.5:abc", "192.168.1.5"));
    TEST_ASSERT_FALSE(originAllowed("http://", "192.168.1.5"));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_missing_origin_passes);
    RUN_TEST(test_same_host);
    RUN_TEST(test_case_insensitive);
    RUN_TEST(test_host_mismatch);
    RUN_TEST(test_port);
    RUN_TEST(test_null_origin_rejected);
    RUN_TEST(test_missing_host_rejected_when_origin_present);
    RUN_TEST(test_ipv6);
    RUN_TEST(test_malformed);
    return UNITY_END();
}
