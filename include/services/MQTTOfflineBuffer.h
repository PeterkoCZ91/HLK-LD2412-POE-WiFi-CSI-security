#ifndef MQTT_OFFLINE_BUFFER_H
#define MQTT_OFFLINE_BUFFER_H

#include <Arduino.h>
#include <LittleFS.h>
#include <functional>
#include "services/MqttPublishResult.h"

// One buffered MQTT message
struct BufferedMsg {
    uint64_t event_id;       // 0 for ordinary state messages; non-zero for dedup
    uint32_t timestamp;     // epoch or uptime-s
    uint8_t  retained;      // 0 or 1
    uint8_t  _pad[3];
    char     topic[80];
    char     payload[1024];
};  // 1120 bytes

struct MQTTBufHeader {
    uint32_t magic;
    uint32_t capacity;
    uint32_t count;
    uint32_t head;
};  // 16 bytes

static constexpr uint32_t MQTT_BUF_MAGIC    = 0x4D510004;
// Only alarm/security events are persisted (mqttOfflineBufferShouldStore), so the
// slot is sized for the largest alarm/event JSON instead of for telemetry: ~335 B
// without the pre-trigger ring, ~930-980 B with the full 10-sample ring and mesh
// fields. 32 slots × 1120 B = ~35 KB on LittleFS (previously 200 × 296 B = 59 KB
// whose 200 B payload rejected every alarm event). The ring lives on flash; the
// only RAM cost is the stack copy of one slot in store()/replay() (+824 B).
static constexpr size_t   MQTT_BUF_CAPACITY = 32;
static constexpr uint16_t MQTT_BUF_REPLAY_BATCH = 4;
// Keep room for security events during a telemetry-heavy broker outage. Alarm
// messages carry a non-zero event_id; ordinary retained state uses zero.
static constexpr size_t   MQTT_BUF_EVENT_RESERVE = 8;
static constexpr size_t   MQTT_BUF_HDR_SIZE = sizeof(MQTTBufHeader);
static constexpr size_t   MQTT_BUF_MSG_SIZE = sizeof(BufferedMsg);

using ReplayFn = std::function<bool(const char* topic, const char* payload, bool retained)>;

class MQTTOfflineBuffer {
public:
    MQTTOfflineBuffer() = default;

    // Call after LittleFS is mounted
    void begin();

    // Store a security/alarm event when MQTT is offline. Ordinary state and
    // telemetry messages are intentionally not persisted (see
    // mqttOfflineBufferShouldStore); LittleFS writes must not become a
    // high-rate loopTask workload during a broker outage.
    // Returns false if topic/payload too long or buffer unavailable
    bool store(const char* topic, const char* payload, bool retained,
               uint64_t eventId = 0);

    // Replay a small batch via publishFn; keeps the remainder for the next
    // loop iteration. publishFn should return true on success.
    uint16_t replay(ReplayFn publishFn, uint16_t maxMessages = MQTT_BUF_REPLAY_BATCH);

    uint32_t count() const { return _count; }
    bool     available() const { return _fsAvailable; }
    void     clear();

private:
    bool initFile();
    bool updateHeader();
    bool readMsg(uint32_t index, BufferedMsg& out);
    bool containsEventId(uint64_t eventId);

    bool     _fsAvailable = false;
    uint32_t _head  = 0;
    uint32_t _count = 0;
    uint8_t  _replayReadFailureStreak = 0;

    const char* _filename = "/mqtt_buf.bin";
};

#endif
