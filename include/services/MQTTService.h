#ifndef MQTT_SERVICE_H
#define MQTT_SERVICE_H

#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <atomic>
#include "services/MqttPublishResult.h"
#include "services/MqttLockPolicy.h"
#include "services/RuntimeOperationCoordinator.h"
#include "secrets.h"
#include "services/MQTTOfflineBuffer.h"
#include "services/SecurityPreset.h"

#ifdef MQTTS_ENABLED
#if MQTTS_ENABLED == 1
#include <WiFiClientSecure.h>
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
#endif
#endif

// Callback type for incoming MQTT commands
typedef void (*MQTTCommandCallback)(const char* topic, const char* payload);

struct MQTTTopics {
    char availability[64];
    char presence_state[64];
    char distance[64];
    char energy_mov[64];
    char energy_stat[64];
    char light[64];
    char tamper[64];
    char eth_link[64];   // ETH PHY link ON/OFF (was misnamed "rssi" until v5.7.0-dev14)
    char uptime[64];
    char ip[64];
    char current_zone[64];
    char cmd_config[64];
    char system_error[64];
    char test_mode[64];

    // (Diagnostics published inline, no dedicated topics needed)

    // Engineering
    char eng_gate_base[64];

    // Advanced
    char motion_direction[64];
    char motion_type[64];
    char alarm_event[64];
    char alarm_why[64];

    // Security alerts
    char alert_loitering[64];
    char alert_anti_masking[64];

    // Config command/state topics
    char cmd_max_range[64];
    char state_max_range[64];
    char cmd_hold_time[64];
    char state_hold_time[64];
    char cmd_sensitivity[64];
    char state_sensitivity[64];
    char cmd_pet_immunity[64];
    char state_pet_immunity[64];
    char preset_state[64];
    char preset_set[64];

    // LD2412 specific
    char cmd_dyn_bg[64];

    // Health & Statistics (TASK-008, TASK-009, TASK-010)
    char health_score[64];
    char frame_rate[64];
    char error_count[64];
    char uart_state[64];
    char free_heap[64];
    char max_alloc_heap[64];

    // Alarm control panel
    char alarm_state[64];
    char alarm_set[64];

    // Engineering mode status
    char eng_mode[64];

    // Identity
    char radar_type[64];

    // System restart diagnostics
    char restart_cause[64];
    char system_outage[64];   // dev8: non-retained outage/heap-episode events (HA → Telegram)

    // Chip temperature
    char chip_temp[64];

    // Supervision heartbeat
    char supervision_alive[80];

    // TIER 3 heartbeat (uptime payload, defeats HA dedup on unchanged diagnostics)
    char heartbeat[64];

    // Multi-sensor mesh
    char mesh_verify_request[80];
    char mesh_verify_confirm[80];

    // CSI Fusion
    char fusion_presence[64];
    char fusion_confidence[64];
    char fusion_source[64];

    // CSI WiFi scan/capture diagnostics (retained JSON state)
    char csi_wifi_scan[64];

    // Unified runtime operation state (retained text)
    char runtime_operation[64];

    // OTA / planned-restart signal — HA automations should not treat this
    // device going offline as a real problem while maintenance == "1"
    char maintenance[64];
};

class MQTTService {
public:
    MQTTService();

    void begin(Preferences* prefs, const char* deviceId, const char* fwVersion = "unknown");
    void setRuntimeOperationCoordinator(RuntimeOperationCoordinator* coordinator) {
        _runtimeOperationCoordinator = coordinator;
    }
    void update();
    // Lock-free: returns the state cached by the owner (loopTask) after its last
    // PubSubClient operation. PubSubClient::connected() mutates the client on a
    // dropped link, so foreign tasks (async_tcp, conn_check, tg_task) must not call it.
    bool connected() const { return _connectedCache.load(std::memory_order_acquire); }
    // True when a broker is configured (MQTT intended). Distinguishes "disconnected"
    // from "intentionally off" for the pre-arm health check.
    bool isConfigured() const { return _server[0] != '\0'; }
    PublishResult publishResult(const char* topic, const char* payload,
                                bool retained = false, uint64_t eventId = 0);
    bool publish(const char* topic, const char* payload, bool retained = false) {
        return publishResult(topic, payload, retained) == PublishResult::PUBLISHED;
    }
    unsigned long getLastPublishTime() const { return _lastPublish.load(std::memory_order_relaxed); }
    // v5.4.1: true az po prvnim REALNEM uspesnem publishi od bootu —
    // _lastPublish je inicializovany na millis(), takze sam o sobe
    // "necerstvost" nedokazuje (viz DmsPolicy.h).
    bool publishedSinceBoot() const { return _publishedSinceBoot.load(std::memory_order_relaxed); }
    void forceReconnect();

    // Publish health diagnostics (v4.5.6)
    uint16_t getPublishFailStreak() const { return _publishFailStreak; }
    uint32_t getPublishFailTotal()  const { return _publishFailTotal; }
    uint32_t getReconnectTotal()    const { return _reconnectTotal; }
    // dev17: which discovery entity (if any) was mid-publish when the heap
    // watermark moved. -1 = discovery not running.
    int      discoveryIndex()       const { return _discoveryIndex; }
    const char* getLastFailTopic()  const { return _lastFailTopic; }
    int  getLastFailState()         const { return _lastFailState; }
    
    void setCommandCallback(MQTTCommandCallback cb) { _commandCallback = cb; }
    void checkCertificateExpiry();
    void setOfflineBuffer(MQTTOfflineBuffer* buf) { _offlineBuffer = buf; }

    const MQTTTopics& getTopics() const { return _topics; }
    bool consumeReconnect() { bool v = _justReconnected; _justReconnected = false; return v; }
    void publishPresetState(const char* name);
    void publishAlarmWhy(const char* reason, uint8_t fusionSource,
                         float confidence, const char* zone);

    // Retained "1"/"0" on security/<id>/maintenance. Publishes directly via
    // the underlying MQTT client, bypassing the runtime-operation guard in
    // publish() (MQTTService.cpp:261) — otherwise the "starting" edge would
    // be dropped after the OTA operation claim. See
    // docs/superpowers/specs/2026-07-13-mqtt-maintenance-signal-design.md
    void publishMaintenance(bool active);
    void requestMaintenancePublish(bool active) {
        _pendingMaintenance.store(active ? 1 : 0, std::memory_order_release);
    }
    void requestPresetPublish(SecPreset preset) {
        _pendingPreset.store(static_cast<int8_t>(preset), std::memory_order_release);
    }
    void processDeferredActions();

private:
    // Recursive: the incoming-message callback runs inside _mqttClient.loop()
    // (lock held) and may publish. Serialises every PubSubClient/WiFiClient use.
    struct RecursiveLock {
        SemaphoreHandle_t h = nullptr;
        bool take(uint32_t ms) { return h && xSemaphoreTakeRecursive(h, pdMS_TO_TICKS(ms)) == pdTRUE; }
        void give() { xSemaphoreGiveRecursive(h); }
    };
    RecursiveLock _lock;
    std::atomic<bool> _connectedCache{false};
    // Owner-only (lock held): real PubSubClient state + refresh of the cache.
    bool refreshConnected() {
        bool c = _mqttClient.connected();
        _connectedCache.store(c, std::memory_order_release);
        return c;
    }
    bool _isOtaInProgress() const {
        return _runtimeOperationCoordinator != nullptr &&
               _runtimeOperationCoordinator->status().operation == RuntimeOperation::OTA;
    }
    std::atomic<bool> _publishedSinceBoot{false};  // written by the publisher task, read by loop()
    void setupClient();
    void connect();
    void generateTopics();
    void _publishRuntimeOperationState();
    void publishDiscoveryStep();
    void publishOneDiscovery(const char* type, const char* uid, const char* name, const char* state_topic, const char* unit, const char* icon, const char* dev_class, const char* extra);
    static void mqttCallbackStatic(char* topic, byte* payload, unsigned int length);
    void handleMessage(char* topic, byte* payload, unsigned int length);

    #ifdef MQTTS_ENABLED
    #if MQTTS_ENABLED == 1
    WiFiClientSecure _espClient;
    String _tlsCa;
    bool _tlsTrustReady = false;
    #else
    WiFiClient _espClient;
    #endif
    #else
    WiFiClient _espClient;
    #endif

    PubSubClient _mqttClient;
    MQTTTopics _topics;
    Preferences* _prefs;
    MQTTCommandCallback _commandCallback = nullptr;

    char _server[60];
    char _port[6];
    char _user[40];
    char _pass[40];
    char _deviceId[40];
    char _fwVersion[32];

    unsigned long _lastReconnectAttempt = 0;
    std::atomic<unsigned long> _lastPublish{0};  // written by the publisher task, read by loop()
    unsigned long _reconnectInterval = 5000;      // Start at 5s, grows exponentially
    unsigned long _maxReconnectInterval = 300000;  // Cap at 5 min

    // Non-blocking HA Discovery state machine
    int _discoveryIndex = -1;  // -1 = not in progress
    String _devInfo;           // Cached device info JSON fragment
    bool _justReconnected = false;

    MQTTOfflineBuffer* _offlineBuffer = nullptr;

    // Publish health tracking (v4.5.6)
    uint16_t _publishFailStreak = 0;
    uint32_t _publishFailTotal  = 0;
    uint32_t _reconnectTotal    = 0;
    unsigned long _lastPublishFailMs = 0;
    char _lastFailTopic[64] = {0};
    int  _lastFailState = 0;

    static MQTTService* _instance;
    RuntimeOperationCoordinator* _runtimeOperationCoordinator = nullptr;
    uint8_t _lastRuntimeOperation = 0xFF;
    std::atomic<int8_t> _pendingMaintenance{-1};
    std::atomic<int8_t> _pendingPreset{-1};
};

#endif
