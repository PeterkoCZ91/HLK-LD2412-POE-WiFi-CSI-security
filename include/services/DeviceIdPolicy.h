// Pure policy for the default MQTT client id (no Arduino includes).
// A fresh device gets "poe2412_<last 6 hex of base MAC>" so two units
// never collide on the broker / Home Assistant. Devices that already hold
// any stored config keep the legacy "poe2412_device" to avoid topic changes.
#ifndef DEVICE_ID_POLICY_H
#define DEVICE_ID_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define DEVICE_ID_PREFIX "poe2412_"
#define DEVICE_ID_MIN_BUF 15  // 8 prefix + 6 hex + NUL
// Size of Config::mqtt_id / Config::hostname (static_assert'ed in ConfigManager.cpp).
#define DEVICE_ID_FIELD_SIZE 40
#define DEVICE_HOSTNAME_FIELD_SIZE 33
#define DEVICE_HOSTNAME_PREFIX "poe2412-"
#define DEVICE_HOSTNAME_MIN_BUF 15  // 8 prefix + 6 hex + NUL
#define DEVICE_HOSTNAME_MAX_LEN 63  // RFC 1123 label limit

// Writes "poe2412_xxxxxx" (lowercase hex of mac[3..5]) into out.
// Returns false (out untouched or empty) on null args, too-small buffer, or an
// unusable MAC (last three bytes all zero = unset eFuse; would collide).
inline bool deviceIdFromMac(const uint8_t mac[6], char* out, size_t outLen) {
    if (!mac || !out || outLen < DEVICE_ID_MIN_BUF) return false;
    if ((mac[3] | mac[4] | mac[5]) == 0) { out[0] = '\0'; return false; }
    int n = snprintf(out, outLen, DEVICE_ID_PREFIX "%02x%02x%02x", mac[3], mac[4], mac[5]);
    if (n < 0 || (size_t)n >= outLen) { out[0] = '\0'; return false; }
    return true;
}

// Auto-assign only when no id is stored AND no other config is stored.
inline bool deviceIdShouldAutoAssign(bool hasStoredId, bool hasOtherStoredConfig) {
    return !hasStoredId && !hasOtherStoredConfig;
}

// Which well-known NVS keys exist (filled by ConfigManager from isKey()).
struct StoredConfigKeys {
    bool hasId;
    bool hasMqttServer;
    bool hasCsiSsid;
    bool hasAuthPass;
    bool hasHostname;
};

// A device is "fresh" when it has no mqtt_id and none of the other legacy keys.
inline bool deviceIsFresh(const StoredConfigKeys& k) {
    const bool hasOther = k.hasMqttServer || k.hasCsiSsid || k.hasAuthPass || k.hasHostname;
    return deviceIdShouldAutoAssign(k.hasId, hasOther);
}

// RFC 952/1123 hostname: 1..63 chars, [A-Za-z0-9-], no leading/trailing '-'.
inline bool hostnameIsValid(const char* h) {
    if (!h) return false;
    size_t n = 0;
    for (; h[n]; n++) {
        if (n >= DEVICE_HOSTNAME_MAX_LEN) return false;
        const char c = h[n];
        const bool alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && c != '-') return false;
    }
    if (n == 0) return false;
    return h[0] != '-' && h[n - 1] != '-';
}

// Writes "poe2412-xxxxxx" (lowercase hex of mac[3..5]). Same rejection rules as
// deviceIdFromMac (null, small buffer, zero MAC tail). Result is always valid.
inline bool hostnameFromMac(const uint8_t mac[6], char* out, size_t outLen) {
    if (!mac || !out || outLen < DEVICE_HOSTNAME_MIN_BUF) return false;
    if ((mac[3] | mac[4] | mac[5]) == 0) { out[0] = '\0'; return false; }
    int n = snprintf(out, outLen, DEVICE_HOSTNAME_PREFIX "%02x%02x%02x", mac[3], mac[4], mac[5]);
    if (n < 0 || (size_t)n >= outLen) { out[0] = '\0'; return false; }
    return hostnameIsValid(out);
}

#endif
