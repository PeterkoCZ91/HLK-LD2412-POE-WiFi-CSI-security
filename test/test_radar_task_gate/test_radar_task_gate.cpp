// Native tests for RadarTaskGate (kooperativní pauza radar tasku).
// Run: pio test -e native -f test_radar_task_gate
#include <unity.h>
#include "services/RadarTaskGate.h"

void setUp() {}
void tearDown() {}

void test_no_task_is_quiescent_immediately() {
    RadarTaskGate g;
    TEST_ASSERT_TRUE(g.isQuiescent());
    int delays = 0;
    TEST_ASSERT_TRUE(g.pauseAndWait(10, [&] { delays++; }));
    TEST_ASSERT_EQUAL(0, delays);
}

void test_running_task_not_quiescent_until_checkpoint() {
    RadarTaskGate g;
    g.setTaskAlive(true);
    TEST_ASSERT_FALSE(g.taskCheckpoint());
    TEST_ASSERT_FALSE(g.isQuiescent());
    g.requestPause();
    TEST_ASSERT_FALSE(g.isQuiescent());       // task ještě neodpověděl
    TEST_ASSERT_TRUE(g.taskCheckpoint());
    TEST_ASSERT_TRUE(g.isQuiescent());
}

void test_pause_and_wait_succeeds_when_task_parks() {
    RadarTaskGate g;
    g.setTaskAlive(true);
    int delays = 0;
    bool ok = g.pauseAndWait(10, [&] { if (++delays == 3) g.taskCheckpoint(); });
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(3, delays);
}

void test_pause_and_wait_times_out_when_task_stuck() {
    RadarTaskGate g;
    g.setTaskAlive(true);
    int delays = 0;
    TEST_ASSERT_FALSE(g.pauseAndWait(5, [&] { delays++; }));
    TEST_ASSERT_EQUAL(5, delays);
    TEST_ASSERT_TRUE(g.pauseRequested());     // task se zaparkuje při dalším checkpointu
    TEST_ASSERT_TRUE(g.taskCheckpoint());
    TEST_ASSERT_TRUE(g.isQuiescent());
}

void test_resume_unparks_task() {
    RadarTaskGate g;
    g.setTaskAlive(true);
    g.requestPause();
    TEST_ASSERT_TRUE(g.taskCheckpoint());
    g.requestResume();
    TEST_ASSERT_FALSE(g.taskCheckpoint());
    TEST_ASSERT_FALSE(g.isParked());
    TEST_ASSERT_FALSE(g.isQuiescent());
}

void test_parked_stays_parked_while_requested() {
    RadarTaskGate g;
    g.setTaskAlive(true);
    g.requestPause();
    for (int i = 0; i < 5; ++i) TEST_ASSERT_TRUE(g.taskCheckpoint());
    TEST_ASSERT_TRUE(g.isParked());
}

void test_task_death_clears_parked() {
    RadarTaskGate g;
    g.setTaskAlive(true);
    g.requestPause();
    g.taskCheckpoint();
    g.setTaskAlive(false);
    TEST_ASSERT_FALSE(g.isParked());
    TEST_ASSERT_TRUE(g.isQuiescent());        // neexistující task nic nedrží
}

void test_pause_before_task_starts() {
    // reinit: pauza vyžádána dřív, než task vznikl -> nový task se hned zaparkuje
    RadarTaskGate g;
    g.requestPause();
    g.setTaskAlive(true);
    TEST_ASSERT_TRUE(g.taskCheckpoint());
    TEST_ASSERT_TRUE(g.isQuiescent());
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_no_task_is_quiescent_immediately);
    RUN_TEST(test_running_task_not_quiescent_until_checkpoint);
    RUN_TEST(test_pause_and_wait_succeeds_when_task_parks);
    RUN_TEST(test_pause_and_wait_times_out_when_task_stuck);
    RUN_TEST(test_resume_unparks_task);
    RUN_TEST(test_parked_stays_parked_while_requested);
    RUN_TEST(test_task_death_clears_parked);
    RUN_TEST(test_pause_before_task_starts);
    return UNITY_END();
}
