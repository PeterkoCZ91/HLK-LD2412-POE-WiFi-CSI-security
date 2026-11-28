#ifndef TELEGRAM_SEND_POLICY_H
#define TELEGRAM_SEND_POLICY_H

#include <stdint.h>

// A direct Telegram send needs a TLS handshake (~25-30 kB). After MQTT connects
// the steady heap can sit below the gate for a while, so "no heap right now"
// must postpone the message instead of burning its normal retry budget (3 x 3 s)
// and dropping it. Heap deferrals have their own, longer budget.
static constexpr uint8_t  TG_HEAP_DEFER_MAX      = 60;     // x 5 s = 5 min
static constexpr uint32_t TG_HEAP_DEFER_DELAY_MS = 5000;

enum class TelegramSendAction : uint8_t { SEND, DEFER, DROP };

// heapOk: tlsHandshakeAllowed(). deferrals: how many times this item was
// already postponed for lack of heap.
inline TelegramSendAction telegramSendDecision(bool heapOk, uint8_t deferrals) {
    if (heapOk) return TelegramSendAction::SEND;
    return deferrals < TG_HEAP_DEFER_MAX ? TelegramSendAction::DEFER
                                         : TelegramSendAction::DROP;
}

#endif
