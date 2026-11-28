// Native tests for wrap-safe millis() helpers.
// Run: pio test -e native -f test_time_policy
#include <unity.h>
#include "services/TimePolicy.h"

void setUp() {}
void tearDown() {}

void test_elapsed_basic() {
    TEST_ASSERT_EQUAL_UINT32(0, elapsedMs(100, 100));
    TEST_ASSERT_EQUAL_UINT32(1, elapsedMs(101, 100));
}

void test_elapsed_across_wrap() {
    TEST_ASSERT_EQUAL_UINT32(1, elapsedMs(0u, 0xFFFFFFFFu));
    TEST_ASSERT_EQUAL_UINT32(10, elapsedMs(4u, 0xFFFFFFFAu));
    TEST_ASSERT_EQUAL_UINT32(0xFFFFFFFFu, elapsedMs(0xFFFFFFFFu, 0u));
}

void test_deadline_plain() {
    TEST_ASSERT_FALSE(deadlineReached(999, 1000));
    TEST_ASSERT_TRUE(deadlineReached(1000, 1000));   // boundary: reached
    TEST_ASSERT_TRUE(deadlineReached(1001, 1000));
}

void test_deadline_wrapped_deadline() {
    // start = 0xFFFFFFF0, +350 ms -> deadline wraps to 0x15E (350-16)
    uint32_t start = 0xFFFFFFF0u;
    uint32_t deadline = start + 350u;
    TEST_ASSERT_EQUAL_UINT32(334u, deadline);
    // naive `now < deadline` would say "reached" here (0xFFFFFFF5 > 334)
    TEST_ASSERT_FALSE(deadlineReached(0xFFFFFFF5u, deadline));
    TEST_ASSERT_FALSE(deadlineReached(0xFFFFFFFFu, deadline));
    TEST_ASSERT_FALSE(deadlineReached(0u, deadline));
    TEST_ASSERT_FALSE(deadlineReached(333u, deadline));
    TEST_ASSERT_TRUE(deadlineReached(334u, deadline));   // boundary
    TEST_ASSERT_TRUE(deadlineReached(335u, deadline));
}

void test_deadline_now_wrapped_before_deadline() {
    uint32_t deadline = 0xFFFFFFFFu;
    TEST_ASSERT_FALSE(deadlineReached(0xFFFFFFFEu, deadline));
    TEST_ASSERT_TRUE(deadlineReached(0xFFFFFFFFu, deadline));
    TEST_ASSERT_TRUE(deadlineReached(0u, deadline));
    TEST_ASSERT_TRUE(deadlineReached(5u, deadline));
}

void test_timer_running_boundaries() {
    TEST_ASSERT_FALSE(timerRunning(500, 0, 0));          // not armed
    TEST_ASSERT_TRUE(timerRunning(599999, 0, 600000));
    TEST_ASSERT_FALSE(timerRunning(600000, 0, 600000));  // boundary: expired
    TEST_ASSERT_TRUE(timerRunning(0xFFFFFFFFu - 1000u + 599999u, 0xFFFFFFFFu - 1000u, 600000)); // across wrap
    TEST_ASSERT_FALSE(timerRunning(599000u, 0xFFFFFFFFu - 1000u, 600000));  // 600000 elapsed exactly
}

void test_timer_alias_after_49_days_needs_clear() {
    // Documents why callers must clear: after 2^32 ms the stale arming reads
    // as running again.
    TEST_ASSERT_TRUE(timerRunning(1000u, 0u + 0u, 600000) );        // sanity: running
    uint32_t start = 5000u;
    uint32_t aliased = start + 100u;   // 2^32 + 100 ms after start
    TEST_ASSERT_TRUE(timerRunning(aliased, start, 600000));
}

void test_startup_grace_latch() {
    bool done = false;
    TEST_ASSERT_FALSE(startupGraceDone(done, 300000u, 0u, 300000u));   // boundary: not yet (strict >)
    TEST_ASSERT_TRUE(startupGraceDone(done, 300001u, 0u, 300000u));
    // after the 49.7-day wrap elapsed is small again, the latch must hold
    TEST_ASSERT_TRUE(startupGraceDone(done, 1000u, 0u, 300000u));
    TEST_ASSERT_TRUE(done);
}

void test_startup_grace_early_boot_unchanged() {
    bool done = false;
    for (uint32_t now = 0; now <= 300000u; now += 1000u)
        TEST_ASSERT_FALSE(startupGraceDone(done, now, 0u, 300000u));
    // boot stamp near wrap: grace is measured across the wrap
    bool d2 = false;
    uint32_t boot = 0xFFFFFF00u;
    TEST_ASSERT_FALSE(startupGraceDone(d2, boot + 299999u, boot, 300000u));
    TEST_ASSERT_TRUE(startupGraceDone(d2, boot + 300001u, boot, 300000u));
}

void test_startup_grace_plain_check_fails_after_wrap() {
    // documents the bug the latch fixes: the plain check is false right after the wrap
    uint32_t boot = 5000u, now = boot + 100u;  // 2^32 + 100 ms uptime
    TEST_ASSERT_FALSE(elapsedMs(now, boot) > 300000u);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_elapsed_basic);
    RUN_TEST(test_elapsed_across_wrap);
    RUN_TEST(test_deadline_plain);
    RUN_TEST(test_deadline_wrapped_deadline);
    RUN_TEST(test_deadline_now_wrapped_before_deadline);
    RUN_TEST(test_timer_running_boundaries);
    RUN_TEST(test_timer_alias_after_49_days_needs_clear);
    RUN_TEST(test_startup_grace_latch);
    RUN_TEST(test_startup_grace_early_boot_unchanged);
    RUN_TEST(test_startup_grace_plain_check_fails_after_wrap);
    return UNITY_END();
}
