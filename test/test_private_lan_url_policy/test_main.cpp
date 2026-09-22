#include <unity.h>
#include "services/PrivateLanUrlPolicy.h"

void setUp() {}
void tearDown() {}

static void test_genuine_rfc1918_literals_pass() {
    TEST_ASSERT_TRUE(isPrivateIPv4Literal("192.168.1.1"));
    TEST_ASSERT_TRUE(isPrivateIPv4Literal("192.168.255.255"));
    TEST_ASSERT_TRUE(isPrivateIPv4Literal("10.0.0.1"));
    TEST_ASSERT_TRUE(isPrivateIPv4Literal("10.255.255.255"));
    TEST_ASSERT_TRUE(isPrivateIPv4Literal("172.16.0.1"));
    TEST_ASSERT_TRUE(isPrivateIPv4Literal("172.31.255.255"));
}

static void test_public_and_boundary_literals_fail() {
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("8.8.8.8"));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("1.1.1.1"));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("172.15.255.255"));  // just below 172.16/12
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("172.32.0.0"));      // just above 172.16/12
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.167.1.1"));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.169.1.1"));
}

// F-08: the exact bypass found in the self-audit — a DNS hostname whose text
// merely starts with a private-looking prefix must never match.
static void test_dns_names_with_private_looking_prefixes_fail() {
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.attacker.example"));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("10.attacker.example"));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("172.16.attacker.example"));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1.1.attacker.example"));
}

static void test_malformed_literals_fail() {
    TEST_ASSERT_FALSE(isPrivateIPv4Literal(nullptr));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal(""));
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1"));        // too few octets
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1.1.1"));    // too many octets
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168..1"));       // empty octet
    TEST_ASSERT_FALSE(isPrivateIPv4Literal(".192.168.1.1"));     // leading dot
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1.1."));     // trailing dot
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1.256"));    // out of range
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1.1a"));     // trailing garbage
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("user@192.168.1.1")); // userinfo prefix
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("192.168.1.1:8080")); // port suffix (caller must strip first)
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("::1"));              // IPv6, not handled by this parser
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("0x0a.0.0.1"));       // hex octet
    TEST_ASSERT_FALSE(isPrivateIPv4Literal("012.0.0.1"));        // would-be-octal — still parsed as
                                                                  // decimal 12 here (not private), not
                                                                  // reinterpreted as octal 10
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_genuine_rfc1918_literals_pass);
    RUN_TEST(test_public_and_boundary_literals_fail);
    RUN_TEST(test_dns_names_with_private_looking_prefixes_fail);
    RUN_TEST(test_malformed_literals_fail);
    return UNITY_END();
}
