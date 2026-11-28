// Native unit tests for AP selection helpers (pure, no Arduino).
// Run: pio test -e native -f test_ap_select_policy
#include <unity.h>
#include <string.h>
#include "services/ApSelectPolicy.h"

void setUp() {}
void tearDown() {}

void test_parse_valid_upper_lower_mixed() {
    uint8_t b[6];
    TEST_ASSERT_TRUE(apParseBssid("AA:BB:CC:DD:EE:02", b));
    TEST_ASSERT_EQUAL_HEX8(0xAA, b[0]); TEST_ASSERT_EQUAL_HEX8(0x02, b[5]);
    TEST_ASSERT_TRUE(apParseBssid("aa:bb:cc:dd:ee:02", b));
    TEST_ASSERT_EQUAL_HEX8(0xBB, b[1]);
    TEST_ASSERT_TRUE(apParseBssid("a4:Bb:0c:D1:e2:f0", b));
    TEST_ASSERT_EQUAL_HEX8(0xA4, b[0]); TEST_ASSERT_EQUAL_HEX8(0xF0, b[5]);
}

void test_parse_invalid_strings() {
    uint8_t b[6] = {1,2,3,4,5,6};
    const char* bad[] = {"", "AA:BB:CC:DD:EE", "AA:BB:CC:DD:EE:02:03", "AA:BB:CC:DD:EE:0",
                         "AA-BB-CC-DD-EE-02", "AABBCCDDEE02", "GG:BB:CC:DD:EE:02",
                         "AA:BB:CC:DD:EE:0G", " AA:BB:CC:DD:EE:02", "AA:BB:CC:DD:EE:02 ",
                         "AA::BB:CC:DD:EE:02"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TEST_ASSERT_FALSE_MESSAGE(apParseBssid(bad[i], b), bad[i]);
    }
    TEST_ASSERT_FALSE(apParseBssid(nullptr, b));
    TEST_ASSERT_FALSE(apParseBssid("AA:BB:CC:DD:EE:02", nullptr));
    TEST_ASSERT_EQUAL_HEX8(1, b[0]);  // untouched on failure
}

void test_parse_rejects_zero_broadcast_multicast() {
    uint8_t b[6];
    TEST_ASSERT_FALSE(apParseBssid("00:00:00:00:00:00", b));
    TEST_ASSERT_FALSE(apParseBssid("FF:FF:FF:FF:FF:FF", b));
    TEST_ASSERT_FALSE(apParseBssid("ff:ff:ff:ff:ff:ff", b));
    TEST_ASSERT_FALSE(apParseBssid("01:00:5E:00:00:01", b));  // multicast bit
    TEST_ASSERT_TRUE(apParseBssid("00:00:00:00:00:02", b));   // non-zero unicast ok
}

void test_format_roundtrip() {
    uint8_t b[6]; char s[20];
    TEST_ASSERT_TRUE(apParseBssid("a4:bb:0c:d1:e2:f0", b));
    TEST_ASSERT_TRUE(apFormatBssid(b, s, sizeof(s)));
    TEST_ASSERT_EQUAL_STRING("A4:BB:0C:D1:E2:F0", s);
    TEST_ASSERT_FALSE(apFormatBssid(b, s, 17));
}

void test_channel_valid() {
    TEST_ASSERT_TRUE(apChannelValid(0));
    TEST_ASSERT_TRUE(apChannelValid(1));
    TEST_ASSERT_TRUE(apChannelValid(13));
    TEST_ASSERT_FALSE(apChannelValid(14));
    TEST_ASSERT_FALSE(apChannelValid(-1));
}

void test_pin_input() {
    ApPinInput o;
    TEST_ASSERT_TRUE(apValidatePinInput(nullptr, nullptr, o));
    TEST_ASSERT_FALSE(o.setBssid);
    TEST_ASSERT_FALSE(o.setChannel);
    TEST_ASSERT_TRUE(apValidatePinInput("aa:bb:cc:dd:ee:f0", "6", o));
    TEST_ASSERT_TRUE(o.setBssid);
    TEST_ASSERT_EQUAL_STRING("AA:BB:CC:DD:EE:F0", o.bssid);
    TEST_ASSERT_TRUE(o.setChannel);
    TEST_ASSERT_EQUAL_UINT8(6, o.channel);
    // empty clears
    TEST_ASSERT_TRUE(apValidatePinInput("", "", o));
    TEST_ASSERT_TRUE(o.setBssid);
    TEST_ASSERT_EQUAL_STRING("", o.bssid);
    TEST_ASSERT_TRUE(o.setChannel);
    TEST_ASSERT_EQUAL_UINT8(0, o.channel);
    // invalid bssid: zeros, broadcast, multicast, malformed
    TEST_ASSERT_FALSE(apValidatePinInput("00:00:00:00:00:00", nullptr, o));
    TEST_ASSERT_FALSE(apValidatePinInput("FF:FF:FF:FF:FF:FF", nullptr, o));
    TEST_ASSERT_FALSE(apValidatePinInput("01:00:5E:00:00:01", nullptr, o));
    TEST_ASSERT_FALSE(apValidatePinInput("AA:BB:CC:DD:EE", nullptr, o));
    TEST_ASSERT_FALSE(apValidatePinInput("AABBCCDDEEF0", nullptr, o));
    // channel range and non-numeric
    for (int c = 0; c <= 13; c++) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", c);
        TEST_ASSERT_TRUE(apValidatePinInput(nullptr, buf, o));
        TEST_ASSERT_EQUAL_UINT8((uint8_t)c, o.channel);
    }
    TEST_ASSERT_FALSE(apValidatePinInput(nullptr, "14", o));
    TEST_ASSERT_FALSE(apValidatePinInput(nullptr, "-1", o));
    TEST_ASSERT_FALSE(apValidatePinInput(nullptr, "abc", o));
    TEST_ASSERT_FALSE(apValidatePinInput(nullptr, "6x", o));
    TEST_ASSERT_FALSE(apValidatePinInput(nullptr, " 6", o));
    TEST_ASSERT_FALSE(apValidatePinInput(nullptr, "0006", o));
    // one bad field rejects the whole input and leaves out untouched
    ApPinInput keep;
    keep.channel = 9;
    TEST_ASSERT_FALSE(apValidatePinInput("AA:BB:CC:DD:EE:F0", "99", keep));
    TEST_ASSERT_EQUAL_UINT8(9, keep.channel);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_parse_valid_upper_lower_mixed);
    RUN_TEST(test_parse_invalid_strings);
    RUN_TEST(test_parse_rejects_zero_broadcast_multicast);
    RUN_TEST(test_format_roundtrip);
    RUN_TEST(test_channel_valid);
    RUN_TEST(test_pin_input);
    return UNITY_END();
}
