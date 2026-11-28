// Nativní testy rozhodovací logiky SecurityMonitoru (services/SecurityFusion.h):
// fúze radar+CSI+ML, lepivý static filter, výběr zóny, pet immunity, kvalifikace
// pro ARMED a chování zóny. Poslední testy je napojují na AlarmFSM, aby se ověřil
// celý řetěz "snímek -> kvalifikace -> debounce -> PENDING/TRIGGERED".
// Run: pio test -e native -f test_security_fusion
#include <unity.h>
#include <vector>
#include "services/SecurityFusion.h"
#include "services/AlarmFSM.h"

void setUp() {}
void tearDown() {}

namespace {
struct Zone { uint16_t min_cm; uint16_t max_cm; bool enabled; };

FusionInputs in(bool radar, bool csi, bool ml, float score = 0.5f, float prob = 0.5f,
                unsigned long now = 1000) {
    FusionInputs i;
    i.radarSees = radar; i.csiSees = csi; i.mlSees = ml;
    i.csiScore = score; i.mlProb = prob; i.now = now;
    return i;
}
}  // namespace

// ---- zdroj fúze ----
void test_source_names_cover_all_bitmask_values() {
    const char* expected[8] = {"none", "radar", "csi", "radar+csi", "ml", "radar+ml", "csi+ml", "all"};
    for (uint8_t i = 0; i < 8; i++) TEST_ASSERT_EQUAL_STRING(expected[i], securityFusionSourceName(i));
    // Bity nad 0x7 (např. FUSION_CSI_STALE 0x08) se ignorují.
    TEST_ASSERT_EQUAL_STRING("radar", securityFusionSourceName(0x09));
}

// ---- pet immunity ----
void test_pet_immunity_zeroes_only_low_nonzero_energy() {
    TEST_ASSERT_EQUAL_UINT8(0, securityPetImmunity(5, 10));
    TEST_ASSERT_EQUAL_UINT8(10, securityPetImmunity(10, 10));  // rovno prahu projde
    TEST_ASSERT_EQUAL_UINT8(40, securityPetImmunity(40, 10));
    TEST_ASSERT_EQUAL_UINT8(0, securityPetImmunity(0, 10));
    TEST_ASSERT_EQUAL_UINT8(3, securityPetImmunity(3, 0));     // práh 0 = vypnuto
}

// ---- výběr zóny ----
void test_pick_zone_first_enabled_match_wins() {
    std::vector<Zone> z = {{0, 100, false}, {50, 150, true}, {120, 300, true}};
    TEST_ASSERT_EQUAL_INT(1, securityPickZone(z, 60));    // zóna 0 vypnutá
    TEST_ASSERT_EQUAL_INT(1, securityPickZone(z, 130));   // překryv: vyhrává první shoda
    TEST_ASSERT_EQUAL_INT(2, securityPickZone(z, 200));
    TEST_ASSERT_EQUAL_INT(-1, securityPickZone(z, 400));
}
void test_pick_zone_boundaries_inclusive_and_zero_distance() {
    std::vector<Zone> z = {{100, 200, true}};
    TEST_ASSERT_EQUAL_INT(0, securityPickZone(z, 100));
    TEST_ASSERT_EQUAL_INT(0, securityPickZone(z, 200));
    TEST_ASSERT_EQUAL_INT(-1, securityPickZone(z, 99));
    TEST_ASSERT_EQUAL_INT(-1, securityPickZone(z, 201));
    std::vector<Zone> z0 = {{0, 200, true}};
    TEST_ASSERT_EQUAL_INT(-1, securityPickZone(z0, 0));   // distance 0 = nic nevidí
}

// ---- static filter ----
void test_static_filter_engages_immediately_below_threshold() {
    StaticFilterState st;
    StaticFilterEvent ev = securityStaticFilterStep(st, true, 150, 5, 15, 5);
    TEST_ASSERT_EQUAL(StaticFilterEvent::TURNED_ON, ev);
    TEST_ASSERT_TRUE(st.filtered);
    // Opakované nízké energie už událost negenerují.
    TEST_ASSERT_EQUAL(StaticFilterEvent::NONE, securityStaticFilterStep(st, true, 150, 5, 15, 5));
}
void test_static_filter_single_spike_does_not_clear() {
    StaticFilterState st;
    securityStaticFilterStep(st, true, 150, 5, 15, 5);
    // Jeden snímek move=35 (reflector wobble) filtr neshodí.
    securityStaticFilterStep(st, true, 150, 35, 15, 5);
    TEST_ASSERT_TRUE(st.filtered);
    // A nízký snímek počítadlo vynuluje.
    securityStaticFilterStep(st, true, 150, 5, 15, 5);
    TEST_ASSERT_EQUAL_UINT8(0, st.moveFrames);
}
void test_static_filter_clears_after_sustained_move() {
    StaticFilterState st;
    securityStaticFilterStep(st, true, 150, 5, 15, 5);
    StaticFilterEvent last = StaticFilterEvent::NONE;
    for (int i = 0; i < 4; i++) {
        last = securityStaticFilterStep(st, true, 150, 40, 15, 5);
        TEST_ASSERT_TRUE(st.filtered);
        TEST_ASSERT_EQUAL(StaticFilterEvent::NONE, last);
    }
    last = securityStaticFilterStep(st, true, 150, 40, 15, 5);  // 5. po sobě jdoucí
    TEST_ASSERT_EQUAL(StaticFilterEvent::CLEARED, last);
    TEST_ASSERT_FALSE(st.filtered);
}
void test_static_filter_resets_when_leaving_zone_or_no_distance() {
    StaticFilterState st;
    securityStaticFilterStep(st, true, 150, 5, 15, 5);
    securityStaticFilterStep(st, false, 150, 5, 15, 5);  // mimo static zónu
    TEST_ASSERT_FALSE(st.filtered);
    securityStaticFilterStep(st, true, 150, 5, 15, 5);
    TEST_ASSERT_TRUE(st.filtered);
    securityStaticFilterStep(st, true, 0, 5, 15, 5);     // distance 0
    TEST_ASSERT_FALSE(st.filtered);
    TEST_ASSERT_EQUAL_UINT8(0, st.moveFrames);
}
void test_static_filter_move_counter_saturates() {
    StaticFilterState st;
    for (int i = 0; i < 300; i++) securityStaticFilterStep(st, true, 150, 40, 15, 5);
    TEST_ASSERT_EQUAL_UINT8(255, st.moveFrames);
    TEST_ASSERT_FALSE(st.filtered);
}

// ---- fúze ----
void test_fusion_radar_and_csi_agree_high_confidence() {
    FusionState s;
    securityFusionStep(s, in(true, true, false, 0.5f));
    TEST_ASSERT_TRUE(s.presence);
    TEST_ASSERT_EQUAL_UINT8(3, s.source);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 0.95f, s.confidence);
    // Score nad 1 se ořízne.
    securityFusionStep(s, in(true, true, false, 7.0f));
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 1.0f, s.confidence);
}
void test_fusion_triple_agreement_is_full_confidence() {
    FusionState s;
    securityFusionStep(s, in(true, true, true, 0.1f));
    TEST_ASSERT_EQUAL_UINT8(7, s.source);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, s.confidence);
}
void test_fusion_radar_only_ml_sides_with_radar() {
    FusionState s;
    s.suppressCount = 4;
    securityFusionStep(s, in(true, false, true, 0.0f, 0.8f));
    TEST_ASSERT_TRUE(s.presence);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 0.76f, s.confidence);
    TEST_ASSERT_EQUAL_UINT8(0, s.suppressCount);
}
void test_fusion_radar_suppressed_only_after_six_disagreeing_frames() {
    FusionState s;
    for (int i = 1; i <= 5; i++) {
        FusionResult r = securityFusionStep(s, in(true, false, false));
        TEST_ASSERT_TRUE(s.presence);
        TEST_ASSERT_EQUAL_FLOAT(0.5f, s.confidence);
        TEST_ASSERT_EQUAL(FusionNote::NONE, r.note);
    }
    FusionResult r = securityFusionStep(s, in(true, false, false));  // 6.
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.2f, s.confidence);
    TEST_ASSERT_EQUAL(FusionNote::RADAR_SUPPRESSED, r.note);
    // 7. už se nelogují, dokud počítadlo nedosáhne násobku 200.
    TEST_ASSERT_EQUAL(FusionNote::NONE, securityFusionStep(s, in(true, false, false)).note);
}
void test_fusion_suppress_counter_saturates_and_logs_every_200() {
    FusionState s;
    int notes = 0;
    for (int i = 0; i < 400; i++) {
        if (securityFusionStep(s, in(true, false, false)).note == FusionNote::RADAR_SUPPRESSED) notes++;
    }
    TEST_ASSERT_EQUAL_UINT8(255, s.suppressCount);
    TEST_ASSERT_EQUAL_INT(2, notes);   // na 6. a 200. snímku; 255 už nedělitelné 200
}
void test_fusion_agreement_resets_suppress_counter() {
    FusionState s;
    for (int i = 0; i < 5; i++) securityFusionStep(s, in(true, false, false));
    securityFusionStep(s, in(true, true, false));
    TEST_ASSERT_EQUAL_UINT8(0, s.suppressCount);
    securityFusionStep(s, in(true, false, false));
    TEST_ASSERT_TRUE(s.presence);   // počítá se znovu od 1
}
void test_fusion_csi_only_low_score_rejected() {
    FusionState s;
    FusionResult r = securityFusionStep(s, in(false, true, false, 0.39f));
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.1f, s.confidence);
    TEST_ASSERT_EQUAL(FusionNote::CSI_ONLY_REJECTED, r.note);
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)s.csiOnlyStart);
}
void test_fusion_csi_only_needs_three_second_hold() {
    FusionState s;
    FusionResult r = securityFusionStep(s, in(false, true, false, 0.8f, 0.0f, 10000));
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL(FusionNote::CSI_DEBOUNCE, r.note);
    TEST_ASSERT_EQUAL_UINT32(10000, (uint32_t)s.csiOnlyStart);
    r = securityFusionStep(s, in(false, true, false, 0.8f, 0.0f, 12999));
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_UINT32(2999, (uint32_t)r.csiOnlyDuration);
    r = securityFusionStep(s, in(false, true, false, 0.8f, 0.0f, 13000));
    TEST_ASSERT_TRUE(s.presence);
    TEST_ASSERT_EQUAL(FusionNote::CSI_HOLD, r.note);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 0.64f, s.confidence);  // 0.4 + 0.3*0.8
}
void test_fusion_csi_only_ml_concordance_shortens_hold_to_one_second() {
    FusionState s;
    // score pod 0.4, ale ML souhlasí => CSI-only se nezamítne a hold je 1000 ms
    securityFusionStep(s, in(false, true, true, 0.1f, 0.5f, 5000));
    TEST_ASSERT_FALSE(s.presence);
    FusionResult r = securityFusionStep(s, in(false, true, true, 0.1f, 0.5f, 6000));
    TEST_ASSERT_TRUE(s.presence);
    TEST_ASSERT_EQUAL_UINT32(1000, (uint32_t)r.holdMs);
    TEST_ASSERT_EQUAL_UINT8(6, s.source);
}
void test_fusion_csi_only_breathing_bonus_and_cap() {
    FusionState s;
    FusionInputs i = in(false, true, false, 0.5f, 0.0f, 1000);  // now=0 by byl sentinel "nezačato"
    i.csiBreathing = 0.2f;
    securityFusionStep(s, i);          // start
    i.now = 4000;
    securityFusionStep(s, i);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 0.4f + 0.15f + 0.1f, s.confidence);
    // strop 1.0
    FusionState s2;
    FusionInputs j = in(false, true, true, 5.0f, 1.0f, 1000);
    j.csiBreathing = 0.5f;
    securityFusionStep(s2, j);
    j.now = 2000;
    securityFusionStep(s2, j);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, s2.confidence);
}
void test_fusion_csi_only_timer_resets_when_csi_drops() {
    FusionState s;
    securityFusionStep(s, in(false, true, false, 0.8f, 0.0f, 1000));
    TEST_ASSERT_EQUAL_UINT32(1000, (uint32_t)s.csiOnlyStart);
    securityFusionStep(s, in(false, false, false));
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)s.csiOnlyStart);
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, s.confidence);
}
void test_fusion_ml_only_needs_probability_above_threshold_plus_margin() {
    FusionState s;
    FusionInputs i = in(false, false, true, 0.0f, 0.69f);
    i.mlThreshold = 0.5f;
    FusionResult r = securityFusionStep(s, i);
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.1f, s.confidence);
    TEST_ASSERT_EQUAL(FusionNote::NONE, r.note);
    i.mlProb = 0.9f;
    r = securityFusionStep(s, i);
    TEST_ASSERT_TRUE(s.presence);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 0.27f, s.confidence);
    TEST_ASSERT_EQUAL(FusionNote::ML_ONLY, r.note);
    TEST_ASSERT_EQUAL_UINT8(4, s.source);
}
void test_fusion_nothing_seen_resets_everything() {
    FusionState s;
    s.presence = true; s.confidence = 0.9f; s.suppressCount = 9; s.csiOnlyStart = 77;
    securityFusionStep(s, in(false, false, false));
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, s.confidence);
    TEST_ASSERT_EQUAL_UINT8(0, s.suppressCount);
    TEST_ASSERT_EQUAL_UINT8(0, s.source);
}
void test_fusion_radar_only_fallback() {
    FusionState s;
    securityFusionRadarOnly(s, true);
    TEST_ASSERT_TRUE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.7f, s.confidence);
    TEST_ASSERT_EQUAL_UINT8(1, s.source);
    securityFusionRadarOnly(s, false);
    TEST_ASSERT_FALSE(s.presence);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, s.confidence);
    TEST_ASSERT_EQUAL_UINT8(0, s.source);
}

// ---- kvalifikace pro ARMED ----
void test_radar_qualifies_on_either_energy_at_threshold() {
    ArmedQualify q = securityArmedQualifies(150, false, 15, 0, 15, false, 0);
    TEST_ASSERT_TRUE(q.radarQualifies);
    q = securityArmedQualifies(150, false, 0, 15, 15, false, 0);
    TEST_ASSERT_TRUE(q.radarQualifies);
    q = securityArmedQualifies(150, false, 14, 14, 15, false, 0);
    TEST_ASSERT_FALSE(q.radarQualifies);
}
void test_radar_does_not_qualify_without_distance_or_when_static_filtered() {
    TEST_ASSERT_FALSE(securityArmedQualifies(0, false, 90, 90, 15, false, 0).radarQualifies);
    TEST_ASSERT_FALSE(securityArmedQualifies(150, true, 90, 90, 15, false, 0).radarQualifies);
}
void test_csi_only_qualifies_with_and_without_ml() {
    // Regrese: source 6 (csi+ml) dřív blokoval CSI-only trigger (== 2).
    TEST_ASSERT_TRUE(securityArmedQualifies(0, false, 0, 0, 15, true, 2).csiOnlyQualifies);
    TEST_ASSERT_TRUE(securityArmedQualifies(0, false, 0, 0, 15, true, 6).csiOnlyQualifies);
}
void test_csi_only_requires_presence_and_no_radar_bit() {
    TEST_ASSERT_FALSE(securityArmedQualifies(0, false, 0, 0, 15, false, 2).csiOnlyQualifies);
    TEST_ASSERT_FALSE(securityArmedQualifies(0, false, 0, 0, 15, true, 3).csiOnlyQualifies);  // radar+csi
    TEST_ASSERT_FALSE(securityArmedQualifies(0, false, 0, 0, 15, true, 4).csiOnlyQualifies);  // jen ML
    // Qualifying radar má přednost před CSI-only.
    ArmedQualify q = securityArmedQualifies(150, false, 40, 0, 15, true, 2);
    TEST_ASSERT_TRUE(q.radarQualifies);
    TEST_ASSERT_FALSE(q.csiOnlyQualifies);
}

// ---- chování zóny ----
void test_resolve_behavior_zone_and_prev_path_override() {
    TEST_ASSERT_EQUAL_UINT8(0, securityResolveBehavior(false, 3, false, false));  // mimo zónu
    TEST_ASSERT_EQUAL_UINT8(2, securityResolveBehavior(true, 2, false, false));
    TEST_ASSERT_EQUAL_UINT8(1, securityResolveBehavior(true, 1, false, false));
    TEST_ASSERT_EQUAL_UINT8(1, securityResolveBehavior(true, 0, true, false));    // špatná cesta
    TEST_ASSERT_EQUAL_UINT8(2, securityResolveBehavior(true, 2, true, false));    // jen behavior 0 se přepisuje
}
void test_resolve_behavior_csi_only_always_entry_delay() {
    TEST_ASSERT_EQUAL_UINT8(0, securityResolveBehavior(true, 1, false, true));
    TEST_ASSERT_EQUAL_UINT8(0, securityResolveBehavior(false, 0, false, true));
}

// ---- řetěz snímek -> AlarmFSM ----
static MotionEvent feedArmedFrame(AlarmFSM& fsm, FusionState& fs, bool radar, bool csi, bool ml,
                                  uint16_t dist, uint8_t mov, uint8_t stat, unsigned long now,
                                  float score = 0.8f) {
    securityFusionStep(fs, in(radar, csi, ml, score, 0.5f, now));
    ArmedQualify q = securityArmedQualifies(dist, false, mov, stat, 15, fs.presence, fs.source);
    bool qualifies = fsm.state() == AlarmState::ARMED && (q.radarQualifies || q.csiOnlyQualifies);
    uint8_t behavior = securityResolveBehavior(false, 0, false, q.csiOnlyQualifies);
    return fsm.reportMotion(qualifies, behavior, now);
}

void test_chain_radar_and_csi_trigger_after_debounce() {
    AlarmFSM fsm; fsm.entryDelayMs = 5000; fsm.debounceFrames = 3;
    fsm.arm(true, 0);
    FusionState fs;
    TEST_ASSERT_EQUAL(MotionEvent::NONE, feedArmedFrame(fsm, fs, true, true, false, 150, 40, 0, 100));
    TEST_ASSERT_EQUAL(MotionEvent::NONE, feedArmedFrame(fsm, fs, true, true, false, 150, 40, 0, 150));
    MotionEvent ev = feedArmedFrame(fsm, fs, true, true, false, 150, 40, 0, 200);
    TEST_ASSERT_TRUE(ev == MotionEvent::PENDING_STARTED || ev == MotionEvent::TRIGGERED_IMMEDIATE);
}
void test_chain_one_frame_dropout_resets_debounce() {
    AlarmFSM fsm; fsm.entryDelayMs = 5000; fsm.debounceFrames = 3;
    fsm.arm(true, 0);
    FusionState fs;
    feedArmedFrame(fsm, fs, true, true, false, 150, 40, 0, 100);
    feedArmedFrame(fsm, fs, true, true, false, 150, 40, 0, 150);
    feedArmedFrame(fsm, fs, false, false, false, 0, 0, 0, 200);   // výpadek
    TEST_ASSERT_EQUAL_UINT8(0, fsm.debounceCount());
    TEST_ASSERT_EQUAL(MotionEvent::NONE, feedArmedFrame(fsm, fs, true, true, false, 150, 40, 0, 250));
    TEST_ASSERT_EQUAL(AlarmState::ARMED, fsm.state());
}
void test_chain_csi_only_with_ml_can_trigger_after_hold() {
    AlarmFSM fsm; fsm.entryDelayMs = 5000; fsm.debounceFrames = 2;
    fsm.arm(true, 0);
    FusionState fs;
    // ML souhlasí => hold 1000 ms. Do té doby fúze nepotvrdí přítomnost, tj. žádný trigger.
    MotionEvent ev = feedArmedFrame(fsm, fs, false, true, true, 0, 0, 0, 10000);
    TEST_ASSERT_EQUAL(MotionEvent::NONE, ev);
    ev = feedArmedFrame(fsm, fs, false, true, true, 0, 0, 0, 10500);
    TEST_ASSERT_EQUAL(MotionEvent::NONE, ev);
    ev = feedArmedFrame(fsm, fs, false, true, true, 0, 0, 0, 11000);   // hold splněn, 1. kvalifikující
    TEST_ASSERT_EQUAL(MotionEvent::NONE, ev);
    ev = feedArmedFrame(fsm, fs, false, true, true, 0, 0, 0, 11050);   // 2. => debounce hotov
    TEST_ASSERT_EQUAL(MotionEvent::PENDING_STARTED, ev);               // CSI-only = vždy entry delay
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_source_names_cover_all_bitmask_values);
    RUN_TEST(test_pet_immunity_zeroes_only_low_nonzero_energy);
    RUN_TEST(test_pick_zone_first_enabled_match_wins);
    RUN_TEST(test_pick_zone_boundaries_inclusive_and_zero_distance);
    RUN_TEST(test_static_filter_engages_immediately_below_threshold);
    RUN_TEST(test_static_filter_single_spike_does_not_clear);
    RUN_TEST(test_static_filter_clears_after_sustained_move);
    RUN_TEST(test_static_filter_resets_when_leaving_zone_or_no_distance);
    RUN_TEST(test_static_filter_move_counter_saturates);
    RUN_TEST(test_fusion_radar_and_csi_agree_high_confidence);
    RUN_TEST(test_fusion_triple_agreement_is_full_confidence);
    RUN_TEST(test_fusion_radar_only_ml_sides_with_radar);
    RUN_TEST(test_fusion_radar_suppressed_only_after_six_disagreeing_frames);
    RUN_TEST(test_fusion_suppress_counter_saturates_and_logs_every_200);
    RUN_TEST(test_fusion_agreement_resets_suppress_counter);
    RUN_TEST(test_fusion_csi_only_low_score_rejected);
    RUN_TEST(test_fusion_csi_only_needs_three_second_hold);
    RUN_TEST(test_fusion_csi_only_ml_concordance_shortens_hold_to_one_second);
    RUN_TEST(test_fusion_csi_only_breathing_bonus_and_cap);
    RUN_TEST(test_fusion_csi_only_timer_resets_when_csi_drops);
    RUN_TEST(test_fusion_ml_only_needs_probability_above_threshold_plus_margin);
    RUN_TEST(test_fusion_nothing_seen_resets_everything);
    RUN_TEST(test_fusion_radar_only_fallback);
    RUN_TEST(test_radar_qualifies_on_either_energy_at_threshold);
    RUN_TEST(test_radar_does_not_qualify_without_distance_or_when_static_filtered);
    RUN_TEST(test_csi_only_qualifies_with_and_without_ml);
    RUN_TEST(test_csi_only_requires_presence_and_no_radar_bit);
    RUN_TEST(test_resolve_behavior_zone_and_prev_path_override);
    RUN_TEST(test_resolve_behavior_csi_only_always_entry_delay);
    RUN_TEST(test_chain_radar_and_csi_trigger_after_debounce);
    RUN_TEST(test_chain_one_frame_dropout_resets_debounce);
    RUN_TEST(test_chain_csi_only_with_ml_can_trigger_after_hold);
    return UNITY_END();
}
