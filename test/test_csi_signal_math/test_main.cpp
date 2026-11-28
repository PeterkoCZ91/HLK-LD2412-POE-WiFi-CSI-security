// Nativní testy signálové/rozhodovací logiky CSIService (services/CsiSignalMath.h):
// normalizace HT20 paketů, medián + Hampel, NBVI maska, klouzavé okno variance,
// N/M vyhlazení s hysterezí (křížová kontrola proti CsiShadowDetector), dýchací
// hold, kompozitní skóre a dýchací bandpass.
// Run: pio test -e native -f test_csi_signal_math
#include <unity.h>
#include <cmath>
#include <cstdlib>
#include <vector>
#include "services/CsiSignalMath.h"
#include "services/CsiShadowDetector.h"

void setUp() {}
void tearDown() {}

// ---- normalizace paketu ----
void test_normalize_standard_length_passes_through_same_buffer() {
    int8_t in[128]; for (int i = 0; i < 128; i++) in[i] = (int8_t)i;
    int8_t out[128] = {0};
    TEST_ASSERT_TRUE(csiNormalizeHt20(in, 128, out) == in);
}
void test_normalize_stbc_double_averages_pairs() {
    int8_t in[256];
    for (int i = 0; i < 128; i++) { in[i] = 10; in[i + 128] = 20; }
    in[3] = -100; in[131] = -50;          // záporné: (-150)/2 = -75
    in[4] = 127; in[132] = 126;           // 253/2 = 126 (celočíselně)
    int8_t out[128];
    const int8_t* r = csiNormalizeHt20(in, 256, out);
    TEST_ASSERT_TRUE(r == out);
    TEST_ASSERT_EQUAL_INT8(15, out[0]);
    TEST_ASSERT_EQUAL_INT8(-75, out[3]);
    TEST_ASSERT_EQUAL_INT8(126, out[4]);
}
void test_normalize_short_packet_gets_left_guard_padding() {
    int8_t in[114]; for (int i = 0; i < 114; i++) in[i] = (int8_t)(i + 1);
    int8_t out[128]; for (int i = 0; i < 128; i++) out[i] = 55;   // smaže se
    const int8_t* r = csiNormalizeHt20(in, 114, out);
    TEST_ASSERT_TRUE(r == out);
    for (int i = 0; i < 8; i++) TEST_ASSERT_EQUAL_INT8(0, out[i]);
    TEST_ASSERT_EQUAL_INT8(1, out[8]);
    TEST_ASSERT_EQUAL_INT8(114, out[8 + 113]);
    for (int i = 122; i < 128; i++) TEST_ASSERT_EQUAL_INT8(0, out[i]);
}
void test_normalize_rejects_other_lengths() {
    int8_t in[300] = {0}; int8_t out[128];
    const int lens[] = {0, 1, 57, 113, 115, 127, 129, 192, 255, 257, 300};
    for (int len : lens) TEST_ASSERT_NULL(csiNormalizeHt20(in, len, out));
}

// ---- medián / Hampel ----
void test_median_odd_even_empty() {
    float a[] = {5, 1, 3};
    TEST_ASSERT_EQUAL_FLOAT(3.0f, csiMedian(a, 3));
    float b[] = {4, 1, 3, 2};
    TEST_ASSERT_EQUAL_FLOAT(2.5f, csiMedian(b, 4));
    TEST_ASSERT_EQUAL_FLOAT(0.0f, csiMedian(a, 0));
}
void test_hampel_passes_value_below_three_samples() {
    float buf[11] = {1.0f, 100.0f};
    TEST_ASSERT_EQUAL_FLOAT(999.0f, csiHampelFilter(buf, 2, 999.0f, 5.0f, 1.4826f));
}
void test_hampel_replaces_outlier_with_median_keeps_normal() {
    float buf[11] = {1.0f, 1.1f, 0.9f, 1.05f, 0.95f, 1.0f, 1.02f};
    // normální hodnota projde beze změny
    TEST_ASSERT_EQUAL_FLOAT(1.03f, csiHampelFilter(buf, 7, 1.03f, 5.0f, 1.4826f));
    // outlier => medián bufferu (1.0)
    TEST_ASSERT_EQUAL_FLOAT(1.0f, csiHampelFilter(buf, 7, 50.0f, 5.0f, 1.4826f));
}
void test_hampel_does_not_modify_input_buffer() {
    float buf[11] = {3, 1, 2};
    csiHampelFilter(buf, 3, 10.0f, 5.0f, 1.4826f);
    TEST_ASSERT_EQUAL_FLOAT(3.0f, buf[0]);
    TEST_ASSERT_EQUAL_FLOAT(1.0f, buf[1]);
    TEST_ASSERT_EQUAL_FLOAT(2.0f, buf[2]);
}
void test_hampel_zero_mad_flat_signal_rejects_any_deviation() {
    // MAD=0 => práh 0: jakákoli odchylka od mediánu se nahradí mediánem.
    float buf[11] = {2, 2, 2, 2};
    TEST_ASSERT_EQUAL_FLOAT(2.0f, csiHampelFilter(buf, 4, 2.5f, 5.0f, 1.4826f));
    TEST_ASSERT_EQUAL_FLOAT(2.0f, csiHampelFilter(buf, 4, 2.0f, 5.0f, 1.4826f));
}

// ---- NBVI maska ----
void test_nbvi_selects_k_most_stable() {
    float scores[12] = {0.9f, 0.1f, 0.5f, 0.2f, 0.8f, 0.3f, 0.7f, 0.4f, 0.6f, 1.0f, 0.15f, 0.25f};
    uint8_t mask[12];
    uint8_t active = csiNbviSelectMask(scores, 12, 4, mask);
    TEST_ASSERT_EQUAL_UINT8(4, active);
    // nejnižší 4: 0.1 (1), 0.15 (10), 0.2 (3), 0.25 (11)
    const uint8_t expected[12] = {0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1};
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, mask, 12);
}
// Charakterizace stávajícího chování (NEmění se): při shodě na cutoff se aktivní
// berou v pořadí indexů a strop k může vytlačit i nejstabilnější subcarrier s
// vyšším indexem (zde index 4 se skórem 0.1). Na reálných float CV jsou přesné
// shody velmi nepravděpodobné, proto se to neopravuje.
void test_nbvi_ties_at_cutoff_capped_at_k_in_index_order() {
    float scores[6] = {0.5f, 0.5f, 0.5f, 0.5f, 0.1f, 0.5f};
    uint8_t mask[6];
    uint8_t active = csiNbviSelectMask(scores, 6, 3, mask);
    TEST_ASSERT_EQUAL_UINT8(3, active);
    const uint8_t expected[6] = {1, 1, 1, 0, 0, 0};   // první tři shody v pořadí indexů
    TEST_ASSERT_EQUAL_UINT8_ARRAY(expected, mask, 6);
}
void test_nbvi_k_larger_than_numAmps_selects_all() {
    float scores[3] = {0.3f, 0.2f, 0.1f};
    uint8_t mask[3];
    TEST_ASSERT_EQUAL_UINT8(3, csiNbviSelectMask(scores, 3, 8, mask));
    for (int i = 0; i < 3; i++) TEST_ASSERT_EQUAL_UINT8(1, mask[i]);
}

// ---- klouzavé okno variance ----
namespace {
struct Win {
    std::vector<float> buf; uint16_t idx = 0, cnt = 0, window; float mean = 0, m2 = 0, var = 0;
    explicit Win(uint16_t w) : buf(w, 0.0f), window(w) {}
    void push(float v) { csiSlidingVariancePush(buf.data(), idx, cnt, window, mean, m2, var, v); }
};
float directVariance(const std::vector<float>& v) {
    double m = 0; for (float x : v) m += x; m /= v.size();
    double s = 0; for (float x : v) s += (x - m) * (x - m);
    return (float)(s / v.size());
}
}  // namespace

void test_variance_is_zero_until_window_full() {
    Win w(5);
    for (int i = 0; i < 4; i++) { w.push((float)i); TEST_ASSERT_EQUAL_FLOAT(0.0f, w.var); }
    w.push(4.0f);
    TEST_ASSERT_FLOAT_WITHIN(1e-5f, 2.0f, w.var);   // var{0..4} = 2
}
void test_variance_matches_direct_computation_over_sliding_window() {
    srand(12345);
    Win w(20);
    std::vector<float> all;
    for (int i = 0; i < 500; i++) {
        float v = (float)(rand() % 1000) / 1000.0f * (1.0f + (i % 7));
        all.push_back(v);
        w.push(v);
        if (all.size() >= 20) {
            std::vector<float> tail(all.end() - 20, all.end());
            TEST_ASSERT_FLOAT_WITHIN(1e-3f, directVariance(tail), w.var);
        }
    }
}
void test_variance_of_constant_signal_is_zero_and_never_negative() {
    Win w(10);
    for (int i = 0; i < 200; i++) { w.push(0.37f); TEST_ASSERT_TRUE(w.var >= 0.0f); }
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 0.0f, w.var);
}
void test_variance_index_wraps_and_overwrites_oldest() {
    Win w(3);
    w.push(1); w.push(2); w.push(3);
    TEST_ASSERT_EQUAL_UINT16(0, w.idx);
    w.push(10);
    TEST_ASSERT_EQUAL_FLOAT(10.0f, w.buf[0]);
    TEST_ASSERT_EQUAL_UINT16(1, w.idx);
    TEST_ASSERT_EQUAL_UINT16(3, w.cnt);
}

// ---- N/M vyhlazení ----
static CsiMotionVote vote(bool motion, float var, float thr, uint8_t& h, uint8_t& c, float hys = 0.5f) {
    return csiMotionVoteStep(motion, var, thr, hys, h, c, 6, 4, 5);
}
void test_vote_enter_requires_four_of_six() {
    uint8_t h = 0, c = 0; bool motion = false;
    for (int i = 0; i < 3; i++) {
        CsiMotionVote r = vote(motion, 2.0f, 1.0f, h, c);
        TEST_ASSERT_TRUE(r.rawMotion);
        TEST_ASSERT_FALSE(r.detectorMotion);
    }
    CsiMotionVote r = vote(motion, 2.0f, 1.0f, h, c);   // 4. hlas
    TEST_ASSERT_TRUE(r.detectorMotion);
    TEST_ASSERT_EQUAL_UINT8(4, r.motionCount);
}
void test_vote_enter_threshold_is_strictly_greater() {
    uint8_t h = 0, c = 0;
    for (int i = 0; i < 6; i++) {
        CsiMotionVote r = vote(false, 1.0f, 1.0f, h, c);   // variance == práh
        TEST_ASSERT_FALSE(r.rawMotion);
    }
}
void test_vote_exit_uses_hysteresis_level_inclusive() {
    uint8_t h = 0, c = 0;
    // V MOTION stačí variance >= thr*hys (0.5) k hlasu pro pohyb.
    CsiMotionVote r = vote(true, 0.5f, 1.0f, h, c);
    TEST_ASSERT_TRUE(r.rawMotion);
    r = vote(true, 0.49f, 1.0f, h, c);
    TEST_ASSERT_FALSE(r.rawMotion);
}
void test_vote_exit_requires_five_idle_of_six() {
    uint8_t h = 0, c = 0;
    // naplnit historii pohybem
    for (int i = 0; i < 6; i++) vote(true, 2.0f, 1.0f, h, c);
    for (int i = 0; i < 4; i++) {
        CsiMotionVote r = vote(true, 0.0f, 1.0f, h, c);
        TEST_ASSERT_TRUE(r.detectorMotion);   // 4 klidové hlasy jen nestačí
    }
    CsiMotionVote r = vote(true, 0.0f, 1.0f, h, c);   // 5. klidový
    TEST_ASSERT_FALSE(r.detectorMotion);
}
void test_vote_no_decision_before_enough_samples() {
    uint8_t h = 0, c = 0;
    CsiMotionVote r = vote(false, 5.0f, 1.0f, h, c);
    TEST_ASSERT_EQUAL_UINT8(1, c);
    TEST_ASSERT_FALSE(r.detectorMotion);
    // V MOTION s jediným klidovým hlasem se nevystoupí (count < exit).
    uint8_t h2 = 0, c2 = 0;
    r = vote(true, 0.0f, 1.0f, h2, c2);
    TEST_ASSERT_TRUE(r.detectorMotion);
}
void test_vote_matches_shadow_detector_on_random_input() {
    // Shadow je zrcadlo téže logiky; musí dávat shodný verdikt na libovolném vstupu.
    srand(777);
    CsiShadowDetector shadow;
    uint8_t h = 0, c = 0; bool motion = false;
    for (int i = 0; i < 5000; i++) {
        float var = (float)(rand() % 300) / 100.0f;
        CsiMotionVote r = csiMotionVoteStep(motion, var, 1.0f, 0.5f, h, c, 6, 4, 5);
        motion = r.detectorMotion;
        TEST_ASSERT_EQUAL(shadow.update(var, 1.0f, 0.5f), motion);
    }
}

// ---- dýchací hold ----
void test_breath_hold_needs_both_conditions() {
    TEST_ASSERT_TRUE(csiBreathHoldActive(0.5f, 0.2f, 0.4f, 0.2f));
    TEST_ASSERT_FALSE(csiBreathHoldActive(0.4f, 0.2f, 0.4f, 0.2f));   // breath == 2x (ostře >)
    TEST_ASSERT_FALSE(csiBreathHoldActive(0.5f, 0.2f, 0.3f, 0.2f));   // fáze == 1.5x
    TEST_ASSERT_FALSE(csiBreathHoldActive(0.0f, 0.2f, 1.0f, 0.2f));
}

// ---- kompozitní skóre ----
void test_composite_is_zero_before_idle_baseline() {
    TEST_ASSERT_EQUAL_FLOAT(0.0f, csiCompositeScore(false, 5, 1, 5, 1, 5, 5));
}
void test_composite_weights_and_floor_at_zero() {
    // turbDev=(1.5-1)/1=0.5, phaseDev=(0.3-0.2)/0.2=0.5, ratio=0.1, breath=0.2
    float s = csiCompositeScore(true, 1.5f, 1.0f, 0.3f, 0.2f, 0.1f, 0.2f);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 0.35f * 0.5f + 0.25f * 0.5f + 0.2f * 0.1f + 0.2f * 0.2f, s);
    // Pokles pod baseline se nezapočítává záporně.
    float lo = csiCompositeScore(true, 0.5f, 1.0f, 0.1f, 0.2f, 0.0f, 0.0f);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, lo);
}
void test_composite_ignores_deviation_when_idle_baseline_degenerate() {
    float s = csiCompositeScore(true, 9.0f, 0.0f, 9.0f, 0.0f, 0.1f, 0.1f);
    TEST_ASSERT_FLOAT_WITHIN(1e-6f, 0.2f * 0.1f + 0.2f * 0.1f, s);
}

// ---- dýchací bandpass ----
namespace {
struct BF { float hp_x_prev = 0, hp_y_prev = 0, lp_x_prev = 0, lp_y_prev = 0, energy = 0; bool initialized = false; };
constexpr float HP_B0 = 0.99749f, HP_A1 = -0.99498f, LP_B0 = 0.01850f, LP_A1 = -0.96300f, ALPHA = 0.00333f;
}
void test_breath_filter_first_sample_only_initializes() {
    BF f;
    csiBreathFilterStep(f, 100.0f, HP_B0, HP_A1, LP_B0, LP_A1, ALPHA);
    TEST_ASSERT_TRUE(f.initialized);
    TEST_ASSERT_EQUAL_FLOAT(100.0f, f.hp_x_prev);
    TEST_ASSERT_EQUAL_FLOAT(0.0f, f.energy);
}
void test_breath_filter_rejects_dc_and_passes_slow_oscillation() {
    BF dc;
    for (int i = 0; i < 3000; i++) csiBreathFilterStep(dc, 50.0f, HP_B0, HP_A1, LP_B0, LP_A1, ALPHA);
    TEST_ASSERT_TRUE(dc.energy < 1e-6f);   // konstantní amplituda = žádný dech

    BF osc;
    for (int i = 0; i < 3000; i++) {
        float t = (float)i / 100.0f;   // ~100 Hz, 0.3 Hz sinus (dýchání)
        csiBreathFilterStep(osc, 50.0f + 5.0f * sinf(2.0f * (float)M_PI * 0.3f * t),
                            HP_B0, HP_A1, LP_B0, LP_A1, ALPHA);
    }
    TEST_ASSERT_TRUE(osc.energy > dc.energy * 1000.0f + 1e-6f);
    TEST_ASSERT_TRUE(sqrtf(osc.energy) > 0.01f);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_normalize_standard_length_passes_through_same_buffer);
    RUN_TEST(test_normalize_stbc_double_averages_pairs);
    RUN_TEST(test_normalize_short_packet_gets_left_guard_padding);
    RUN_TEST(test_normalize_rejects_other_lengths);
    RUN_TEST(test_median_odd_even_empty);
    RUN_TEST(test_hampel_passes_value_below_three_samples);
    RUN_TEST(test_hampel_replaces_outlier_with_median_keeps_normal);
    RUN_TEST(test_hampel_does_not_modify_input_buffer);
    RUN_TEST(test_hampel_zero_mad_flat_signal_rejects_any_deviation);
    RUN_TEST(test_nbvi_selects_k_most_stable);
    RUN_TEST(test_nbvi_ties_at_cutoff_capped_at_k_in_index_order);
    RUN_TEST(test_nbvi_k_larger_than_numAmps_selects_all);
    RUN_TEST(test_variance_is_zero_until_window_full);
    RUN_TEST(test_variance_matches_direct_computation_over_sliding_window);
    RUN_TEST(test_variance_of_constant_signal_is_zero_and_never_negative);
    RUN_TEST(test_variance_index_wraps_and_overwrites_oldest);
    RUN_TEST(test_vote_enter_requires_four_of_six);
    RUN_TEST(test_vote_enter_threshold_is_strictly_greater);
    RUN_TEST(test_vote_exit_uses_hysteresis_level_inclusive);
    RUN_TEST(test_vote_exit_requires_five_idle_of_six);
    RUN_TEST(test_vote_no_decision_before_enough_samples);
    RUN_TEST(test_vote_matches_shadow_detector_on_random_input);
    RUN_TEST(test_breath_hold_needs_both_conditions);
    RUN_TEST(test_composite_is_zero_before_idle_baseline);
    RUN_TEST(test_composite_weights_and_floor_at_zero);
    RUN_TEST(test_composite_ignores_deviation_when_idle_baseline_degenerate);
    RUN_TEST(test_breath_filter_first_sample_only_initializes);
    RUN_TEST(test_breath_filter_rejects_dc_and_passes_slow_oscillation);
    return UNITY_END();
}
