// Native unit tests for the default MQTT client id policy (pure, no Arduino).
// Run: pio test -e native -f test_device_id_policy
#include <unity.h>
#include <string.h>
#include "services/DeviceIdPolicy.h"

void setUp() {}
void tearDown() {}

void test_format_and_lowercase() {
    const uint8_t mac[6] = {0x24, 0x6F, 0x28, 0xAB, 0xCD, 0xEF};
    char buf[40];
    TEST_ASSERT_TRUE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("poe2412_abcdef", buf);
}

void test_zero_padding() {
    const uint8_t mac[6] = {1, 2, 3, 0x00, 0x0A, 0x01};
    char buf[40];
    TEST_ASSERT_TRUE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("poe2412_000a01", buf);
}

void test_all_zero_mac_rejected() {
    uint8_t mac[6] = {0, 0, 0, 0, 0, 0};
    char buf[40]; memset(buf, 'x', sizeof(buf));
    TEST_ASSERT_FALSE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_CHAR('\0', buf[0]);
}

void test_oui_only_mac_rejected() {
    uint8_t mac[6] = {0x24, 0x6F, 0x28, 0, 0, 0};
    char buf[40]; memset(buf, 'x', sizeof(buf));
    TEST_ASSERT_FALSE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_CHAR('\0', buf[0]);
}

void test_single_nonzero_tail_byte_ok() {
    uint8_t mac[6] = {0, 0, 0, 0, 0, 1};
    char buf[40];
    TEST_ASSERT_TRUE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("poe2412_000001", buf);
}

void test_buffer_one_short_writes_nothing() {
    uint8_t mac[6] = {1, 2, 3, 0x12, 0x34, 0x56};
    char buf[14]; memset(buf, 'x', sizeof(buf));
    TEST_ASSERT_FALSE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_CHAR('x', buf[0]);
}

void test_all_ff_mac() {
    const uint8_t mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    char buf[40];
    TEST_ASSERT_TRUE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("poe2412_ffffff", buf);
}

void test_exact_min_buffer_ok() {
    const uint8_t mac[6] = {0, 0, 0, 0x12, 0x34, 0x56};
    char buf[DEVICE_ID_MIN_BUF];
    TEST_ASSERT_TRUE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("poe2412_123456", buf);
}

void test_too_small_buffer_fails() {
    const uint8_t mac[6] = {0, 0, 0, 0x12, 0x34, 0x56};
    char buf[DEVICE_ID_MIN_BUF - 1];
    memset(buf, 'x', sizeof(buf));
    TEST_ASSERT_FALSE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_FALSE(deviceIdFromMac(mac, buf, 0));
}

void test_null_args_fail() {
    const uint8_t mac[6] = {0};
    char buf[40];
    TEST_ASSERT_FALSE(deviceIdFromMac(nullptr, buf, sizeof(buf)));
    TEST_ASSERT_FALSE(deviceIdFromMac(mac, nullptr, 40));
}

void test_fresh_device_assigns() {
    TEST_ASSERT_TRUE(deviceIdShouldAutoAssign(false, false));
}

void test_existing_without_id_keeps_legacy() {
    TEST_ASSERT_FALSE(deviceIdShouldAutoAssign(false, true));
}

void test_stored_id_kept() {
    TEST_ASSERT_FALSE(deviceIdShouldAutoAssign(true, false));
    TEST_ASSERT_FALSE(deviceIdShouldAutoAssign(true, true));
}

void test_length_within_mqtt_id_field() {
    const uint8_t mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    char buf[DEVICE_ID_FIELD_SIZE];
    TEST_ASSERT_TRUE(deviceIdFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_UINT(strlen("poe2412_") + 6, strlen(buf));
    TEST_ASSERT_TRUE(strlen(buf) < (size_t)DEVICE_ID_FIELD_SIZE);
    TEST_ASSERT_TRUE(DEVICE_ID_MIN_BUF <= DEVICE_ID_FIELD_SIZE);
}

static StoredConfigKeys keysFromMask(int m) {
    StoredConfigKeys k;
    k.hasId = m & 1; k.hasMqttServer = m & 2; k.hasCsiSsid = m & 4;
    k.hasAuthPass = m & 8; k.hasHostname = m & 16;
    return k;
}

void test_fresh_truth_table() {
    for (int m = 0; m < 32; m++) {
        // fresh only when no key at all is present
        TEST_ASSERT_EQUAL_MESSAGE(m == 0, deviceIsFresh(keysFromMask(m)), "mask");
    }
}

void test_stored_id_node2_never_changes() {
    // node with stored mqtt_id poe2412_node2 (+ any other keys) is never fresh
    for (int other = 0; other < 16; other++) {
        TEST_ASSERT_FALSE(deviceIsFresh(keysFromMask(1 | (other << 1))));
    }
}

void test_any_single_legacy_key_not_fresh() {
    for (int bit = 1; bit < 5; bit++) TEST_ASSERT_FALSE(deviceIsFresh(keysFromMask(1 << bit)));
}

void test_idempotent_after_write() {
    StoredConfigKeys k = keysFromMask(0);
    TEST_ASSERT_TRUE(deviceIsFresh(k));
    k.hasId = true; k.hasHostname = true;  // first boot persisted both
    TEST_ASSERT_FALSE(deviceIsFresh(k));
    TEST_ASSERT_FALSE(deviceIsFresh(k));
}

void test_hostname_from_mac() {
    const uint8_t mac[6] = {0x24, 0x6F, 0x28, 0xAB, 0xCD, 0xEF};
    char buf[DEVICE_HOSTNAME_FIELD_SIZE];
    TEST_ASSERT_TRUE(hostnameFromMac(mac, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("poe2412-abcdef", buf);
    TEST_ASSERT_TRUE(hostnameIsValid(buf));
}

void test_hostname_from_mac_rejections() {
    const uint8_t zero[6] = {1, 2, 3, 0, 0, 0};
    const uint8_t ok[6] = {0, 0, 0, 0, 0, 1};
    char buf[40]; memset(buf, 'x', sizeof(buf));
    TEST_ASSERT_FALSE(hostnameFromMac(zero, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_CHAR('\0', buf[0]);
    TEST_ASSERT_FALSE(hostnameFromMac(nullptr, buf, sizeof(buf)));
    TEST_ASSERT_FALSE(hostnameFromMac(ok, nullptr, 40));
    TEST_ASSERT_FALSE(hostnameFromMac(ok, buf, DEVICE_HOSTNAME_MIN_BUF - 1));
    TEST_ASSERT_TRUE(hostnameFromMac(ok, buf, DEVICE_HOSTNAME_MIN_BUF));
    TEST_ASSERT_EQUAL_STRING("poe2412-000001", buf);
}

void test_hostname_validation() {
    TEST_ASSERT_FALSE(hostnameIsValid(nullptr));
    TEST_ASSERT_FALSE(hostnameIsValid(""));
    TEST_ASSERT_TRUE(hostnameIsValid("a"));
    TEST_ASSERT_TRUE(hostnameIsValid("poe2412-node"));
    TEST_ASSERT_TRUE(hostnameIsValid("A-1"));
    TEST_ASSERT_FALSE(hostnameIsValid("-a"));
    TEST_ASSERT_FALSE(hostnameIsValid("a-"));
    TEST_ASSERT_FALSE(hostnameIsValid("a_b"));
    TEST_ASSERT_FALSE(hostnameIsValid("a b"));
    TEST_ASSERT_FALSE(hostnameIsValid("a.b"));
    TEST_ASSERT_FALSE(hostnameIsValid("caf\xc3\xa9"));
    char h[80];
    memset(h, 'a', 63); h[63] = 0;
    TEST_ASSERT_TRUE(hostnameIsValid(h));
    memset(h, 'a', 64); h[64] = 0;
    TEST_ASSERT_FALSE(hostnameIsValid(h));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_format_and_lowercase);
    RUN_TEST(test_zero_padding);
    RUN_TEST(test_all_zero_mac_rejected);
    RUN_TEST(test_oui_only_mac_rejected);
    RUN_TEST(test_single_nonzero_tail_byte_ok);
    RUN_TEST(test_buffer_one_short_writes_nothing);
    RUN_TEST(test_all_ff_mac);
    RUN_TEST(test_exact_min_buffer_ok);
    RUN_TEST(test_too_small_buffer_fails);
    RUN_TEST(test_null_args_fail);
    RUN_TEST(test_fresh_device_assigns);
    RUN_TEST(test_existing_without_id_keeps_legacy);
    RUN_TEST(test_stored_id_kept);
    RUN_TEST(test_length_within_mqtt_id_field);
    RUN_TEST(test_fresh_truth_table);
    RUN_TEST(test_stored_id_node2_never_changes);
    RUN_TEST(test_any_single_legacy_key_not_fresh);
    RUN_TEST(test_idempotent_after_write);
    RUN_TEST(test_hostname_from_mac);
    RUN_TEST(test_hostname_from_mac_rejections);
    RUN_TEST(test_hostname_validation);
    return UNITY_END();
}
