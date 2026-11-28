// Native tests for CSI slot-coverage policy.
// Run: pio test -e native -f test_csi_coverage_policy
#include <unity.h>
#include "services/CsiCoveragePolicy.h"

void setUp() {}
void tearDown() {}

// Paket každých `gapMs` od t0 do t1 (včetně update po každém).
static void feed(CsiCoveragePolicy& p, uint32_t t0, uint32_t t1, uint32_t gapMs) {
    for (uint32_t d = 0; d < (uint32_t)(t1 - t0); d += gapMs) { uint32_t t = t0 + d; p.onPacket(t); p.update(t); }
}

void test_not_ready_during_warmup() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 4900, 20);  // 50 pps, plné pokrytí
    TEST_ASSERT_FALSE(p.ready());
    TEST_ASSERT_TRUE(p.coveragePct() >= 95);
}
void test_ready_after_warmup_with_full_flow() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 5200, 20);
    TEST_ASSERT_TRUE(p.ready());
}
void test_sparse_flow_stays_not_ready() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 10000, 500);  // 2 pps -> 20 % slotů
    TEST_ASSERT_FALSE(p.ready());
    TEST_ASSERT_EQUAL_UINT8(20, p.coveragePct());
}
void test_burst_gives_low_coverage_despite_high_rate() {
    CsiCoveragePolicy p(0);
    // 100 paketů za 100 ms (1000 pps) a pak ticho: pps vysoké, pokrytí 2 %
    for (int i = 0; i < 100; i++) p.onPacket(i);
    p.update(5100);
    TEST_ASSERT_FALSE(p.ready());
    TEST_ASSERT_TRUE(p.coveragePct() <= 4);
}
void test_hysteresis_between_exit_and_enter() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 6000, 20);
    TEST_ASSERT_TRUE(p.ready());
    // Řídnoucí tok: paket každých 150 ms -> ~34 % ... nejdřív 60 % (každý 2. slot má paket kolem 170 ms)
    // Přechodně použij paket každých 160 ms: 100/160 -> ~ 62 % slotů zasažených
    uint32_t t = 6000;
    for (; t < 12000; t += 160) { p.onPacket(t); p.update(t); }
    uint8_t pct = p.coveragePct();
    TEST_ASSERT_TRUE(pct >= 50 && pct < 70);
    TEST_ASSERT_TRUE(p.ready());   // drží se: výstup až pod 50 %
}
void test_hysteresis_not_ready_stays_until_enter() {
    CsiCoveragePolicy p(0);
    uint32_t t = 0;
    for (; t < 12000; t += 160) { p.onPacket(t); p.update(t); }  // ~60 %, nikdy 70
    TEST_ASSERT_FALSE(p.ready());
}
void test_exit_below_50() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 6000, 20);
    TEST_ASSERT_TRUE(p.ready());
    p.update(9000);  // 3 s ticha: ~40 % slotů zbývá
    TEST_ASSERT_FALSE(p.ready());
}
void test_long_gap_empties_window() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 6000, 20);
    p.update(60000);
    TEST_ASSERT_EQUAL_UINT8(0, p.coveragePct());
    TEST_ASSERT_FALSE(p.ready());
}
void test_reset_restarts_warmup() {
    CsiCoveragePolicy p(0);
    feed(p, 0, 6000, 20);
    TEST_ASSERT_TRUE(p.ready());
    p.reset(6000);
    TEST_ASSERT_FALSE(p.ready());
    feed(p, 6000, 10000, 20);
    TEST_ASSERT_FALSE(p.ready());   // warmup 5 s od resetu
    feed(p, 10000, 11200, 20);
    TEST_ASSERT_TRUE(p.ready());
}
void test_wrap_safe() {
    uint32_t start = 0xFFFFFFFFu - 2500u;   // wrap uprostřed warmupu
    CsiCoveragePolicy p(start);
    feed(p, start, start + 7000u, 20);       // přetečení uint32_t
    TEST_ASSERT_TRUE(p.ready());
    TEST_ASSERT_TRUE(p.coveragePct() >= 95);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_not_ready_during_warmup);
    RUN_TEST(test_ready_after_warmup_with_full_flow);
    RUN_TEST(test_sparse_flow_stays_not_ready);
    RUN_TEST(test_burst_gives_low_coverage_despite_high_rate);
    RUN_TEST(test_hysteresis_between_exit_and_enter);
    RUN_TEST(test_hysteresis_not_ready_stays_until_enter);
    RUN_TEST(test_exit_below_50);
    RUN_TEST(test_long_gap_empties_window);
    RUN_TEST(test_reset_restarts_warmup);
    RUN_TEST(test_wrap_safe);
    return UNITY_END();
}
