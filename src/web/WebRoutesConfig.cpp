#ifndef LITE_BUILD
#include "WebRoutes.h"
#include "services/BootLoopPolicy.h"
#include "services/HeapActivity.h"
#include "FirmwareVersion.h"
#include "services/FirmwareBuildId.h"
#include <esp_task_wdt.h>
#include <vector>
#include "ConfigManager.h"
#include "services/ApSelectPolicy.h"
#include "services/DeviceIdPolicy.h"
#include <ETH.h>
#include "services/HeapMetrics.h"
#include "services/HeapWatermarkRing.h"
#include "services/HeapSkipTracker.h"

// Radar OUT pin - must match main.cpp definition
#ifndef RADAR_OUT_PIN
#define RADAR_OUT_PIN -1
#endif
#include "services/LD2412Service.h"
#include "services/MQTTService.h"
#include "services/SecurityMonitor.h"
#include "services/TelegramService.h"
#include "services/NotificationService.h"
#include "services/LogService.h"
#include "services/EventLog.h"
#include "services/ConfigSnapshot.h"
#include "services/ConfigImportValidation.h"
#include "services/HeapGatePolicy.h"
#include "services/WebAdmissionPolicy.h"
#include "services/GatedWebServer.h"
#include "services/EthLinkFlapTracker.h"
#include "services/OtaTlsTrustPolicy.h"
#include "services/PrivateLanUrlPolicy.h"
#include "services/AuthLockout.h"
#include "services/metrics_text.h"
#include "services/SensitiveDataRedaction.h"
#ifdef USE_CSI
#include "services/CSIService.h"
#include "services/ApSelectPolicy.h"
#include "services/MlFeedbackStore.h"
#include "services/CsiAdaptiveThreshold.h"
#include "services/CsiHealthReasons.h"
#include "services/CsiModelExport.h"
#endif
#include <LittleFS.h>
#include "services/BluetoothService.h"
#include "debug.h"
#include <ArduinoJson.h>
#include <Update.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include "constants.h"
#include "web_interface.h"
#include <esp_ota_ops.h>
#include <esp_core_dump.h>
#include <esp_partition.h>
#include <memory>
#include "WebRoutesInternal.h"

namespace WebRoutes {

template <typename T>
static bool configImportIntegerField(JsonObjectConst obj, const char* key,
                                     T minValue, T maxValue,
                                     const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<T>()) { badField = key; return false; }
    const T parsed = value.as<T>();
    if (parsed < minValue || parsed > maxValue) { badField = key; return false; }
    return true;
}

static bool configImportBoolField(JsonObjectConst obj, const char* key,
                                  const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<bool>()) { badField = key; return false; }
    return true;
}

static bool configImportFloatField(JsonObjectConst obj, const char* key,
                                   float minValue, float maxValue,
                                   const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<float>()) { badField = key; return false; }
    const float parsed = value.as<float>();
    if (!isfinite(parsed) || parsed < minValue || parsed > maxValue) {
        badField = key;
        return false;
    }
    return true;
}

static bool configImportTextField(JsonObjectConst obj, const char* key,
                                  size_t minLen, size_t maxLen, bool allowRedacted,
                                  const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<const char*>()) { badField = key; return false; }
    const char* text = value.as<const char*>();
    if (allowRedacted && configImportValueIsRedacted(text)) return true;
    if (!configImportTextFits(text, minLen, maxLen)) { badField = key; return false; }
    return true;
}

static bool validateConfigImport(const JsonDocument& doc, const char*& badField) {
    if (!doc.is<JsonObjectConst>()) { badField = "root"; return false; }
    JsonObjectConst obj = doc.as<JsonObjectConst>();
    size_t fields = 0;

    if (!configImportTextField(obj, "mqtt_server", 0, 59, false, badField, fields) ||
        !configImportTextField(obj, "mqtt_port", 1, 5, false, badField, fields) ||
        !configImportTextField(obj, "mqtt_user", 0, 39, true, badField, fields) ||
        !configImportTextField(obj, "mqtt_pass", 0, 39, true, badField, fields) ||
        !configImportTextField(obj, "mqtt_id", 1, 39, false, badField, fields) ||
        !configImportTextField(obj, "hostname", 1, 32, false, badField, fields) ||
        !configImportTextField(obj, "auth_user", 4, 19, true, badField, fields) ||
        !configImportTextField(obj, "auth_pass", 4, 19, true, badField, fields) ||
        !configImportTextField(obj, "tg_token", 0, 127, true, badField, fields) ||
        !configImportTextField(obj, "tg_chat", 0, 31, true, badField, fields) ||
        !configImportTextField(obj, "static_ip", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "static_mask", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "static_gw", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "static_dns", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "sched_arm", 0, 5, false, badField, fields) ||
        !configImportTextField(obj, "sched_disarm", 0, 5, false, badField, fields) ||
        !configImportTextField(obj, "csi_ssid", 0, 32, false, badField, fields) ||
        !configImportTextField(obj, "csi_pass", 0, 64, true, badField, fields) ||
        !configImportTextField(obj, "csi_bssid", 0, 17, false, badField, fields) ||
        !configImportTextField(obj, "dc_webhook", 0, 255, true, badField, fields) ||
        !configImportTextField(obj, "gen_webhook", 0, 255, true, badField, fields) ||
        !configImportTextField(obj, "zones", 0, 999, false, badField, fields)) return false;

    JsonVariantConst mqttId = obj["mqtt_id"];
    if (!mqttId.isNull() && !configMqttIdValid(mqttId.as<const char*>())) {
        badField = "mqtt_id"; return false;
    }
    JsonVariantConst mqttPort = obj["mqtt_port"];
    if (!mqttPort.isNull() && !configImportPortValid(mqttPort.as<const char*>())) {
        badField = "mqtt_port"; return false;
    }
    const char* ipKeys[] = {"static_ip", "static_mask", "static_gw", "static_dns"};
    for (const char* key : ipKeys) {
        JsonVariantConst value = obj[key];
        if (!value.isNull() && !configImportIpv4OrEmptyValid(value.as<const char*>())) {
            badField = key; return false;
        }
    }
    const char* scheduleKeys[] = {"sched_arm", "sched_disarm"};
    for (const char* key : scheduleKeys) {
        JsonVariantConst value = obj[key];
        if (!value.isNull() && !configImportScheduleValid(value.as<const char*>())) {
            badField = key; return false;
        }
    }
    {
        JsonVariantConst bssid = obj["csi_bssid"];
        uint8_t tmp[6];
        if (!bssid.isNull() && bssid.as<const char*>()[0] != '\0' &&
            !apParseBssid(bssid.as<const char*>(), tmp)) {
            badField = "csi_bssid"; return false;
        }
    }
    const char* webhookKeys[] = {"dc_webhook", "gen_webhook"};
    for (const char* key : webhookKeys) {
        JsonVariantConst value = obj[key];
        if (!value.isNull() && !configImportValueIsRedacted(value.as<const char*>()) &&
            !configImportWebhookValid(value.as<const char*>())) {
            badField = key; return false;
        }
    }

    if (!configImportBoolField(obj, "mqtt_en", badField, fields) ||
        !configImportBoolField(obj, "led_en", badField, fields) ||
        !configImportBoolField(obj, "sse_auth", badField, fields) ||
        !configImportBoolField(obj, "radar_bt", badField, fields) ||
        !configImportBoolField(obj, "tg_enabled", badField, fields) ||
        !configImportBoolField(obj, "sec_am_en", badField, fields) ||
        !configImportBoolField(obj, "sec_loit_en", badField, fields) ||
        !configImportBoolField(obj, "sec_dis_rem", badField, fields) ||
        !configImportBoolField(obj, "csi_en", badField, fields) ||
        !configImportBoolField(obj, "fus_en", badField, fields) ||
        !configImportBoolField(obj, "csi_ticmp", badField, fields) ||
        !configImportBoolField(obj, "csi_ml_en", badField, fields)) return false;

    if (!configImportIntegerField<uint32_t>(obj, "radar_min", 0, 13, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "radar_max", 1, 13, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "led_start", 0, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "hold_time", 1, 300000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "chip_temp_interval", 0, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "auto_arm_min", 0, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_antimask", 0, 0x7FFFFFFFu, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_loiter", 0, 0x7FFFFFFFu, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_hb", 0, 0x7FFFFFFFu, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_pet", 0, 100, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_entry_dl", 0, 3600000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_exit_dl", 0, 3600000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_win", 10, 200, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_channel", 0, 13, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_pubms", 100, 60000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_tport", 1, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_tpps", 10, 500, badField, fields)) return false;

    if (!configImportIntegerField<int32_t>(obj, "tz_offset", -50400, 50400, badField, fields) ||
        !configImportIntegerField<int32_t>(obj, "dst_offset", -7200, 7200, badField, fields) ||
        !configImportFloatField(obj, "radar_res", 0.20f, 0.75f, badField, fields) ||
        !configImportFloatField(obj, "csi_thr", 0.001f, 100.0f, badField, fields) ||
        !configImportFloatField(obj, "csi_hyst", 0.10f, 0.99f, badField, fields) ||
        !configImportFloatField(obj, "csi_ml_thr", 0.05f, 0.95f, badField, fields) ||
        !configImportFloatField(obj, "csi_adapt_pct", 0.50f, 0.999f, badField, fields)) return false;

    JsonVariantConst radarRes = obj["radar_res"];
    if (!radarRes.isNull() && !configImportRadarResolutionValid(radarRes.as<float>())) {
        badField = "radar_res"; return false;
    }
    const uint32_t minGate = obj["radar_min"].isNull()
        ? _deps.preferences->getUInt("radar_min", 0) : obj["radar_min"].as<uint32_t>();
    const uint32_t maxGate = obj["radar_max"].isNull()
        ? _deps.preferences->getUInt("radar_max", 13) : obj["radar_max"].as<uint32_t>();
    if (minGate > maxGate) { badField = "radar_min/radar_max"; return false; }

    JsonVariantConst zones = obj["zones"];
    if (!zones.isNull()) {
        JsonDocument zonesDoc;
        if (deserializeJson(zonesDoc, zones.as<const char*>()) || !zonesDoc.is<JsonArray>()) {
            badField = "zones"; return false;
        }
    }
    if (fields == 0) { badField = "root"; return false; }
    return true;
}

// #5 (BA-12): key-by-key NVS import with all-or-nothing rollback. Each key this
// import actually changes is journalled with its prior state BEFORE the write
// (the read is side-effect-free, so the success path stays byte-identical to the
// old writer). On any mid-sequence write/verify failure the caller invokes
// rollback(), which restores every journalled key in reverse order — removing
// keys that did not exist before the import. This kills the durable half-state
// that could otherwise persist e.g. auth_pass without auth_user and lock the
// device out on the next reboot. Best-effort: a restore write can itself fail
// under a genuinely full NVS (rollback() returns the failure count and the
// caller logs an error); full atomicity would need a versioned CRC blob +
// verify-then-switch, deferred as a larger rework.
class ConfigImportWriter {
public:
    // reserve: the import writes ~45 keys; grabbing the journal storage up
    // front keeps push_back from reallocating mid-import — with -fno-exceptions
    // a low-heap realloc aborts (panic reboot) AFTER keys were written but
    // BEFORE rollback() could run, recreating the half-state this class kills.
    explicit ConfigImportWriter(Preferences* prefs) : _prefs(prefs) { _journal.reserve(64); }

    bool putString(const char* key, const String& value) {
        if (!ready(key)) return false;
        const String before = _prefs->getString(key, "\x01");
        if (before == value) return true;
        journalString(key);
        const size_t written = _prefs->putString(key, value);
        if ((value.length() > 0 && written != value.length()) ||
            _prefs->getString(key, "\x01") != value) return fail(key);
        return true;
    }
    bool putBool(const char* key, bool value) {
        if (!ready(key)) return false;
        journalBool(key);
        const size_t written = _prefs->putBool(key, value);
        return putScalar(key, written, sizeof(uint8_t), _prefs->getBool(key, !value) == value);
    }
    bool putUShort(const char* key, uint16_t value) {
        if (!ready(key)) return false;
        journalUShort(key);
        const size_t written = _prefs->putUShort(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getUShort(key, static_cast<uint16_t>(value ^ 0xFFFFu)) == value);
    }
    bool putUInt(const char* key, uint32_t value) {
        if (!ready(key)) return false;
        journalUInt(key);
        const size_t written = _prefs->putUInt(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getUInt(key, value ^ 0xFFFFFFFFu) == value);
    }
    bool putULong(const char* key, uint32_t value) {
        if (!ready(key)) return false;
        journalULong(key);
        const size_t written = _prefs->putULong(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getULong(key, value ^ 0xFFFFFFFFu) == value);
    }
    bool putInt(const char* key, int32_t value) {
        if (!ready(key)) return false;
        journalInt(key);
        const size_t written = _prefs->putInt(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getInt(key, value ^ INT32_MIN) == value);
    }
    bool putFloat(const char* key, float value) {
        if (!ready(key)) return false;
        journalFloat(key);
        const size_t written = _prefs->putFloat(key, value);
        return putScalar(key, written, sizeof(value), _prefs->getFloat(key, NAN) == value);
    }
    const char* failedKey() const { return _failedKey; }

    // Restore every key changed by this import to its pre-import state. Reverse
    // order so a key touched twice ends on its oldest value. Best-effort:
    // returns the number of keys whose restore itself failed (0 = clean
    // rollback) so the caller can log an error instead of a false success —
    // under a genuinely full NVS the restore writes can fail too and the
    // half-state this class exists to prevent would otherwise persist silently.
    size_t rollback() {
        if (_prefs == nullptr) return 0;
        size_t failed = 0;
        for (auto it = _journal.rbegin(); it != _journal.rend(); ++it) {
            const Rec& r = *it;
            if (!r.existed) {
                // Journalled before the forward put — the key may not exist if
                // that put itself failed, which is the desired end state.
                if (_prefs->isKey(r.key) && !_prefs->remove(r.key)) failed++;
                continue;
            }
            bool ok = false;
            switch (r.type) {
                // putString returns 0 both on error and for a stored empty
                // string — isKey disambiguates the empty-string success.
                case TStr:   ok = _prefs->putString(r.key, r.s) == r.s.length()
                                  && _prefs->isKey(r.key);                        break;
                case TBool:  ok = _prefs->putBool(r.key, r.v.b) == sizeof(uint8_t); break;
                case TU16:   ok = _prefs->putUShort(r.key, r.v.u16) == sizeof(uint16_t); break;
                case TUInt:  ok = _prefs->putUInt(r.key, r.v.u32) == sizeof(uint32_t);  break;
                case TULong: ok = _prefs->putULong(r.key, r.v.u32) == sizeof(uint32_t); break;
                case TInt:   ok = _prefs->putInt(r.key, r.v.i32) == sizeof(int32_t);    break;
                case TFloat: ok = _prefs->putFloat(r.key, r.v.f) == sizeof(float);      break;
            }
            if (!ok) failed++;
        }
        _journal.clear();
        return failed;
    }

private:
    enum RecType : uint8_t { TStr, TBool, TU16, TUInt, TULong, TInt, TFloat };
    struct Rec {
        const char* key;
        RecType type;
        bool existed;
        String s;                                        // prior value when type==TStr
        union { bool b; uint16_t u16; uint32_t u32; int32_t i32; float f; } v;
    };

    bool ready(const char* key) {
        if (_failedKey != nullptr) return false;
        if (_prefs == nullptr) return fail(key);
        return true;
    }
    bool putScalar(const char* key, size_t written, size_t expected, bool readBackOk) {
        if (_failedKey != nullptr) return false;
        if (written != expected || !readBackOk) return fail(key);
        return true;
    }
    bool fail(const char* key) { _failedKey = key; return false; }

    // Snapshot the key's prior state before it is overwritten. Reads only.
    void journalString(const char* key) {
        Rec r; r.key = key; r.type = TStr; r.existed = _prefs->isKey(key);
        if (r.existed) r.s = _prefs->getString(key, "");
        _journal.push_back(std::move(r));
    }
    void journalBool(const char* key) {
        Rec r; r.key = key; r.type = TBool; r.existed = _prefs->isKey(key);
        r.v.b = r.existed ? _prefs->getBool(key, false) : false;
        _journal.push_back(std::move(r));
    }
    void journalUShort(const char* key) {
        Rec r; r.key = key; r.type = TU16; r.existed = _prefs->isKey(key);
        r.v.u16 = r.existed ? _prefs->getUShort(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalUInt(const char* key) {
        Rec r; r.key = key; r.type = TUInt; r.existed = _prefs->isKey(key);
        r.v.u32 = r.existed ? _prefs->getUInt(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalULong(const char* key) {
        Rec r; r.key = key; r.type = TULong; r.existed = _prefs->isKey(key);
        r.v.u32 = r.existed ? _prefs->getULong(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalInt(const char* key) {
        Rec r; r.key = key; r.type = TInt; r.existed = _prefs->isKey(key);
        r.v.i32 = r.existed ? _prefs->getInt(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalFloat(const char* key) {
        Rec r; r.key = key; r.type = TFloat; r.existed = _prefs->isKey(key);
        r.v.f = r.existed ? _prefs->getFloat(key, 0.0f) : 0.0f;
        _journal.push_back(std::move(r));
    }

    Preferences* _prefs;
    const char* _failedKey = nullptr;
    std::vector<Rec> _journal;
};

void setupConfigTransferRoutes() {
    // --- Config Export/Import ---
    _deps.server->on("/api/config/export", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["mqtt_server"] = String(_deps.config->mqtt_server);
        doc["mqtt_port"] = String(_deps.config->mqtt_port);
        doc["mqtt_user"] = strlen(_deps.config->mqtt_user) > 0 ? "***" : "";
        doc["mqtt_pass"] = strlen(_deps.config->mqtt_pass) > 0 ? "***" : "";
        doc["mqtt_id"] = String(_deps.config->mqtt_id);
        doc["mqtt_en"] = _deps.config->mqtt_enabled;
        doc["hostname"] = String(_deps.config->hostname);
        doc["auth_user"] = "***";
        doc["auth_pass"] = "***";
        doc["radar_res"] = _deps.config->radar_resolution;
        doc["radar_min"] = _deps.radar->getMinGate();
        doc["radar_max"] = _deps.radar->getMaxGate();
        doc["led_en"] = _deps.config->led_enabled;
        doc["sse_auth"] = _deps.config->sse_auth;
        doc["led_start"] = _deps.config->startup_led_sec;
        doc["hold_time"] = _deps.radar->getHoldTime();
        doc["pet_immunity"] = _deps.radar->getMinMoveEnergy();
        doc["chip_temp_interval"] = _deps.config->chip_temp_interval;
        doc["radar_bt"] = _deps.config->radar_bluetooth;

        // Telegram (token redacted)
        doc["tg_enabled"] = _deps.telegramBot ? _deps.telegramBot->isEnabled() : false;
        doc["tg_token"] = (_deps.telegramBot && strlen(_deps.telegramBot->getToken()) > 0) ? "***" : "";
        doc["tg_chat"] = (_deps.telegramBot && strlen(_deps.telegramBot->getChatId()) > 0)
            ? "***" : "";

        // Webhooks (URL redacted — obsahuje credential path)
        doc["dc_webhook"] = strlen(_deps.notificationService->getConfig().discord_webhook) > 0 ? "***" : "";
        doc["gen_webhook"] = strlen(_deps.notificationService->getConfig().generic_webhook) > 0 ? "***" : "";

        // Timezone
        doc["tz_offset"] = _deps.config->tz_offset;
        doc["dst_offset"] = _deps.config->dst_offset;

        // Static network (empty => DHCP)
        doc["static_ip"] = String(_deps.config->static_ip);
        doc["static_mask"] = String(_deps.config->static_mask);
        doc["static_gw"] = String(_deps.config->static_gw);
        doc["static_dns"] = String(_deps.config->static_dns);

        // Schedule
        doc["sched_arm"] = String(_deps.config->sched_arm_time);
        doc["sched_disarm"] = String(_deps.config->sched_disarm_time);
        doc["auto_arm_min"] = _deps.config->auto_arm_minutes;

        // Security (read back from NVS — reflects persisted state)
        doc["sec_antimask"] = _deps.preferences->getULong("sec_antimask", 0);
        doc["sec_am_en"] = _deps.preferences->getBool("sec_am_en", false);
        doc["sec_loiter"] = _deps.preferences->getULong("sec_loiter", 0);
        doc["sec_loit_en"] = _deps.preferences->getBool("sec_loit_en", true);
        doc["sec_hb"] = _deps.preferences->getULong("sec_hb", 0);
        doc["sec_pet"] = _deps.preferences->getUInt("sec_pet", 0);
        doc["sec_entry_dl"] = _deps.preferences->getULong("sec_entry_dl", 0);
        doc["sec_exit_dl"] = _deps.preferences->getULong("sec_exit_dl", 0);
        doc["sec_dis_rem"] = _deps.preferences->getBool("sec_dis_rem", false);

        // CSI runtime config
        doc["csi_en"] = _deps.config->csi_enabled;
        doc["csi_thr"] = _deps.config->csi_threshold;
        doc["csi_hyst"] = _deps.config->csi_hysteresis;
        doc["csi_win"] = _deps.config->csi_window;
        doc["csi_pubms"] = _deps.config->csi_publish_ms;
        doc["csi_ssid"] = String(_deps.config->csi_ssid);
        doc["csi_pass"] = strlen(_deps.config->csi_pass) > 0 ? "***" : "";
        doc["csi_bssid"] = String(_deps.config->csi_bssid);
        doc["csi_channel"] = _deps.config->csi_channel;
        doc["fus_en"] = _deps.config->fusion_enabled;
        // CSI traffic gen + ML (NVS-only, no struct mirror)
        doc["csi_tport"] = _deps.preferences->getUShort("csi_tport", 7);
        doc["csi_ticmp"] = _deps.preferences->getBool("csi_ticmp", true);
        doc["csi_tpps"] = _deps.preferences->getUInt("csi_tpps", 100);
        doc["csi_ml_en"] = _deps.preferences->getBool("csi_ml_en", true);
        doc["csi_ml_thr"] = _deps.preferences->getFloat("csi_ml_thr", 0.50f);
        doc["csi_adapt_pct"] = _deps.preferences->getFloat("csi_adapt_pct", 0.95f);

        if (_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            doc["zones"] = *_deps.zonesJson;
            xSemaphoreGive(*_deps.zonesMutex);
        }

        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/config/import", HTTP_POST, [](AsyncWebServerRequest *request) {
        // Fix A: Basic (not Digest) — see /api/update/pull rationale. Digest's
        // 401->retry drops the buffered import JSON over LAN8720A backpressure
        // ("empty reply"). Basic is preemptive so the body survives.
        if (!checkAuthBasic(request)) return;

        // Layout written by the upload callback: byte[0] = status flag
        //   (0 = ok, 1 = oversize), byte[1..] = null-terminated JSON when ok.
        // Pre-fix the upload callback dropped oversize bodies silently and
        // the device still answered 200 + reboot — now we surface 413/400.
        uint8_t* slab = (uint8_t*)request->_tempObject;
        if (!slab) {
            request->send(400, "text/plain", "Body required");
            return;
        }
        if (slab[0] == 1) {
            free(slab);
            request->_tempObject = nullptr;
            request->send(413, "text/plain", "Body too large (max 4 KB)");
            return;
        }
        char* importData = (char*)(slab + 1);
        if (importData) {
            if (strlen(importData) > 0) {
                JsonDocument doc;
                DeserializationError err = deserializeJson(doc, importData);
                if (err) {
                    free(slab);
                    request->_tempObject = nullptr;
                    request->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
                    return;
                }

                const char* badField = nullptr;
                if (!validateConfigImport(doc, badField)) {
                    free(slab);
                    request->_tempObject = nullptr;
                    request->send(400, "text/plain", String("Invalid config field: ") + badField);
                    return;
                }

                ConfigImportWriter writer(_deps.preferences);
                bool ok = true;
                auto writeString = [&](const char* jsonKey, const char* nvsKey, bool redacted = false) {
                    if (!ok || doc[jsonKey].isNull()) return;
                    String value = doc[jsonKey].as<String>();
                    if (redacted && configImportValueIsRedacted(value.c_str())) return;
                    ok = writer.putString(nvsKey, value);
                };
                auto writeBool = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putBool(nvsKey, doc[jsonKey].as<bool>());
                };
                auto writeUShort = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putUShort(nvsKey, doc[jsonKey].as<uint16_t>());
                };
                auto writeUInt = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putUInt(nvsKey, doc[jsonKey].as<uint32_t>());
                };
                auto writeULong = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putULong(nvsKey, doc[jsonKey].as<uint32_t>());
                };
                auto writeInt = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putInt(nvsKey, doc[jsonKey].as<int32_t>());
                };
                auto writeFloat = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putFloat(nvsKey, doc[jsonKey].as<float>());
                };

                // Non-connectivity settings first. If NVS fills, the currently
                // working network and credentials remain unchanged.
                writeFloat("radar_res", "radar_res");
                writeUInt("radar_min", "radar_min");
                writeUInt("radar_max", "radar_max");
                writeBool("led_en", "led_en");
                writeBool("sse_auth", "sse_auth");
                writeUInt("led_start", "led_start");
                writeULong("hold_time", "hold_time");
                writeUShort("chip_temp_interval", "temp_intv");
                writeBool("radar_bt", "radar_bt");
                writeBool("tg_enabled", "tg_direct_en");
                writeString("tg_token", "tg_token", true);
                writeString("tg_chat", "tg_chat", true);
                writeString("dc_webhook", "dc_webhook", true);
                writeString("gen_webhook", "gen_webhook", true);
                writeInt("tz_offset", "tz_offset");
                writeInt("dst_offset", "dst_offset");
                writeString("sched_arm", "sched_arm");
                writeString("sched_disarm", "sched_disarm");
                writeUShort("auto_arm_min", "auto_arm_min");
                writeULong("sec_antimask", "sec_antimask");
                writeBool("sec_am_en", "sec_am_en");
                writeULong("sec_loiter", "sec_loiter");
                writeBool("sec_loit_en", "sec_loit_en");
                writeULong("sec_hb", "sec_hb");
                writeUInt("sec_pet", "sec_pet");
                writeULong("sec_entry_dl", "sec_entry_dl");
                writeULong("sec_exit_dl", "sec_exit_dl");
                writeBool("sec_dis_rem", "sec_dis_rem");
                writeBool("csi_en", "csi_en");
                writeFloat("csi_thr", "csi_thr");
                writeFloat("csi_hyst", "csi_hyst");
                writeUShort("csi_win", "csi_win");
                writeUShort("csi_pubms", "csi_pubms");
                writeString("csi_ssid", "csi_ssid");
                writeString("csi_pass", "csi_pass", true);
                writeString("csi_bssid", "csi_bssid");
                if (ok && !doc["csi_channel"].isNull()) ok = writer.putUShort("csi_chan", doc["csi_channel"].as<uint16_t>());
                writeBool("fus_en", "fus_en");
                writeUShort("csi_tport", "csi_tport");
                writeBool("csi_ticmp", "csi_ticmp");
                writeUInt("csi_tpps", "csi_tpps");
                writeBool("csi_ml_en", "csi_ml_en");
                writeFloat("csi_ml_thr", "csi_ml_thr");
                writeFloat("csi_adapt_pct", "csi_adapt_pct");
                writeString("zones", "zones_json");

                // Connectivity and access-control settings last. Write the
                // static-IP activation key and username last within their groups.
                writeBool("mqtt_en", "mqtt_en");
                writeString("mqtt_server", "mqtt_server");
                writeString("mqtt_port", "mqtt_port");
                writeString("mqtt_user", "mqtt_user", true);
                writeString("mqtt_pass", "mqtt_pass", true);
                writeString("mqtt_id", "mqtt_id");
                writeString("hostname", "hostname");
                writeString("static_mask", "static_mask");
                writeString("static_gw", "static_gw");
                writeString("static_dns", "static_dns");
                writeString("static_ip", "static_ip");
                writeString("auth_pass", "auth_pass", true);
                writeString("auth_user", "auth_user", true);

                if (!ok) {
                    const char* failed = writer.failedKey() ? writer.failedKey() : "unknown";
                    DBG("CONFIG", "Import NVS write/verify failed at key=%s", failed);
                    if (_deps.systemLog) _deps.systemLog->error(String("Config import NVS failure at key=") + failed);
                    // #5: undo the keys already written so a partial import never
                    // leaves a durable half-state (e.g. auth_pass without auth_user).
                    const size_t unrestored = writer.rollback();
                    if (unrestored == 0) {
                        if (_deps.systemLog) _deps.systemLog->warn("Config import rolled back to pre-import state");
                    } else {
                        DBG("CONFIG", "Import rollback incomplete: %u keys not restored", (unsigned)unrestored);
                        if (_deps.systemLog) _deps.systemLog->error(
                            String("Config import rollback INCOMPLETE - ") + (unsigned)unrestored +
                            " keys not restored (NVS full?); verify settings before reboot");
                    }
                    free(slab);
                    request->_tempObject = nullptr;
                    request->send(500, "text/plain", String("Config write failed at field: ") + failed);
                    return;
                }
            } else {
                free(slab);
                request->_tempObject = nullptr;
                request->send(400, "text/plain", "Body empty");
                return;
            }

            free(slab);
            request->_tempObject = nullptr;
        }

        request->send(200, "text/plain", "Config received, applying and rebooting...");
        *_deps.shouldReboot = true;
    }, NULL, captureSlabBody);
}

} // namespace WebRoutes
#endif // LITE_BUILD
