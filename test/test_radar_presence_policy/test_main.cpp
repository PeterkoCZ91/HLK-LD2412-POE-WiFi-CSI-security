// Nativní testy rozhodovací logiky LD2412Service (services/RadarPresencePolicy.h):
// sanity clamp snímku, priorita vzdálenosti, typ pohybu, pet immunity, vyhlazení
// vzdálenosti, trend směru, stavový automat přítomnosti (3 minutí do HOLD, hold
// timeout) a čerstvost dat v getData().
// Run: pio test -e native -f test_radar_presence_policy
#include <unity.h>
#include "services/RadarPresencePolicy.h"

void setUp() {}
void tearDown() {}

// ---- clamp ----
void test_clamp_distance_valid_range_is_0_to_600() {
    TEST_ASSERT_EQUAL_INT(0, ld2412ClampDistance(0));
    TEST_ASSERT_EQUAL_INT(600, ld2412ClampDistance(600));
    TEST_ASSERT_EQUAL_INT(-1, ld2412ClampDistance(601));
    TEST_ASSERT_EQUAL_INT(-1, ld2412ClampDistance(-1));
    TEST_ASSERT_EQUAL_INT(-1, ld2412ClampDistance(0xFFFF));   // poškozený UART bajt
}
void test_clamp_energy_valid_range_is_0_to_100() {
    TEST_ASSERT_EQUAL_INT(0, ld2412ClampEnergy(0));
    TEST_ASSERT_EQUAL_INT(100, ld2412ClampEnergy(100));
    TEST_ASSERT_EQUAL_INT(-1, ld2412ClampEnergy(101));
    TEST_ASSERT_EQUAL_INT(-1, ld2412ClampEnergy(255));
}

// ---- stav radaru ----
void test_has_moving_static_decode_target_state() {
    TEST_ASSERT_FALSE(ld2412HasMoving(0)); TEST_ASSERT_FALSE(ld2412HasStatic(0));
    TEST_ASSERT_TRUE(ld2412HasMoving(1));  TEST_ASSERT_FALSE(ld2412HasStatic(1));
    TEST_ASSERT_FALSE(ld2412HasMoving(2)); TEST_ASSERT_TRUE(ld2412HasStatic(2));
    TEST_ASSERT_TRUE(ld2412HasMoving(3));  TEST_ASSERT_TRUE(ld2412HasStatic(3));
    TEST_ASSERT_FALSE(ld2412HasMoving(-1)); TEST_ASSERT_FALSE(ld2412HasStatic(-1));
}
void test_pick_distance_prefers_moving_over_static() {
    TEST_ASSERT_EQUAL_UINT16(120, ld2412PickDistance(3, 120, 300));
    TEST_ASSERT_EQUAL_UINT16(300, ld2412PickDistance(2, 120, 300));   // jen statika
    TEST_ASSERT_EQUAL_UINT16(120, ld2412PickDistance(1, 120, 300));   // jen pohyb
}
void test_pick_distance_falls_back_when_moving_distance_missing() {
    TEST_ASSERT_EQUAL_UINT16(300, ld2412PickDistance(3, -1, 300));
    TEST_ASSERT_EQUAL_UINT16(300, ld2412PickDistance(3, 0, 300));
    TEST_ASSERT_EQUAL_UINT16(0, ld2412PickDistance(3, -1, -1));
    TEST_ASSERT_EQUAL_UINT16(0, ld2412PickDistance(0, 120, 300));     // žádná detekce
    TEST_ASSERT_EQUAL_UINT16(0, ld2412PickDistance(1, -1, 300));      // statika bez statického stavu
}
void test_motion_type_moving_needs_energy_above_ten() {
    TEST_ASSERT_EQUAL(MotionType::MOVING, ld2412MotionType(true, false, 11));
    TEST_ASSERT_EQUAL(MotionType::NONE, ld2412MotionType(true, false, 10));
    TEST_ASSERT_EQUAL(MotionType::STATIONARY, ld2412MotionType(true, true, 10));
    TEST_ASSERT_EQUAL(MotionType::STATIONARY, ld2412MotionType(false, true, 99));
    TEST_ASSERT_EQUAL(MotionType::NONE, ld2412MotionType(false, false, 99));
}

// ---- pet immunity ----
void test_pet_immunity_rejects_weak_close_detection() {
    TEST_ASSERT_TRUE(ld2412PetImmunityRejects(true, 20, 150, true, true, 15, 10));
}
void test_pet_immunity_keeps_detection_when_either_channel_strong() {
    TEST_ASSERT_FALSE(ld2412PetImmunityRejects(true, 20, 150, true, true, 25, 10));
    TEST_ASSERT_FALSE(ld2412PetImmunityRejects(true, 20, 150, true, true, 10, 20));   // rovno prahu = ok
}
void test_pet_immunity_inactive_for_far_disabled_or_undetected() {
    TEST_ASSERT_FALSE(ld2412PetImmunityRejects(true, 20, 200, true, true, 1, 1));    // >= 2 m
    TEST_ASSERT_FALSE(ld2412PetImmunityRejects(true, 0, 150, true, true, 1, 1));     // vypnuto
    TEST_ASSERT_FALSE(ld2412PetImmunityRejects(false, 20, 150, true, true, 1, 1));   // nic k zahození
}
void test_pet_immunity_channel_absent_counts_as_below() {
    // Statika chybí (hasStatic=false) a slabý pohyb => zahodit; silný pohyb => ponechat.
    TEST_ASSERT_TRUE(ld2412PetImmunityRejects(true, 20, 100, true, false, 5, 99));
    TEST_ASSERT_FALSE(ld2412PetImmunityRejects(true, 20, 100, true, false, 30, 0));
}

// ---- vyhlazení vzdálenosti ----
void test_smooth_averages_up_to_five_latest_samples() {
    uint16_t hist[5] = {0}; uint8_t idx = 0;
    TEST_ASSERT_EQUAL_UINT16(100, ld2412SmoothDistance(hist, idx, true, 100));
    TEST_ASSERT_EQUAL_UINT16(150, ld2412SmoothDistance(hist, idx, true, 200));   // (100+200)/2
    TEST_ASSERT_EQUAL_UINT16(200, ld2412SmoothDistance(hist, idx, true, 300));   // 200
    for (int i = 0; i < 5; i++) ld2412SmoothDistance(hist, idx, true, 400);
    TEST_ASSERT_EQUAL_UINT16(400, ld2412SmoothDistance(hist, idx, true, 400));   // staré vytlačeny
}
void test_smooth_index_wraps_modulo_window() {
    uint16_t hist[5] = {0}; uint8_t idx = 0;
    for (int i = 0; i < 7; i++) ld2412SmoothDistance(hist, idx, true, 100);
    TEST_ASSERT_EQUAL_UINT8(2, idx);
}
void test_smooth_clears_history_and_keeps_distance_when_not_detected() {
    uint16_t hist[5] = {0}; uint8_t idx = 0;
    ld2412SmoothDistance(hist, idx, true, 100);
    ld2412SmoothDistance(hist, idx, true, 300);
    uint16_t out = ld2412SmoothDistance(hist, idx, false, 250);
    TEST_ASSERT_EQUAL_UINT16(250, out);            // vstup se nemění
    for (int i = 0; i < 5; i++) TEST_ASSERT_EQUAL_UINT16(0, hist[i]);
    // Po vymazání začíná průměr znovu od nuly.
    TEST_ASSERT_EQUAL_UINT16(500, ld2412SmoothDistance(hist, idx, true, 500));
}
void test_smooth_zero_distance_with_detection_clears_like_no_detection() {
    uint16_t hist[5] = {10, 20, 30, 40, 50}; uint8_t idx = 0;
    uint16_t out = ld2412SmoothDistance(hist, idx, true, 0);
    TEST_ASSERT_EQUAL_UINT16(0, out);
    for (int i = 0; i < 5; i++) TEST_ASSERT_EQUAL_UINT16(0, hist[i]);
}

// ---- trend směru ----
void test_trend_first_sample_is_static_and_sets_anchor() {
    uint16_t start = 0;
    TEST_ASSERT_EQUAL(MotionDirection::STATIC, ld2412TrendStep(start, true, 300));
    TEST_ASSERT_EQUAL_UINT16(300, start);
}
void test_trend_threshold_is_ten_cm_exclusive() {
    uint16_t start = 300;
    TEST_ASSERT_EQUAL(MotionDirection::STATIC, ld2412TrendStep(start, true, 290));      // -10 = ještě static
    start = 300;
    TEST_ASSERT_EQUAL(MotionDirection::APPROACHING, ld2412TrendStep(start, true, 289)); // -11
    TEST_ASSERT_EQUAL_UINT16(289, start);                                               // kotva se posouvá
    start = 300;
    TEST_ASSERT_EQUAL(MotionDirection::STATIC, ld2412TrendStep(start, true, 310));
    start = 300;
    TEST_ASSERT_EQUAL(MotionDirection::RECEDING, ld2412TrendStep(start, true, 311));
}
void test_trend_unknown_and_anchor_reset_when_lost() {
    uint16_t start = 300;
    TEST_ASSERT_EQUAL(MotionDirection::UNKNOWN, ld2412TrendStep(start, false, 300));
    TEST_ASSERT_EQUAL_UINT16(0, start);
    start = 300;
    TEST_ASSERT_EQUAL(MotionDirection::UNKNOWN, ld2412TrendStep(start, true, 0));
    TEST_ASSERT_EQUAL_UINT16(0, start);
}

// ---- FSM přítomnosti ----
void test_fsm_idle_to_presence_on_first_detection() {
    PresenceFsm f;
    TEST_ASSERT_FALSE(ld2412PresenceStep(f, false, 100, 5000));
    TEST_ASSERT_EQUAL(PresenceState::IDLE, f.state);
    TEST_ASSERT_TRUE(ld2412PresenceStep(f, true, 200, 5000));
    TEST_ASSERT_EQUAL(PresenceState::PRESENCE_DETECTED, f.state);
    TEST_ASSERT_EQUAL_UINT32(200, (uint32_t)f.lastDetectionTime);
}
void test_fsm_needs_three_consecutive_misses_before_hold() {
    PresenceFsm f;
    ld2412PresenceStep(f, true, 100, 5000);
    TEST_ASSERT_FALSE(ld2412PresenceStep(f, false, 200, 5000));
    TEST_ASSERT_FALSE(ld2412PresenceStep(f, false, 300, 5000));
    TEST_ASSERT_EQUAL(PresenceState::PRESENCE_DETECTED, f.state);
    TEST_ASSERT_TRUE(ld2412PresenceStep(f, false, 400, 5000));   // 3. minutí
    TEST_ASSERT_EQUAL(PresenceState::HOLD_TIMEOUT, f.state);
    TEST_ASSERT_EQUAL_UINT32(400, (uint32_t)f.holdStartTime);
}
void test_fsm_single_frame_dropout_does_not_leave_presence() {
    PresenceFsm f;
    ld2412PresenceStep(f, true, 100, 5000);
    ld2412PresenceStep(f, false, 200, 5000);
    ld2412PresenceStep(f, false, 300, 5000);
    ld2412PresenceStep(f, true, 400, 5000);          // detekce vrátí počítadlo na 0
    TEST_ASSERT_EQUAL_UINT8(0, f.consecutiveMisses);
    ld2412PresenceStep(f, false, 500, 5000);
    ld2412PresenceStep(f, false, 600, 5000);
    TEST_ASSERT_EQUAL(PresenceState::PRESENCE_DETECTED, f.state);
}
void test_fsm_hold_returns_to_presence_on_redetection_with_state_change() {
    PresenceFsm f;
    ld2412PresenceStep(f, true, 100, 5000);
    for (int i = 0; i < 3; i++) ld2412PresenceStep(f, false, 200 + i, 5000);
    TEST_ASSERT_EQUAL(PresenceState::HOLD_TIMEOUT, f.state);
    TEST_ASSERT_TRUE(ld2412PresenceStep(f, true, 1000, 5000));
    TEST_ASSERT_EQUAL(PresenceState::PRESENCE_DETECTED, f.state);
    TEST_ASSERT_EQUAL_UINT8(0, f.consecutiveMisses);
}
void test_fsm_hold_expires_strictly_after_hold_time() {
    PresenceFsm f;
    ld2412PresenceStep(f, true, 0, 5000);
    for (int i = 0; i < 3; i++) ld2412PresenceStep(f, false, 1000, 5000);   // hold od 1000
    TEST_ASSERT_FALSE(ld2412PresenceStep(f, false, 6000, 5000));            // přesně 5000 ms: ještě drží
    TEST_ASSERT_EQUAL(PresenceState::HOLD_TIMEOUT, f.state);
    TEST_ASSERT_TRUE(ld2412PresenceStep(f, false, 6001, 5000));
    TEST_ASSERT_EQUAL(PresenceState::IDLE, f.state);
}
void test_fsm_tamper_state_is_left_untouched() {
    PresenceFsm f; f.state = PresenceState::TAMPER;
    TEST_ASSERT_FALSE(ld2412PresenceStep(f, true, 100, 5000));
    TEST_ASSERT_EQUAL(PresenceState::TAMPER, f.state);
}
void test_fsm_zero_hold_time_expires_on_next_frame() {
    PresenceFsm f;
    ld2412PresenceStep(f, true, 0, 0);
    for (int i = 0; i < 3; i++) ld2412PresenceStep(f, false, 100, 0);
    TEST_ASSERT_EQUAL(PresenceState::HOLD_TIMEOUT, f.state);
    TEST_ASSERT_TRUE(ld2412PresenceStep(f, false, 101, 0));
    TEST_ASSERT_EQUAL(PresenceState::IDLE, f.state);
}

// Pozn.: přetečení millis() se tu netestuje; na hostu je unsigned long 64bitový
// (na ESP32 32bitový), takže by test nebyl reprezentativní.

// ---- čerstvost ----
void test_data_fresh_requires_ever_got_data_and_recent_frame() {
    TEST_ASSERT_FALSE(ld2412DataFresh(false, 1000, 1000, 2000));
    TEST_ASSERT_TRUE(ld2412DataFresh(true, 3000, 1000, 2000));    // přesně na hranici
    TEST_ASSERT_FALSE(ld2412DataFresh(true, 3001, 1000, 2000));
}
int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_clamp_distance_valid_range_is_0_to_600);
    RUN_TEST(test_clamp_energy_valid_range_is_0_to_100);
    RUN_TEST(test_has_moving_static_decode_target_state);
    RUN_TEST(test_pick_distance_prefers_moving_over_static);
    RUN_TEST(test_pick_distance_falls_back_when_moving_distance_missing);
    RUN_TEST(test_motion_type_moving_needs_energy_above_ten);
    RUN_TEST(test_pet_immunity_rejects_weak_close_detection);
    RUN_TEST(test_pet_immunity_keeps_detection_when_either_channel_strong);
    RUN_TEST(test_pet_immunity_inactive_for_far_disabled_or_undetected);
    RUN_TEST(test_pet_immunity_channel_absent_counts_as_below);
    RUN_TEST(test_smooth_averages_up_to_five_latest_samples);
    RUN_TEST(test_smooth_index_wraps_modulo_window);
    RUN_TEST(test_smooth_clears_history_and_keeps_distance_when_not_detected);
    RUN_TEST(test_smooth_zero_distance_with_detection_clears_like_no_detection);
    RUN_TEST(test_trend_first_sample_is_static_and_sets_anchor);
    RUN_TEST(test_trend_threshold_is_ten_cm_exclusive);
    RUN_TEST(test_trend_unknown_and_anchor_reset_when_lost);
    RUN_TEST(test_fsm_idle_to_presence_on_first_detection);
    RUN_TEST(test_fsm_needs_three_consecutive_misses_before_hold);
    RUN_TEST(test_fsm_single_frame_dropout_does_not_leave_presence);
    RUN_TEST(test_fsm_hold_returns_to_presence_on_redetection_with_state_change);
    RUN_TEST(test_fsm_hold_expires_strictly_after_hold_time);
    RUN_TEST(test_fsm_tamper_state_is_left_untouched);
    RUN_TEST(test_fsm_zero_hold_time_expires_on_next_frame);
    RUN_TEST(test_data_fresh_requires_ever_got_data_and_recent_frame);
    return UNITY_END();
}
