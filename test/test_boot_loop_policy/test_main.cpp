// Native tests for boot-loop protection policy.
// Run: pio test -e native -f test_boot_loop_policy
#include <unity.h>
#include <string.h>
#include "services/BootLoopPolicy.h"

void setUp() {}
void tearDown() {}

static BootLoopRecord fresh() { BootLoopRecord r; memset(&r, 0xA5, sizeof(r)); return r; }
static BootLoopState crash(BootLoopRecord& r, uint32_t upS = 5, BootReason b = BootReason::Panic) {
    return bootLoopEvaluate(r, b, true, upS);
}

void test_garbage_record_is_invalid_and_starts_at_zero() {
    BootLoopRecord r = fresh();
    TEST_ASSERT_FALSE(bootLoopRecordValid(r));
    BootLoopState s = bootLoopEvaluate(r, BootReason::PowerOn, false, 0);
    TEST_ASSERT_EQUAL(0, s.count);
    TEST_ASSERT_TRUE(bootLoopRecordValid(r));
}
void test_garbage_record_after_crash_counts_one() {
    BootLoopRecord r = fresh();
    TEST_ASSERT_EQUAL(1, crash(r).count);
}
void test_corrupted_field_invalidates() {
    BootLoopRecord r = fresh();
    crash(r);
    r.count = 9;
    TEST_ASSERT_FALSE(bootLoopRecordValid(r));
}
void test_three_fast_crashes_enter_safe_mode() {
    BootLoopRecord r = fresh();
    TEST_ASSERT_FALSE(crash(r).safeMode);
    TEST_ASSERT_FALSE(crash(r).safeMode);
    BootLoopState s = crash(r);
    TEST_ASSERT_EQUAL(3, s.count);
    TEST_ASSERT_TRUE(s.safeMode);
    TEST_ASSERT_FALSE(s.rollback);
}
void test_six_fast_crashes_request_rollback() {
    BootLoopRecord r = fresh();
    BootLoopState s{};
    for (int i = 0; i < 5; i++) { s = crash(r); TEST_ASSERT_FALSE(s.rollback); }
    s = crash(r);
    TEST_ASSERT_TRUE(s.rollback);
    TEST_ASSERT_TRUE(s.safeMode);
}
void test_all_crash_reasons_count() {
    BootReason rs[] = {BootReason::Panic, BootReason::IntWdt, BootReason::TaskWdt,
                       BootReason::OtherWdt, BootReason::Brownout, BootReason::Software};
    for (BootReason b : rs) {
        BootLoopRecord r = fresh();
        TEST_ASSERT_EQUAL(1, crash(r, 5, b).count);
    }
}
void test_uptime_note_survives_and_is_read_back() {
    BootLoopRecord r = fresh();
    bootLoopEvaluate(r, BootReason::PowerOn, false, 0);
    bootLoopNoteUptime(r, 123);
    bool known = false;
    TEST_ASSERT_EQUAL(123, bootLoopPrevUptimeS(r, known));
    TEST_ASSERT_TRUE(known);
    TEST_ASSERT_TRUE(bootLoopRecordValid(r));
}
void test_uptime_unknown_for_garbage_record() {
    BootLoopRecord r = fresh();
    bool known = true;
    bootLoopPrevUptimeS(r, known);
    TEST_ASSERT_FALSE(known);
}
void test_long_previous_run_crash_does_not_count_via_noted_uptime() {
    BootLoopRecord r = fresh();
    bootLoopEvaluate(r, BootReason::PowerOn, false, 0);
    bootLoopNoteUptime(r, 4000);
    bool known; uint32_t up = bootLoopPrevUptimeS(r, known);
    TEST_ASSERT_EQUAL(0, bootLoopEvaluate(r, BootReason::Panic, known, up).count);
}
void test_short_previous_run_crash_counts_via_noted_uptime() {
    BootLoopRecord r = fresh();
    bootLoopEvaluate(r, BootReason::PowerOn, false, 0);
    bootLoopNoteUptime(r, 20);
    bool known; uint32_t up = bootLoopPrevUptimeS(r, known);
    TEST_ASSERT_EQUAL(1, bootLoopEvaluate(r, BootReason::Panic, known, up).count);
}
void test_evaluate_clears_noted_uptime() {
    BootLoopRecord r = fresh();
    bootLoopEvaluate(r, BootReason::PowerOn, false, 0);
    bootLoopNoteUptime(r, 77);
    bootLoopEvaluate(r, BootReason::Panic, true, 77);
    bool known; TEST_ASSERT_EQUAL(0, bootLoopPrevUptimeS(r, known));
}
void test_slow_crash_resets_counter() {
    BootLoopRecord r = fresh();
    crash(r); crash(r);
    TEST_ASSERT_EQUAL(0, crash(r, 60).count);   // hranice: 60 s už není rychlý
    TEST_ASSERT_EQUAL(1, crash(r, 59).count);
}
void test_unknown_uptime_counts_as_fast() {
    BootLoopRecord r = fresh();
    TEST_ASSERT_EQUAL(1, bootLoopEvaluate(r, BootReason::TaskWdt, false, 0).count);
}
void test_power_on_external_deepsleep_reset() {
    BootReason rs[] = {BootReason::PowerOn, BootReason::External, BootReason::DeepSleep};
    for (BootReason b : rs) {
        BootLoopRecord r = fresh();
        crash(r); crash(r); crash(r);
        BootLoopState s = bootLoopEvaluate(r, b, true, 1);
        TEST_ASSERT_EQUAL(0, s.count);
        TEST_ASSERT_FALSE(s.safeMode);
    }
}
void test_intentional_software_reset_clears_and_is_one_shot() {
    BootLoopRecord r = fresh();
    crash(r); crash(r); crash(r);
    bootLoopMarkIntentional(r);
    TEST_ASSERT_EQUAL(0, bootLoopEvaluate(r, BootReason::Software, true, 2).count);
    // značka se spotřebovala: další neúmyslný SW reset se počítá
    TEST_ASSERT_EQUAL(1, bootLoopEvaluate(r, BootReason::Software, true, 2).count);
}
void test_intentional_mark_on_garbage_record() {
    BootLoopRecord r = fresh();
    bootLoopMarkIntentional(r);
    TEST_ASSERT_TRUE(bootLoopRecordValid(r));
    TEST_ASSERT_EQUAL(0, bootLoopEvaluate(r, BootReason::Software, true, 2).count);
}
void test_unknown_and_sdio_keep_counter() {
    BootLoopRecord r = fresh();
    crash(r); crash(r);
    TEST_ASSERT_EQUAL(2, bootLoopEvaluate(r, BootReason::Unknown, true, 1).count);
    TEST_ASSERT_EQUAL(2, bootLoopEvaluate(r, BootReason::Sdio, true, 1).count);
}
void test_counter_saturates() {
    BootLoopRecord r = fresh();
    for (int i = 0; i < 300; i++) crash(r);
    TEST_ASSERT_EQUAL(255, crash(r).count);
}
void test_last_reason_recorded() {
    BootLoopRecord r = fresh();
    BootLoopState s = crash(r, 5, BootReason::TaskWdt);
    TEST_ASSERT_TRUE(BootReason::TaskWdt == s.lastReason);
    TEST_ASSERT_EQUAL_STRING("task_wdt", bootReasonName(s.lastReason));
    TEST_ASSERT_EQUAL_STRING("unknown", bootReasonName(BootReason::Unknown));
}
void test_stable_run_zeroes_counter() {
    BootLoopRecord r = fresh();
    crash(r); crash(r); crash(r);
    bootLoopMarkStable(r);
    TEST_ASSERT_EQUAL(0, bootLoopEvaluate(r, BootReason::Unknown, true, 1).count);
}
void test_stable_latch_10min_and_wrap() {
    bool done = false;
    TEST_ASSERT_FALSE(bootLoopStableReached(done, 599999, 0));
    TEST_ASSERT_TRUE(bootLoopStableReached(done, 600000, 0));
    TEST_ASSERT_TRUE(bootLoopStableReached(done, 5, 0));   // latch drží i po wrapu
    // boot krátce před wrapem millis()
    bool d2 = false;
    uint32_t boot = 0xFFFFFF00u;
    TEST_ASSERT_FALSE(bootLoopStableReached(d2, boot + 599999u, boot));
    TEST_ASSERT_TRUE(bootLoopStableReached(d2, boot + 600000u, boot));
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_garbage_record_is_invalid_and_starts_at_zero);
    RUN_TEST(test_garbage_record_after_crash_counts_one);
    RUN_TEST(test_corrupted_field_invalidates);
    RUN_TEST(test_three_fast_crashes_enter_safe_mode);
    RUN_TEST(test_six_fast_crashes_request_rollback);
    RUN_TEST(test_all_crash_reasons_count);
    RUN_TEST(test_uptime_note_survives_and_is_read_back);
    RUN_TEST(test_uptime_unknown_for_garbage_record);
    RUN_TEST(test_long_previous_run_crash_does_not_count_via_noted_uptime);
    RUN_TEST(test_short_previous_run_crash_counts_via_noted_uptime);
    RUN_TEST(test_evaluate_clears_noted_uptime);
    RUN_TEST(test_slow_crash_resets_counter);
    RUN_TEST(test_unknown_uptime_counts_as_fast);
    RUN_TEST(test_power_on_external_deepsleep_reset);
    RUN_TEST(test_intentional_software_reset_clears_and_is_one_shot);
    RUN_TEST(test_intentional_mark_on_garbage_record);
    RUN_TEST(test_unknown_and_sdio_keep_counter);
    RUN_TEST(test_counter_saturates);
    RUN_TEST(test_last_reason_recorded);
    RUN_TEST(test_stable_run_zeroes_counter);
    RUN_TEST(test_stable_latch_10min_and_wrap);
    return UNITY_END();
}
