// Pure policy for CSI Wi-Fi join-mode fallback (no Arduino includes).
// A pinned csi_bssid/csi_channel that is wrong (or whose AP vanished), or an
// RSSI floor that excludes the only visible AP, used to mean permanent CSI
// Wi-Fi failure. This escalates, driven by consecutive failed association
// attempts:
//   PINNED   -> as configured (only reported when a pin is configured)
//   UNPINNED -> strongest AP, configured RSSI floor
//   RELAXED  -> strongest AP, RSSI floor relaxed to -127
// Return to the configured mode only after an association that lasted
// >= AP_FB_STABLE_MS (hysteresis; short flaps never reset the escalation).
// All time arithmetic is wrap-safe (TimePolicy.h).
#ifndef AP_FALLBACK_POLICY_H
#define AP_FALLBACK_POLICY_H

#include <stdint.h>
#include "services/TimePolicy.h"

#define AP_FB_PIN_FAILURES      6u        // failures before PINNED -> UNPINNED
#define AP_FB_PIN_MIN_MS        120000u   // ... and at least this long since first failure
#define AP_FB_RELAX_FAILURES    6u        // further failures before UNPINNED -> RELAXED
#define AP_FB_STABLE_MS         300000u   // association length that resets escalation
#define AP_FB_RELAXED_RSSI_DBM  (-127)

enum class ApJoinMode : uint8_t { PINNED = 0, UNPINNED = 1, RELAXED = 2 };

struct ApFallbackState {
    uint8_t  stage = 0;            // 0 configured, 1 unpinned, 2 relaxed
    uint32_t failures = 0;         // consecutive failed attempts
    uint32_t failuresAtStage1 = 0;
    uint32_t firstFailMs = 0;
    bool     haveFirst = false;
    bool     connected = false;
    uint32_t connectedSinceMs = 0;
};

inline ApJoinMode apFallbackMode(const ApFallbackState& s, bool pinConfigured) {
    if (s.stage >= 2) return ApJoinMode::RELAXED;
    if (s.stage == 1) return ApJoinMode::UNPINNED;
    return pinConfigured ? ApJoinMode::PINNED : ApJoinMode::UNPINNED;
}

// Register one failed association attempt. Returns the resulting mode
// (compare with the previous one to detect a transition).
inline ApJoinMode apFallbackOnFailure(ApFallbackState& s, uint32_t now, bool pinConfigured) {
    s.connected = false;
    if (!s.haveFirst) { s.haveFirst = true; s.firstFailMs = now; }
    if (s.failures < 0xFFFFFFFFu) s.failures++;
    if (s.stage == 0) {
        if (pinConfigured) {
            if (s.failures >= AP_FB_PIN_FAILURES &&
                elapsedMs(now, s.firstFailMs) >= AP_FB_PIN_MIN_MS) {
                s.stage = 1;
                s.failuresAtStage1 = s.failures;
            }
        } else if (s.failures >= AP_FB_RELAX_FAILURES) {
            s.stage = 2;  // nothing to unpin: go straight to the relaxed floor
        }
    } else if (s.stage == 1) {
        if (s.failures - s.failuresAtStage1 >= AP_FB_RELAX_FAILURES) s.stage = 2;
    }
    return apFallbackMode(s, pinConfigured);
}

// Association established (call on every disconnected->connected edge).
inline void apFallbackOnConnected(ApFallbackState& s, uint32_t now) {
    if (s.connected) return;
    s.connected = true;
    s.connectedSinceMs = now;
}

// Association lost. A long-lived association resets the escalation; a short
// one keeps it (hysteresis). Returns the resulting mode.
inline ApJoinMode apFallbackOnDisconnected(ApFallbackState& s, uint32_t now, bool pinConfigured) {
    if (s.connected && elapsedMs(now, s.connectedSinceMs) >= AP_FB_STABLE_MS) {
        s.stage = 0;
        s.failures = 0;
        s.failuresAtStage1 = 0;
        s.haveFirst = false;
    }
    s.connected = false;
    return apFallbackMode(s, pinConfigured);
}

// RSSI floor for a mode: configured floor except RELAXED.
inline int apFallbackRssiFloor(ApJoinMode m, int configuredFloor) {
    return m == ApJoinMode::RELAXED ? AP_FB_RELAXED_RSSI_DBM : configuredFloor;
}

#endif
