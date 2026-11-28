// Native tests for tzPosixForOffsets(): preset mapping + real glibc POSIX TZ
// evaluation of the produced strings (Prague winter = UTC+1, summer = UTC+2).
// Run: pio test -e native -f test_time_zone_policy
#include <unity.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "services/TimeZonePolicy.h"

void setUp() {}
void tearDown() {}

static int localOffsetHours(const char* tz, int y, int mon, int day, int hour) {
    setenv("TZ", tz, 1); tzset();
    struct tm t = {};
    t.tm_year = y - 1900; t.tm_mon = mon - 1; t.tm_mday = day; t.tm_hour = hour; t.tm_isdst = -1;
    time_t e = mktime(&t);              // local wall clock -> epoch
    struct tm g; gmtime_r(&e, &g);
    struct tm l; localtime_r(&e, &l);
    int diff = (l.tm_hour - g.tm_hour) + 24 * (l.tm_mday - g.tm_mday);
    if (diff > 12) diff -= 24; if (diff < -12) diff += 24;
    return diff;
}

void test_unknown_pairs_fall_back() {
    TEST_ASSERT_NULL(tzPosixForOffsets(32400, 0));     // Tokyo: no DST
    TEST_ASSERT_NULL(tzPosixForOffsets(3600, 0));
    TEST_ASSERT_NULL(tzPosixForOffsets(12345, 3600));  // custom
    TEST_ASSERT_NULL(tzPosixForOffsets(3600, 1800));
}

void test_prague_default_is_seasonal() {
    const char* tz = tzPosixForOffsets(3600, 3600);    // factory default
    TEST_ASSERT_NOT_NULL(tz);
    TEST_ASSERT_EQUAL_STRING("CET-1CEST,M3.5.0,M10.5.0/3", tz);
    TEST_ASSERT_EQUAL_INT(1, localOffsetHours(tz, 2027, 1, 15, 12));   // winter
    TEST_ASSERT_EQUAL_INT(2, localOffsetHours(tz, 2027, 7, 15, 12));   // summer
    // EU switch: last Sunday of March 2027 = 28th (02:00 -> 03:00)
    TEST_ASSERT_EQUAL_INT(1, localOffsetHours(tz, 2027, 3, 27, 12));
    TEST_ASSERT_EQUAL_INT(2, localOffsetHours(tz, 2027, 3, 29, 12));
    // last Sunday of October 2027 = 31st
    TEST_ASSERT_EQUAL_INT(2, localOffsetHours(tz, 2027, 10, 30, 12));
    TEST_ASSERT_EQUAL_INT(1, localOffsetHours(tz, 2027, 11, 1, 12));
}

void test_other_presets_evaluate() {
    TEST_ASSERT_EQUAL_INT(0,  localOffsetHours(tzPosixForOffsets(0, 3600), 2027, 1, 15, 12));
    TEST_ASSERT_EQUAL_INT(1,  localOffsetHours(tzPosixForOffsets(0, 3600), 2027, 7, 15, 12));
    TEST_ASSERT_EQUAL_INT(-5, localOffsetHours(tzPosixForOffsets(-18000, 3600), 2027, 1, 15, 12));
    TEST_ASSERT_EQUAL_INT(-4, localOffsetHours(tzPosixForOffsets(-18000, 3600), 2027, 7, 15, 12));
    // Southern hemisphere: DST in January
    TEST_ASSERT_EQUAL_INT(11, localOffsetHours(tzPosixForOffsets(36000, 3600), 2027, 1, 15, 12));
    TEST_ASSERT_EQUAL_INT(10, localOffsetHours(tzPosixForOffsets(36000, 3600), 2027, 7, 15, 12));
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_unknown_pairs_fall_back);
    RUN_TEST(test_prague_default_is_seasonal);
    RUN_TEST(test_other_presets_evaluate);
    return UNITY_END();
}
