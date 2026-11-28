#include <unity.h>
#include "services/TelegramSendPolicy.h"

void setUp() {}
void tearDown() {}

static void test_sends_when_heap_ok_regardless_of_deferrals() {
    TEST_ASSERT_EQUAL((int)TelegramSendAction::SEND, (int)telegramSendDecision(true, 0));
    TEST_ASSERT_EQUAL((int)TelegramSendAction::SEND, (int)telegramSendDecision(true, TG_HEAP_DEFER_MAX));
}

static void test_defers_without_heap() {
    TEST_ASSERT_EQUAL((int)TelegramSendAction::DEFER, (int)telegramSendDecision(false, 0));
    TEST_ASSERT_EQUAL((int)TelegramSendAction::DEFER, (int)telegramSendDecision(false, TG_HEAP_DEFER_MAX - 1));
}

static void test_drops_after_budget() {
    TEST_ASSERT_EQUAL((int)TelegramSendAction::DROP, (int)telegramSendDecision(false, TG_HEAP_DEFER_MAX));
}

static void test_budget_longer_than_normal_retry_window() {
    // normal retries: 3 x 3 s = 9 s
    TEST_ASSERT_TRUE(TG_HEAP_DEFER_MAX * TG_HEAP_DEFER_DELAY_MS > 9000u * 10u);
}

int main() {
    UNITY_BEGIN();
    RUN_TEST(test_sends_when_heap_ok_regardless_of_deferrals);
    RUN_TEST(test_defers_without_heap);
    RUN_TEST(test_drops_after_budget);
    RUN_TEST(test_budget_longer_than_normal_retry_window);
    return UNITY_END();
}
