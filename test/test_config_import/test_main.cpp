#include <unity.h>

#include "services/ConfigImportValidation.h"

void setUp() {}
void tearDown() {}

static void test_text_bounds() {
    TEST_ASSERT_TRUE(configImportTextFits("", 0, 4));
    TEST_ASSERT_TRUE(configImportTextFits("abcd", 4, 4));
    TEST_ASSERT_FALSE(configImportTextFits("abc", 4, 8));
    TEST_ASSERT_FALSE(configImportTextFits("abcde", 0, 4));
    TEST_ASSERT_FALSE(configImportTextFits(nullptr, 0, 4));
}

static void test_redacted_marker() {
    TEST_ASSERT_TRUE(configImportValueIsRedacted("***"));
    TEST_ASSERT_FALSE(configImportValueIsRedacted(""));
    TEST_ASSERT_FALSE(configImportValueIsRedacted("**"));
    TEST_ASSERT_FALSE(configImportValueIsRedacted(nullptr));
}

static void test_auth_credential_validation() {
    TEST_ASSERT_FALSE(configAuthCredentialValid("abc"));
    TEST_ASSERT_TRUE(configAuthCredentialValid("abcd"));
    TEST_ASSERT_TRUE(configAuthCredentialValid("1234567890123456789"));   // 19
    TEST_ASSERT_FALSE(configAuthCredentialValid("12345678901234567890")); // 20
    TEST_ASSERT_FALSE(configAuthCredentialValid(nullptr));
}

static void test_zones_json_fits() {
    TEST_ASSERT_FALSE(configZonesJsonFits(0));
    TEST_ASSERT_TRUE(configZonesJsonFits(2));
    TEST_ASSERT_TRUE(configZonesJsonFits(999));
    TEST_ASSERT_FALSE(configZonesJsonFits(1000));
    TEST_ASSERT_FALSE(configZonesJsonFits(4096));
}

static void test_parse_bounded_uint() {
    long v = -1;
    TEST_ASSERT_TRUE(configParseBoundedUInt("0", 3600, v));
    TEST_ASSERT_EQUAL(0, v);
    TEST_ASSERT_TRUE(configParseBoundedUInt("3600", 3600, v));
    TEST_ASSERT_EQUAL(3600, v);
    TEST_ASSERT_FALSE(configParseBoundedUInt("3601", 3600, v));
    TEST_ASSERT_FALSE(configParseBoundedUInt("-5", 3600, v));
    TEST_ASSERT_FALSE(configParseBoundedUInt("", 3600, v));
    TEST_ASSERT_FALSE(configParseBoundedUInt("12a", 3600, v));
    TEST_ASSERT_FALSE(configParseBoundedUInt("9999999", 3600, v));
    TEST_ASSERT_FALSE(configParseBoundedUInt(nullptr, 3600, v));
    TEST_ASSERT_TRUE(configParseBoundedUInt("24", SEC_HEARTBEAT_MAX_H, v));
    TEST_ASSERT_FALSE(configParseBoundedUInt("25", SEC_HEARTBEAT_MAX_H, v));
}

static void test_ipv4_required_validation() {
    TEST_ASSERT_TRUE(configIpv4Valid("192.168.1.10"));
    TEST_ASSERT_FALSE(configIpv4Valid(""));
    TEST_ASSERT_FALSE(configIpv4Valid("192.168.1.300"));
    TEST_ASSERT_FALSE(configIpv4Valid("abc"));
    TEST_ASSERT_FALSE(configIpv4Valid(nullptr));
}

static void test_mqtt_id_validation() {
    TEST_ASSERT_TRUE(configMqttIdValid("poe2412_a1b2c3"));
    TEST_ASSERT_TRUE(configMqttIdValid("Node-1_x"));
    TEST_ASSERT_TRUE(configMqttIdValid("123456789012345678901234567890"));   // 30
    TEST_ASSERT_FALSE(configMqttIdValid("1234567890123456789012345678901")); // 31
    TEST_ASSERT_FALSE(configMqttIdValid(""));
    TEST_ASSERT_FALSE(configMqttIdValid("a/b"));
    TEST_ASSERT_FALSE(configMqttIdValid("a+b"));
    TEST_ASSERT_FALSE(configMqttIdValid("a#"));
    TEST_ASSERT_FALSE(configMqttIdValid("a b"));
    TEST_ASSERT_FALSE(configMqttIdValid("a\nb"));
    TEST_ASSERT_FALSE(configMqttIdValid(nullptr));
}

static void test_port_validation() {
    TEST_ASSERT_TRUE(configImportPortValid("1"));
    TEST_ASSERT_TRUE(configImportPortValid("65535"));
    TEST_ASSERT_FALSE(configImportPortValid("0"));
    TEST_ASSERT_FALSE(configImportPortValid("65536"));
    TEST_ASSERT_FALSE(configImportPortValid("1883x"));
}

static void test_ipv4_or_empty_validation() {
    TEST_ASSERT_TRUE(configImportIpv4OrEmptyValid(""));
    TEST_ASSERT_TRUE(configImportIpv4OrEmptyValid("10.20.30.40"));
    TEST_ASSERT_TRUE(configImportIpv4OrEmptyValid("255.255.255.255"));
    TEST_ASSERT_FALSE(configImportIpv4OrEmptyValid("10.20.30"));
    TEST_ASSERT_FALSE(configImportIpv4OrEmptyValid("10.20.30.256"));
    TEST_ASSERT_FALSE(configImportIpv4OrEmptyValid("10.20..40"));
}

static void test_schedule_validation() {
    TEST_ASSERT_TRUE(configImportScheduleValid(""));
    TEST_ASSERT_TRUE(configImportScheduleValid("00:00"));
    TEST_ASSERT_TRUE(configImportScheduleValid("23:59"));
    TEST_ASSERT_FALSE(configImportScheduleValid("24:00"));
    TEST_ASSERT_FALSE(configImportScheduleValid("12:60"));
    TEST_ASSERT_FALSE(configImportScheduleValid("7:30"));
}

static void test_radar_resolution_validation() {
    TEST_ASSERT_TRUE(configImportRadarResolutionValid(0.20f));
    TEST_ASSERT_TRUE(configImportRadarResolutionValid(0.50f));
    TEST_ASSERT_TRUE(configImportRadarResolutionValid(0.75f));
    TEST_ASSERT_FALSE(configImportRadarResolutionValid(0.70f));
}

static void test_webhook_validation() {
    // prázdná = clear, jinak https-only (NotificationService mluví jen TLS)
    TEST_ASSERT_TRUE(configImportWebhookValid(""));
    TEST_ASSERT_TRUE(configImportWebhookValid("https://discord.com/api/webhooks/1/abc"));
    TEST_ASSERT_FALSE(configImportWebhookValid("http://insecure.lan/hook"));
    TEST_ASSERT_FALSE(configImportWebhookValid("discord.com/api/webhooks/1/abc"));
    TEST_ASSERT_FALSE(configImportWebhookValid("https://"));
    TEST_ASSERT_FALSE(configImportWebhookValid(nullptr));

    char tooLong[300];
    memset(tooLong, 'a', sizeof(tooLong));
    memcpy(tooLong, "https://", 8);
    tooLong[256] = '\0';
    TEST_ASSERT_FALSE(configImportWebhookValid(tooLong));
    tooLong[255] = '\0';
    TEST_ASSERT_TRUE(configImportWebhookValid(tooLong));
}

static void test_sse_auth_default_on() {
    TEST_ASSERT_TRUE(configSseAuthResolve(false, false));  // absent => on
    TEST_ASSERT_TRUE(configSseAuthResolve(false, true));
    TEST_ASSERT_TRUE(configSseAuthResolve(true, true));
    TEST_ASSERT_FALSE(configSseAuthResolve(true, false));  // explicit off only
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_text_bounds);
    RUN_TEST(test_redacted_marker);
    RUN_TEST(test_webhook_validation);
    RUN_TEST(test_auth_credential_validation);
    RUN_TEST(test_zones_json_fits);
    RUN_TEST(test_parse_bounded_uint);
    RUN_TEST(test_ipv4_required_validation);
    RUN_TEST(test_mqtt_id_validation);
    RUN_TEST(test_port_validation);
    RUN_TEST(test_ipv4_or_empty_validation);
    RUN_TEST(test_schedule_validation);
    RUN_TEST(test_radar_resolution_validation);
    RUN_TEST(test_sse_auth_default_on);
    return UNITY_END();
}
