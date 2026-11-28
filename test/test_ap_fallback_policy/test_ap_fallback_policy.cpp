// Native tests for the CSI Wi-Fi join-mode fallback policy.
// Run: pio test -e native -f test_ap_fallback_policy
#include <unity.h>
#include "services/ApFallbackPolicy.h"

void setUp() {}
void tearDown() {}

static ApJoinMode failN(ApFallbackState& s, int n, uint32_t& t, uint32_t step, bool pin) {
    ApJoinMode m = ApJoinMode::PINNED;
    for (int i = 0; i < n; i++) { m = apFallbackOnFailure(s, t, pin); t += step; }
    return m;
}

void test_pinned_until_count_and_time() {
    ApFallbackState s; uint32_t t = 1000;
    // 6 failures within 50 s: count met, time not
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, failN(s, 6, t, 10000, true));
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, apFallbackMode(s, true));
    // failures 7..12 at t<=111 s: still inside the 120 s window
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, failN(s, 6, t, 10000, true));
    // 13th failure at 121 s after the first
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, failN(s, 1, t, 10000, true));
}

void test_time_met_count_not() {
    ApFallbackState s;
    apFallbackOnFailure(s, 0, true);
    for (int i = 0; i < 3; i++) apFallbackOnFailure(s, 200000, true);
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, apFallbackMode(s, true));
}

void test_relax_after_six_more() {
    ApFallbackState u; uint32_t t2 = 0;
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, failN(u, 7, t2, 20000, true));
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, failN(u, 5, t2, 20000, true));
    TEST_ASSERT_EQUAL(ApJoinMode::RELAXED, failN(u, 1, t2, 20000, true));
    TEST_ASSERT_EQUAL_INT(-127, apFallbackRssiFloor(ApJoinMode::RELAXED, -90));
    TEST_ASSERT_EQUAL_INT(-90, apFallbackRssiFloor(ApJoinMode::UNPINNED, -90));
}

void test_wrap_at_ffffffff() {
    ApFallbackState s; uint32_t t = 0xFFFFFFFFu - 50000u;  // wraps during sequence
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, failN(s, 6, t, 20000, true));
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, failN(s, 1, t, 20000, true));
    TEST_ASSERT_TRUE(t < 0x80000000u);  // we really wrapped
}

void test_hysteresis_short_assoc_keeps_escalation() {
    ApFallbackState s; uint32_t t = 0;
    failN(s, 7, t, 20000, true);
    apFallbackOnConnected(s, t);
    ApJoinMode m = apFallbackOnDisconnected(s, t + 299000u, true);  // < 5 min
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, m);
    TEST_ASSERT_EQUAL_UINT32(7, s.failures);
}

void test_long_assoc_returns_to_configured() {
    ApFallbackState s; uint32_t t = 0;
    failN(s, 13, t, 20000, true);
    TEST_ASSERT_EQUAL(ApJoinMode::RELAXED, apFallbackMode(s, true));
    apFallbackOnConnected(s, t);
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, apFallbackOnDisconnected(s, t + 300000u, true));
    TEST_ASSERT_EQUAL_UINT32(0, s.failures);
    // escalation restarts from scratch
    uint32_t t2 = t + 400000u;
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, failN(s, 6, t2, 10000, true));
}

void test_long_assoc_across_wrap() {
    ApFallbackState s;
    apFallbackOnFailure(s, 0, true);
    apFallbackOnConnected(s, 0xFFFFFFFFu - 1000u);
    apFallbackOnDisconnected(s, 0xFFFFFFFFu - 1000u + 300000u, true);  // wrapped
    TEST_ASSERT_EQUAL_UINT32(0, s.failures);
}

void test_no_pin_never_pinned() {
    ApFallbackState s; uint32_t t = 0;
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, apFallbackMode(s, false));
    for (int i = 0; i < 20; i++) {
        ApJoinMode m = apFallbackOnFailure(s, t, false); t += 10000;
        TEST_ASSERT_TRUE(m != ApJoinMode::PINNED);
        if (i < 5) TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, m);
        else TEST_ASSERT_EQUAL(ApJoinMode::RELAXED, m);
    }
    apFallbackOnConnected(s, t);
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, apFallbackOnDisconnected(s, t + AP_FB_STABLE_MS, false));
}

void test_no_failures_stays_configured() {
    ApFallbackState s;
    apFallbackOnConnected(s, 5);
    TEST_ASSERT_EQUAL(ApJoinMode::PINNED, apFallbackOnDisconnected(s, 10, true));
    TEST_ASSERT_EQUAL(ApJoinMode::UNPINNED, apFallbackMode(s, false));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_pinned_until_count_and_time);
    RUN_TEST(test_time_met_count_not);
    RUN_TEST(test_relax_after_six_more);
    RUN_TEST(test_wrap_at_ffffffff);
    RUN_TEST(test_hysteresis_short_assoc_keeps_escalation);
    RUN_TEST(test_long_assoc_returns_to_configured);
    RUN_TEST(test_long_assoc_across_wrap);
    RUN_TEST(test_no_pin_never_pinned);
    RUN_TEST(test_no_failures_stays_configured);
    return UNITY_END();
}
