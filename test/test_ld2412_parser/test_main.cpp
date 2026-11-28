// Nativní testy parsování rámců LD2412 — reálná lib/LD2412_Extended/src/LD2412.cpp
// proti host stubům (test/test_mqtt_offline_buffer/stubs: Arduino.h s řiditelným
// millis() a Stream). Pokrývá: platný rámec, resync po smetí, špatný footer/délku,
// rámec rozdělený do více čtení, refresh threshold, přetečení ring bufferu,
// přechody UART stavů a health score.
// Run: pio test -e native -f test_ld2412_parser
#include <unity.h>
#include <vector>
#include "../../lib/LD2412_Extended/src/LD2412.cpp"

static Stream* g_stream;
static LD2412* g_radar;

void setUp() {
    g_stubMillis = 1000;
    g_stream = new Stream();
    g_radar = new LD2412(*g_stream);
}
void tearDown() { delete g_radar; delete g_stream; }

// Základní datový rámec (21 B): F4F3F2F1 | len=11 | 02 AA | state | movDist(2) | movEn |
// statDist(2) | statEn | 55 00 | F8F7F6F5
static std::vector<uint8_t> basicFrame(uint8_t state, uint16_t movDist, uint8_t movEn,
                                       uint16_t statDist, uint8_t statEn) {
    return {0xF4, 0xF3, 0xF2, 0xF1, 0x0B, 0x00, 0x02, 0xAA, state,
            (uint8_t)(movDist & 0xFF), (uint8_t)(movDist >> 8), movEn,
            (uint8_t)(statDist & 0xFF), (uint8_t)(statDist >> 8), statEn,
            0x55, 0x00, 0xF8, 0xF7, 0xF6, 0xF5};
}
// Knihovna přejde z DISCONNECTED do WAITING_SYNC, jen když available() > 0 PO
// vyprázdnění bufferu (tj. data přicházejí průběžně, jako na reálném UARTu).
// Jeden bajt "dorazí během pollingu" -> umožní přechod do RUNNING.
static void startSync() { g_stream->pending.push_back(0x00); }
static void feed(const std::vector<uint8_t>& bytes) {
    for (uint8_t b : bytes) g_stream->rx.push_back(b);
}

void test_valid_frame_is_decoded_into_snapshot() {
    feed(basicFrame(3, 150, 40, 300, 25));
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(3, s.state);
    TEST_ASSERT_EQUAL_INT(150, s.movingDistance);
    TEST_ASSERT_EQUAL_INT(40, s.movingEnergy);
    TEST_ASSERT_EQUAL_INT(300, s.staticDistance);
    TEST_ASSERT_EQUAL_INT(25, s.staticEnergy);
    TEST_ASSERT_EQUAL_UINT32(1, g_radar->getStatistics().validFrames);
    TEST_ASSERT_EQUAL_UINT32(21, g_radar->getStatistics().bytesReceived);
}
void test_distances_use_little_endian_16bit() {
    feed(basicFrame(1, 0x0258, 10, 0x0102, 5));   // 600 a 258
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_EQUAL_INT(600, s.movingDistance);
    TEST_ASSERT_EQUAL_INT(258, s.staticDistance);
}
void test_no_data_gives_invalid_snapshot() {
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_EQUAL_INT(-1, s.state);
    TEST_ASSERT_EQUAL_UINT32(0, g_radar->getStatistics().validFrames);
}
void test_garbage_before_header_is_skipped_and_counted() {
    feed({0x00, 0x11, 0x22, 0x33, 0x44});
    feed(basicFrame(2, 0, 0, 200, 30));
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(2, s.state);
    TEST_ASSERT_EQUAL_INT(200, s.staticDistance);
    TEST_ASSERT_EQUAL_UINT32(5, g_radar->getStatistics().resyncCount);
    TEST_ASSERT_EQUAL_UINT32(1, g_radar->getStatistics().validFrames);
}
void test_partial_header_then_restart_resyncs() {
    // F4 F3 (napůl hlavičky) a hned nová hlavička: F4 se vezme jako začátek znovu.
    feed({0xF4, 0xF3, 0xF4});
    feed(basicFrame(1, 100, 50, 0, 0));
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(100, s.movingDistance);
}
void test_bad_footer_is_rejected_and_next_frame_still_parses() {
    std::vector<uint8_t> bad = basicFrame(1, 111, 10, 0, 0);
    bad[20] = 0x00;                                  // poškozený footer
    feed(bad);
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_EQUAL_UINT32(1, g_radar->getStatistics().invalidFrames);
    TEST_ASSERT_EQUAL_UINT32(0, g_radar->getStatistics().validFrames);

    g_stubMillis += 100;
    feed(basicFrame(1, 222, 10, 0, 0));
    s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(222, s.movingDistance);
}
void test_oversized_length_field_is_rejected() {
    std::vector<uint8_t> bad = basicFrame(1, 111, 10, 0, 0);
    bad[4] = 0xFF; bad[5] = 0x00;                    // délka 255 > buffer
    feed(bad);
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_TRUE(g_radar->getStatistics().invalidFrames >= 1);
}
void test_too_small_length_field_is_rejected() {
    std::vector<uint8_t> bad = basicFrame(1, 111, 10, 0, 0);
    bad[4] = 0x04; bad[5] = 0x00;                    // < 5
    feed(bad);
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_FALSE(s.valid);
    TEST_ASSERT_TRUE(g_radar->getStatistics().invalidFrames >= 1);
}
void test_frame_split_across_reads_is_assembled() {
    std::vector<uint8_t> f = basicFrame(3, 123, 33, 321, 22);
    feed(std::vector<uint8_t>(f.begin(), f.begin() + 9));
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_FALSE(s.valid);                      // zatím neúplný
    g_stubMillis += 20;
    feed(std::vector<uint8_t>(f.begin() + 9, f.end()));
    s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(123, s.movingDistance);
    TEST_ASSERT_EQUAL_INT(22, s.staticEnergy);
    TEST_ASSERT_EQUAL_UINT32(1, g_radar->getStatistics().validFrames);
}
void test_two_frames_in_one_read_last_wins() {
    feed(basicFrame(1, 100, 10, 0, 0));
    feed(basicFrame(1, 200, 20, 0, 0));
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(200, s.movingDistance);
    TEST_ASSERT_EQUAL_UINT32(2, g_radar->getStatistics().validFrames);
}
void test_refresh_threshold_returns_cached_snapshot_without_reading() {
    feed(basicFrame(1, 100, 10, 0, 0));
    g_radar->readSnapshot();
    // Do 5 ms od posledního rámce se nic nečte (data zůstanou ve streamu).
    feed(basicFrame(1, 999, 10, 0, 0));
    g_stubMillis += 3;
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(100, s.movingDistance);
    TEST_ASSERT_EQUAL_UINT32(1, g_radar->getStatistics().validFrames);
    g_stubMillis += 10;
    s = g_radar->readSnapshot();
    TEST_ASSERT_EQUAL_INT(999, s.movingDistance);
}
void test_ring_buffer_overflow_is_counted_not_crashing() {
    std::vector<uint8_t> junk(400, 0x00);
    feed(junk);
    g_radar->readSnapshot();
    TEST_ASSERT_TRUE(g_radar->getStatistics().bufferOverflows > 0);
    // Po přetečení se rámec stále dá přijmout.
    g_stubMillis += 100;
    feed(basicFrame(2, 0, 0, 250, 40));
    RadarSnapshot s = g_radar->readSnapshot();
    TEST_ASSERT_TRUE(s.valid);
    TEST_ASSERT_EQUAL_INT(250, s.staticDistance);
}

// ---- UART stavy a zdraví ----
void test_uart_state_disconnected_to_running_on_first_valid_frame() {
    TEST_ASSERT_EQUAL(UARTState::DISCONNECTED, g_radar->getUARTState());
    TEST_ASSERT_FALSE(g_radar->isConnected());
    startSync();
    feed(basicFrame(1, 100, 10, 0, 0));
    g_radar->readSnapshot();
    TEST_ASSERT_EQUAL(UARTState::RUNNING, g_radar->getUARTState());
    TEST_ASSERT_EQUAL_STRING("RUNNING", g_radar->getUARTStateString());
    TEST_ASSERT_TRUE(g_radar->isConnected());
}
void test_connection_lost_after_three_seconds_without_frames() {
    startSync();
    feed(basicFrame(1, 100, 10, 0, 0));
    g_radar->readSnapshot();
    g_stubMillis += 2999;
    TEST_ASSERT_TRUE(g_radar->isConnected());
    g_stubMillis += 2;
    TEST_ASSERT_FALSE(g_radar->isConnected());
    g_radar->readSnapshot();                          // updateUARTState() zaznamená výpadek
    TEST_ASSERT_EQUAL(UARTState::DISCONNECTED, g_radar->getUARTState());
}
void test_health_score_full_with_fresh_frames_and_drops_when_stale() {
    startSync();
    feed(basicFrame(1, 100, 10, 0, 0));
    g_radar->readSnapshot();
    TEST_ASSERT_EQUAL_UINT8(100, g_radar->getHealthScore());
    g_stubMillis += 10000;                            // 10 s bez rámce => -10
    TEST_ASSERT_EQUAL_UINT8(90, g_radar->getHealthScore());
    g_stubMillis += 100000;                           // penalizace za stáří je strop 50
    TEST_ASSERT_EQUAL_UINT8(50, g_radar->getHealthScore());
}
void test_health_score_penalizes_error_rate_and_consecutive_errors() {
    startSync();
    feed(basicFrame(1, 100, 10, 0, 0));
    g_radar->readSnapshot();
    std::vector<uint8_t> bad = basicFrame(1, 111, 10, 0, 0);
    bad[20] = 0x00;
    g_stubMillis += 10;
    feed(bad);
    g_radar->readSnapshot();                          // 1 valid + 1 invalid => 50 % chyb
    TEST_ASSERT_TRUE(g_radar->getHealthScore() <= 100 - 50 - 5);
}
void test_degraded_state_when_error_rate_high_after_many_frames() {
    // 101 platných + 15 neplatných (> 10 % chyb) => DEGRADED
    for (int i = 0; i < 101; i++) {
        g_stubMillis += 10;
        startSync();
    feed(basicFrame(1, 100, 10, 0, 0));
        g_radar->readSnapshot();
    }
    TEST_ASSERT_EQUAL(UARTState::RUNNING, g_radar->getUARTState());
    std::vector<uint8_t> bad = basicFrame(1, 111, 10, 0, 0);
    bad[20] = 0x00;
    for (int i = 0; i < 15; i++) {
        g_stubMillis += 10;
        feed(bad);
        g_radar->readSnapshot();
    }
    TEST_ASSERT_EQUAL(UARTState::DEGRADED, g_radar->getUARTState());
    TEST_ASSERT_TRUE(g_radar->isConnected());        // DEGRADED se pořád počítá jako připojeno
}
void test_statistics_error_rate_zero_on_valid_frame() {
    feed(basicFrame(1, 100, 10, 0, 0));
    g_radar->readSnapshot();
    TEST_ASSERT_EQUAL_FLOAT(0.0f, g_radar->getStatistics().getErrorRate());
    TEST_ASSERT_GREATER_THAN_UINT32(0, g_radar->getStatistics().validFrames);
}

int main(int, char**) {
    UNITY_BEGIN();
    RUN_TEST(test_valid_frame_is_decoded_into_snapshot);
    RUN_TEST(test_distances_use_little_endian_16bit);
    RUN_TEST(test_no_data_gives_invalid_snapshot);
    RUN_TEST(test_garbage_before_header_is_skipped_and_counted);
    RUN_TEST(test_partial_header_then_restart_resyncs);
    RUN_TEST(test_bad_footer_is_rejected_and_next_frame_still_parses);
    RUN_TEST(test_oversized_length_field_is_rejected);
    RUN_TEST(test_too_small_length_field_is_rejected);
    RUN_TEST(test_frame_split_across_reads_is_assembled);
    RUN_TEST(test_two_frames_in_one_read_last_wins);
    RUN_TEST(test_refresh_threshold_returns_cached_snapshot_without_reading);
    RUN_TEST(test_ring_buffer_overflow_is_counted_not_crashing);
    RUN_TEST(test_uart_state_disconnected_to_running_on_first_valid_frame);
    RUN_TEST(test_connection_lost_after_three_seconds_without_frames);
    RUN_TEST(test_health_score_full_with_fresh_frames_and_drops_when_stale);
    RUN_TEST(test_health_score_penalizes_error_rate_and_consecutive_errors);
    RUN_TEST(test_degraded_state_when_error_rate_high_after_many_frames);
    RUN_TEST(test_statistics_error_rate_zero_on_valid_frame);
    return UNITY_END();
}
