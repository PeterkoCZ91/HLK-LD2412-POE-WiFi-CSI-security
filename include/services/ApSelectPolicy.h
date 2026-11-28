// Pure helpers for CSI Wi-Fi AP selection (no Arduino includes).
// - BSSID parse/format/validate for the optional `csi_bssid` pin
// - channel validation for the optional `csi_channel` hint
// - "pick best AP" decision (strongest RSSI above a floor; ties -> first seen)
#ifndef AP_SELECT_POLICY_H
#define AP_SELECT_POLICY_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// APs weaker than this are ignored by the connect scan (unusable anyway).
#define AP_SELECT_MIN_RSSI_DBM (-90)
#define AP_SELECT_BSSID_STR_LEN 17  // "XX:XX:XX:XX:XX:XX" without NUL

static inline int apHexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// True if the 6 bytes are a usable unicast BSSID: not all-zero, not
// broadcast, and the multicast bit (LSB of first octet) is clear.
inline bool apBssidUsable(const uint8_t b[6]) {
    if (!b) return false;
    bool allZero = true, allFf = true;
    for (int i = 0; i < 6; i++) {
        if (b[i] != 0x00) allZero = false;
        if (b[i] != 0xFF) allFf = false;
    }
    if (allZero || allFf) return false;
    return (b[0] & 0x01) == 0;
}

// Strict "XX:XX:XX:XX:XX:XX" (either hex case). Returns false and leaves
// out untouched on any malformed or unusable input (empty string = false;
// callers treat empty as "feature off" before calling).
inline bool apParseBssid(const char* s, uint8_t out[6]) {
    if (!s || !out) return false;
    uint8_t tmp[6];
    for (int i = 0; i < 6; i++) {
        int hi = apHexVal(s[i * 3]);
        if (hi < 0) return false;
        int lo = apHexVal(s[i * 3 + 1]);
        if (lo < 0) return false;
        tmp[i] = (uint8_t)((hi << 4) | lo);
        char sep = s[i * 3 + 2];
        if (i < 5) { if (sep != ':') return false; }
        else       { if (sep != '\0') return false; }
    }
    if (!apBssidUsable(tmp)) return false;
    for (int i = 0; i < 6; i++) out[i] = tmp[i];
    return true;
}

// Uppercase "XX:XX:XX:XX:XX:XX" + NUL; needs outLen >= 18.
inline bool apFormatBssid(const uint8_t b[6], char* out, size_t outLen) {
    if (!b || !out || outLen < AP_SELECT_BSSID_STR_LEN + 1) return false;
    snprintf(out, outLen, "%02X:%02X:%02X:%02X:%02X:%02X",
             b[0], b[1], b[2], b[3], b[4], b[5]);
    return true;
}

// 0 = auto (any channel); 1..13 = 2.4 GHz channel hint.
inline bool apChannelValid(int ch) { return ch >= 0 && ch <= 13; }

// Validation of the pin fields submitted to POST /api/csi/wifi.
// bssidIn: nullptr = field absent (keep), "" = clear, else strict XX:XX:...
// chanIn : nullptr = field absent (keep), "" or "0" = auto, else decimal 1..13
// Returns false on any invalid input; out is only written on success.
struct ApPinInput {
    bool    setBssid = false;
    char    bssid[AP_SELECT_BSSID_STR_LEN + 1] = "";  // uppercase, "" = clear
    bool    setChannel = false;
    uint8_t channel = 0;
};

inline bool apValidatePinInput(const char* bssidIn, const char* chanIn, ApPinInput& out) {
    ApPinInput r;
    if (bssidIn) {
        r.setBssid = true;
        if (bssidIn[0] != '\0') {
            uint8_t b[6];
            if (!apParseBssid(bssidIn, b)) return false;
            apFormatBssid(b, r.bssid, sizeof(r.bssid));
        }
    }
    if (chanIn) {
        r.setChannel = true;
        if (chanIn[0] != '\0') {
            int v = 0;
            size_t n = 0;
            for (; chanIn[n]; n++) {
                if (chanIn[n] < '0' || chanIn[n] > '9' || n >= 3) return false;
                v = v * 10 + (chanIn[n] - '0');
            }
            if (!apChannelValid(v)) return false;
            r.channel = (uint8_t)v;
        }
    }
    out = r;
    return true;
}

#endif
