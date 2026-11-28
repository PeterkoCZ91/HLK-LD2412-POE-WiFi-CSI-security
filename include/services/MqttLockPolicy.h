#ifndef MQTT_LOCK_POLICY_H
#define MQTT_LOCK_POLICY_H

#include <stdint.h>

// PubSubClient (and the WiFiClient under it) is not thread-safe, yet it is
// reached from loopTask, conn_check, async_tcp and tg_task. MQTTService
// serialises access with one recursive mutex (recursive because the incoming
// message callback runs inside loop() and may publish).
//
// Waiting budgets: loopTask is the owner and its TWDT is 60 s, so it may only
// wait briefly for a foreign task; foreign tasks must never stall a web handler
// or the connectivity watchdog, so they give up fast and the caller falls back
// to its "not published" path (offline buffer / retry next loop).
static constexpr uint32_t MQTT_LOCK_WAIT_UPDATE_MS  = 20;   // loop(): skip this cycle if busy
static constexpr uint32_t MQTT_LOCK_WAIT_PUBLISH_MS = 100;  // publish from any task
static constexpr uint32_t MQTT_LOCK_WAIT_STATE_MS   = 0;    // state-changing helpers: try only

// RAII guard over any Lock exposing `bool take(uint32_t ms)` and `void give()`.
// Not acquired (timeout) => owns() is false and nothing is released.
template <typename Lock>
class MqttLockGuard {
public:
    MqttLockGuard(Lock& lock, uint32_t waitMs) : _lock(lock), _owns(lock.take(waitMs)) {}
    ~MqttLockGuard() { if (_owns) _lock.give(); }
    MqttLockGuard(const MqttLockGuard&) = delete;
    MqttLockGuard& operator=(const MqttLockGuard&) = delete;
    bool owns() const { return _owns; }
private:
    Lock& _lock;
    bool _owns;
};

#endif
