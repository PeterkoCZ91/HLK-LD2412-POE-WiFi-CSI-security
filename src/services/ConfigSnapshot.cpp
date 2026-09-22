#include "services/ConfigSnapshot.h"
#include "services/ConfigSnapshotPolicy.h"
#include "debug.h"
#include <time.h>
#include <cstring>

// -------------------------------------------------------------------------
// NVS keys to snapshot
// Format: { key, type }  types: s=string, u=uint32, b=bool, f=float, uc=uint8
// -------------------------------------------------------------------------
struct NvsKeyDef {
    const char* key;
    char        type;   // 's', 'u', 'b', 'f', 'c'  (c = uchar/uint8)
};

static const NvsKeyDef NVS_KEYS[] = {
    // --- ConfigManager keys ---
    { "mqtt_server",    's' },
    // F-05 self-audit fix (2026-09-22): mqtt_port is actually stored via
    // ConfigManager::putString/getString (src/ConfigManager.cpp) — was
    // declared 'u' here, a type mismatch that made save/restore silently
    // read/write through the wrong NVS accessor.
    { "mqtt_port",      's' },
    { "mqtt_user",      's' },
    { "mqtt_pass",      's' },
    { "mqtt_id",        's' },
    { "hostname",       's' },
    { "auth_user",      's' },
    { "auth_pass",      's' },
    { "mqtt_en",        'b' },
    { "led_en",         'b' },
    // F-05 self-audit fix: led_start is actually putUInt/getUInt
    // (ConfigManager.cpp) — was declared 'b' here, same class of bug as
    // mqtt_port above.
    { "led_start",      'u' },
    { "radar_res",      'f' },
    // --- main.cpp keys ---
    { "hold_time",      'u' },
    { "sec_pet",        'u' },
    { "radar_min",      'u' },
    { "radar_max",      'u' },
    { "sec_antimask",   'u' },
    { "sec_am_en",      'b' },
    { "sec_loiter",     'u' },
    { "sec_loit_en",    'b' },
    { "sec_hb",         'u' },
    { "sec_entry_dl",   'u' },
    { "sec_exit_dl",    'u' },
    { "sec_dis_rem",    'b' },
    { "sec_trig_to",    'u' },
    { "sec_auto_rearm", 'b' },
    { "sec_alarm_en",   'c' },
    { "sec_armed",      'b' },
    { "zones_json",     's' },
};
static constexpr size_t NVS_KEY_COUNT = sizeof(NVS_KEYS) / sizeof(NVS_KEYS[0]);

// -------------------------------------------------------------------------

void ConfigSnapshot::begin() {
    loadMeta();
    DBG("ConfigSnapshot", "Ready — %u snapshot(s), newest slot %d", _snapshotCount, _newestSlot);
}

const char* ConfigSnapshot::_slotPath(int slot) {
    snprintf(_pathBuf, sizeof(_pathBuf), "/cfg_snap_%d.json", slot);
    return _pathBuf;
}

// -------------------------------------------------------------------------
// Load metadata (which slot is newest, count)
// -------------------------------------------------------------------------
bool ConfigSnapshot::loadMeta() {
    if (!LittleFS.exists(SNAPSHOT_META)) return false;

    File f = LittleFS.open(SNAPSHOT_META, "r");
    if (!f) return false;

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) return false;

    _newestSlot    = doc["newest"] | -1;
    _snapshotCount = doc["count"]  | 0;
    return true;
}

void ConfigSnapshot::saveMeta() {
    File f = LittleFS.open(SNAPSHOT_META, "w");
    if (!f) return;
    JsonDocument doc;
    doc["newest"] = _newestSlot;
    doc["count"]  = _snapshotCount;
    serializeJson(doc, f);
    f.close();
}

// -------------------------------------------------------------------------
// saveSnapshot — serialize all NVS keys to next slot file
// -------------------------------------------------------------------------
bool ConfigSnapshot::saveSnapshot(Preferences* prefs, const char* fwVersion, const char* reason) {
    if (!prefs) return false;

    int slot = (_newestSlot + 1) % SNAPSHOT_SLOTS;
    const char* path = _slotPath(slot);

    File f = LittleFS.open(path, "w");
    if (!f) {
        DBG("ConfigSnapshot", "Cannot open %s for write", path);
        return false;
    }

    JsonDocument doc;
    time_t epoch = time(nullptr);
    doc["ts"]  = (epoch > 1700000000) ? (uint32_t)epoch : millis() / 1000;
    doc["fw"]  = fwVersion ? fwVersion : "unknown";
    doc["reason"] = reason ? reason : "ota";

    JsonObject cfg = doc["cfg"].to<JsonObject>();

    for (size_t i = 0; i < NVS_KEY_COUNT; i++) {
        const char* k = NVS_KEYS[i].key;
        if (!prefs->isKey(k)) continue;

        switch (NVS_KEYS[i].type) {
            // Tajemství se do plaintext LittleFS nezapisují — jen sentinel,
            // že byla nakonfigurovaná (restore je přeskočí a nechá NVS být).
            case 's': {
                String value = prefs->getString(k, "");
                cfg[k] = configSnapshotMaskedString(k, value.c_str());
                break;
            }
            case 'u': cfg[k] = prefs->getULong(k, 0);          break;
            case 'b': cfg[k] = prefs->getBool(k, false);        break;
            case 'f': cfg[k] = prefs->getFloat(k, 0.0f);        break;
            case 'c': cfg[k] = prefs->getUChar(k, 0);           break;
        }
    }

    size_t written = serializeJson(doc, f);
    f.close();

    if (written == 0) {
        DBG("ConfigSnapshot", "Serialization failed for slot %d", slot);
        return false;
    }

    _newestSlot = slot;
    if (_snapshotCount < SNAPSHOT_SLOTS) _snapshotCount++;
    saveMeta();

    DBG("ConfigSnapshot", "Saved slot %d (%u bytes, fw=%s, reason=%s)", slot, (unsigned)written, fwVersion, reason);
    return true;
}

// -------------------------------------------------------------------------
// restoreSnapshot — write keys back to NVS from a slot file
// -------------------------------------------------------------------------
bool ConfigSnapshot::restoreSnapshot(Preferences* prefs, int slot) {
    if (!prefs) return false;
    if (slot < 0) slot = _newestSlot;
    if (slot < 0 || slot >= SNAPSHOT_SLOTS) return false;

    const char* path = _slotPath(slot);
    File f = LittleFS.open(path, "r");
    if (!f) {
        DBG("ConfigSnapshot", "Slot %d not found", slot);
        return false;
    }

    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) {
        DBG("ConfigSnapshot", "Parse error slot %d: %s", slot, err.c_str());
        return false;
    }

    JsonObject cfg = doc["cfg"].as<JsonObject>();
    if (cfg.isNull()) return false;

    // F-06 self-audit fix (2026-09-22): every Preferences::put*() return value
    // used to be discarded — restored++ happened unconditionally and this
    // function always returned true once JSON parsing succeeded, regardless
    // of whether any NVS write actually landed. A flash error, low free NVS
    // space, or a type mismatch (see F-05) would leave a silent partial
    // restore that still reported success and still rebooted into it
    // (src/WebRoutes.cpp). Now every put*() result is checked; a 0 return
    // means failure for every type here EXCEPT putString, which also
    // legitimately returns 0 for an empty-but-valid string (it returns
    // strlen(value)) — only flag that as a failure when the source value was
    // actually non-empty. This is not a full transactional restore (a failed
    // key can leave earlier keys in this same call already written) — it
    // correctly reports partial failure instead of masking it; the caller
    // must not proceed to "restored successfully, rebooting" on false.
    uint16_t restored = 0;
    uint16_t failed = 0;
    for (size_t i = 0; i < NVS_KEY_COUNT; i++) {
        const char* k = NVS_KEYS[i].key;
        if (cfg[k].isNull()) continue;

        size_t written = 0;
        bool attempted = true;
        switch (NVS_KEYS[i].type) {
            case 's': {
                const char* value = cfg[k].as<const char*>();
                if (!configSnapshotShouldRestoreString(value)) { attempted = false; break; }
                written = prefs->putString(k, value);
                if (written == 0 && value && value[0] != '\0') {
                    failed++;
                    DBG("ConfigSnapshot", "Restore FAILED writing key '%s' (string)", k);
                    attempted = false; // already counted as failed, don't double-count below
                }
                break;
            }
            case 'u': written = prefs->putULong(k,  cfg[k].as<uint32_t>());    break;
            case 'b': written = prefs->putBool(k,   cfg[k].as<bool>());         break;
            case 'f': written = prefs->putFloat(k,  cfg[k].as<float>());        break;
            case 'c': written = prefs->putUChar(k,  cfg[k].as<uint8_t>());      break;
        }
        if (!attempted) continue;
        if (written == 0) {
            failed++;
            DBG("ConfigSnapshot", "Restore FAILED writing key '%s' (type '%c')", k, NVS_KEYS[i].type);
            continue;
        }
        restored++;
    }

    DBG("ConfigSnapshot", "Restored %u keys from slot %d (fw=%s), %u failed", restored, slot,
        doc["fw"] | "?", failed);
    return failed == 0;
}

// -------------------------------------------------------------------------
// getMetaJSON — list of all available snapshots
// -------------------------------------------------------------------------
void ConfigSnapshot::getMetaJSON(JsonDocument& doc) {
    JsonObject root = doc.to<JsonObject>();
    root["newest"] = _newestSlot;
    root["count"]  = _snapshotCount;
    root["slots"]  = SNAPSHOT_SLOTS;

    JsonArray arr = root["snapshots"].to<JsonArray>();

    for (int s = 0; s < SNAPSHOT_SLOTS; s++) {
        const char* path = _slotPath(s);
        if (!LittleFS.exists(path)) continue;

        File f = LittleFS.open(path, "r");
        if (!f) continue;

        JsonDocument slotDoc;
        if (deserializeJson(slotDoc, f) == DeserializationError::Ok) {
            JsonObject info = arr.add<JsonObject>();
            info["slot"]   = s;
            info["ts"]     = slotDoc["ts"] | 0;
            info["fw"]     = slotDoc["fw"] | "?";
            info["reason"] = slotDoc["reason"] | "?";
            info["size"]   = f.size();
        }
        f.close();
    }
}

// -------------------------------------------------------------------------
// getSnapshotJSON — full content of one slot (for download / inspect)
// Masks sensitive values
// -------------------------------------------------------------------------
bool ConfigSnapshot::getSnapshotJSON(JsonDocument& doc, int slot) {
    if (slot < 0) slot = _newestSlot;
    if (slot < 0 || slot >= SNAPSHOT_SLOTS) return false;

    const char* path = _slotPath(slot);
    File f = LittleFS.open(path, "r");
    if (!f) return false;

    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if (err) return false;

    // Nové sloty už mají tajemství maskovaná při uložení; tohle kryje
    // starší sloty s raw hodnotami (stejná policy jako save).
    if (doc["cfg"].is<JsonObject>()) {
        JsonObject cfg = doc["cfg"].as<JsonObject>();
        for (JsonPair pair : cfg) {
            if (configSnapshotKeyIsSecret(pair.key().c_str())) {
                pair.value().set(CONFIG_SNAPSHOT_REDACTED);
            }
        }
    }
    return true;
}
