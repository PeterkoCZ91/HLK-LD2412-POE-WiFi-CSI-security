#ifndef CONFIG_IMPORT_VALIDATION_H
#define CONFIG_IMPORT_VALIDATION_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

inline bool configImportTextFits(const char* value, size_t minLen, size_t maxLen) {
    if (value == nullptr) return false;
    const size_t len = strlen(value);
    return len >= minLen && len <= maxLen;
}

inline bool configImportValueIsRedacted(const char* value) {
    return value != nullptr && strcmp(value, "***") == 0;
}

inline bool configImportWebhookValid(const char* value) {
    if (value == nullptr) return false;
    if (*value == '\0') return true;  // prázdná = smazat webhook
    const size_t len = strlen(value);
    if (len <= 8 || len > 255) return false;  // buffer 256 vč. terminátoru
    return strncmp(value, "https://", 8) == 0;  // NotificationService mluví jen TLS
}

inline bool configImportPortValid(const char* value) {
    if (!configImportTextFits(value, 1, 5)) return false;
    uint32_t port = 0;
    for (const char* p = value; *p; ++p) {
        if (*p < '0' || *p > '9') return false;
        port = port * 10u + static_cast<uint32_t>(*p - '0');
    }
    return port >= 1u && port <= 65535u;
}

inline bool configImportIpv4OrEmptyValid(const char* value) {
    if (value == nullptr) return false;
    if (*value == '\0') return true;

    uint8_t octets = 0;
    const char* p = value;
    while (*p) {
        if (octets == 4) return false;
        uint16_t number = 0;
        uint8_t digits = 0;
        while (*p >= '0' && *p <= '9') {
            number = static_cast<uint16_t>(number * 10u + static_cast<uint16_t>(*p - '0'));
            if (++digits > 3 || number > 255) return false;
            ++p;
        }
        if (digits == 0) return false;
        ++octets;
        if (*p == '\0') break;
        if (*p++ != '.') return false;
        if (*p == '\0') return false;
    }
    return octets == 4;
}

// Neprázdná platná IPv4 (static ip/gateway nesmí být prázdné).
inline bool configIpv4Valid(const char* value) {
    return value != nullptr && *value != '\0' && configImportIpv4OrEmptyValid(value);
}

// MQTT client id / topic prefix: [A-Za-z0-9_-], 1..30 znaků. '/', '+', '#' by
// rozbily témata, mezera/Markdown znaky notifikace.
inline bool configMqttIdValid(const char* value) {
    if (!configImportTextFits(value, 1, 30)) return false;
    for (const char* p = value; *p; ++p) {
        const char c = *p;
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

inline bool configImportScheduleValid(const char* value) {
    if (value == nullptr) return false;
    if (*value == '\0') return true;
    if (strlen(value) != 5 || value[2] != ':') return false;
    if (value[0] < '0' || value[0] > '9' ||
        value[1] < '0' || value[1] > '9' ||
        value[3] < '0' || value[3] > '9' ||
        value[4] < '0' || value[4] > '9') return false;
    const uint8_t hour = static_cast<uint8_t>((value[0] - '0') * 10 + value[1] - '0');
    const uint8_t minute = static_cast<uint8_t>((value[3] - '0') * 10 + value[4] - '0');
    return hour <= 23 && minute <= 59;
}

// Přihlašovací jméno/heslo: 4..19 znaků (auth_user/auth_pass mají buffer 20 B vč.
// terminátoru; delší hodnota by se v RAM oříznula a po změně by nešlo přihlásit).
inline bool configAuthCredentialValid(const char* value) {
    return configImportTextFits(value, 4, 19);
}

// Seznam zón (JSON) se ukládá do NVS jako jeden string; saveZonesToNVS() ho při
// délce >= 1000 zahodí. API i import proto musí odmítnout vše, co se nevejde.
static const size_t CONFIG_ZONES_JSON_MAX_LEN = 999;
inline bool configZonesJsonFits(size_t len) {
    return len >= 1 && len <= CONFIG_ZONES_JSON_MAX_LEN;
}

// Striktní celé číslo 0..maxVal (jen číslice, max 6 znaků). Záporná/obří hodnota
// přes String::toInt() * 1000 uložená do unsigned long by se zalomila na ~49 dní.
inline bool configParseBoundedUInt(const char* s, long maxVal, long& out) {
    if (s == nullptr) return false;
    const size_t len = strlen(s);
    if (len == 0 || len > 6) return false;
    long v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (s[i] - '0');
    }
    if (v > maxVal) return false;
    out = v;
    return true;
}

// Meze /api/security/config (shodné s min/max v UI).
static const long SEC_ANTIMASK_MAX_S = 3600;
static const long SEC_LOITER_MAX_S = 3600;
static const long SEC_HEARTBEAT_MAX_H = 24;

inline bool configImportRadarResolutionValid(float value) {
    return value == 0.20f || value == 0.50f || value == 0.75f;
}

// sse_auth: klíč chybí v NVS (starší firmware / nový uzel) => auth zapnuta.
// Vypnout ji lze jen výslovně uloženou hodnotou false.
inline bool configSseAuthResolve(bool keyPresent, bool storedValue) {
    return keyPresent ? storedValue : true;
}

#endif
