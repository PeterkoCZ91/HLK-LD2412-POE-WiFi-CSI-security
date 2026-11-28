#include <unity.h>
#include <atomic>
#include <chrono>
#include <thread>
#include "services/CsiDetectionSnapshot.h"

void setUp() {}
void tearDown() {}

void test_snapshot_defaults_are_fail_safe() {
    CsiDetectionSnapshotStore store;
    CsiDetectionSnapshot snapshot;
    TEST_ASSERT_TRUE(store.read(snapshot));
    TEST_ASSERT_FALSE(snapshot.motion);
    TEST_ASSERT_FALSE(snapshot.mlMotion);
    TEST_ASSERT_TRUE(snapshot.dataOk);
    TEST_ASSERT_EQUAL_UINT32(0, snapshot.seq);
}

// Deterministické: test nezávisí na tom, kdy writer skončí. Dřívější verze běžela,
// dokud writer nedokončil pevný počet publikací, a pak vyžadovala checked > 0. Writer
// ve smyčce drží lichou sekvenci téměř celou dobu, takže pod zátěží (prepush, více
// procesů) mohly všechny čtecí pokusy selhat a čtenář skončil s checked == 0.
// Teď writer běží, dokud čtenář nenasbírá dost ÚSPĚŠNÝCH čtení (s pojistkou na čas),
// a asercí se vyhodnocují až po join(), aby výjimka/abort nenechala joinable vlákno.
void test_reader_never_accepts_a_torn_generation() {
    CsiDetectionSnapshotStore store;
    std::atomic<bool> stop{false};
    constexpr uint32_t kRequiredReads = 2000;
    constexpr auto kDeadline = std::chrono::seconds(30);

    std::thread writer([&]() {
        uint32_t generation = 0;
        while (!stop.load()) {
            // Cyklus do 1e6: násobky 2/3/4 jsou ve float přesné (< 2^24).
            generation = generation % 1000000U + 1U;
            CsiDetectionSnapshot value;
            value.motion = (generation & 1U) != 0;
            value.mlMotion = value.motion;
            value.mlEnabled = true;
            value.compositeScore = static_cast<float>(generation);
            value.breathingScore = static_cast<float>(generation * 2U);
            value.mlProbability = static_cast<float>(generation * 3U);
            value.mlThreshold = static_cast<float>(generation * 4U);
            value.dataOk = true;
            store.publish(value);
            // Pustit čtenáře: bez toho writer pod zátěží čtenáře vyhladoví.
            if ((generation & 15U) == 0) std::this_thread::yield();
        }
    });

    uint32_t checked = 0;
    uint32_t torn = 0;
    const auto start = std::chrono::steady_clock::now();
    while (checked < kRequiredReads &&
           std::chrono::steady_clock::now() - start < kDeadline) {
        CsiDetectionSnapshot snapshot;
        if (!store.read(snapshot)) { std::this_thread::yield(); continue; }
        if (snapshot.seq == 0) continue;
        const bool consistent =
            snapshot.motion == snapshot.mlMotion &&
            snapshot.breathingScore == snapshot.compositeScore * 2.0f &&
            snapshot.mlProbability == snapshot.compositeScore * 3.0f &&
            snapshot.mlThreshold == snapshot.compositeScore * 4.0f &&
            (snapshot.seq & 1U) == 0;
        if (!consistent) torn++;
        checked++;
    }

    stop.store(true);
    writer.join();
    TEST_ASSERT_EQUAL_UINT32(0, torn);
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(kRequiredReads, checked);
}

int main(int argc, char** argv) {
    UNITY_BEGIN();
    RUN_TEST(test_snapshot_defaults_are_fail_safe);
    RUN_TEST(test_reader_never_accepts_a_torn_generation);
    return UNITY_END();
}
