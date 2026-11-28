#ifndef OTA_ROLLBACK_POLICY_H
#define OTA_ROLLBACK_POLICY_H

#include <stdint.h>
#include "services/TimePolicy.h"

// OTA rollback validation policy (pure, no Arduino/IDF).
//
// Background: arduino-esp32 calls esp_ota_mark_app_valid_cancel_rollback()
// from initArduino(), i.e. before setup(), unless the sketch overrides
// verifyRollbackLater() to return true. With the override in place a freshly
// OTA-flashed image stays in PENDING_VERIFY and any reset before validation
// (panic, task WDT, power loss, DMS restart) makes the bootloader fall back to
// the previous slot. This header decides WHEN the running image may be
// declared good, and when it is declared bad.
//
// Health = main loop running + network up (Ethernet link/IP or CSI Wi-Fi IP)
// + web server alive. MQTT is deliberately NOT part of it: an unreachable
// broker is an environment problem, not a defect of the image, and must never
// leave a good image unvalidated (a later restart would roll back to the old
// firmware).
//
// Validate: health continuously true for holdMs (any unhealthy sample restarts
// the window). Rollback: only if the image is still unvalidated after
// deadlineMs of uptime AND health was never observed even once (the image is
// not functional). Otherwise never roll back. All timestamps are millis()-style
// wrapping counters; only differences are used (TimePolicy.h).

struct OtaHealthInput {
    bool loopRunning;  // main loop is executing (true whenever sampled from it)
    bool networkUp;    // ETH link + IP, or CSI Wi-Fi associated with an IP
    bool webAlive;     // web server started
};

inline bool otaHealthy(const OtaHealthInput& in) {
    return in.loopRunning && in.networkUp && in.webAlive;
}

enum class OtaDecision : uint8_t {
    Wait,      // keep observing
    Validate,  // mark the app valid, cancel rollback
    Rollback,  // mark invalid and reboot into the previous slot
};

class OtaValidationPolicy {
public:
    // bootMs: millis() at boot (uptime origin for the hard deadline).
    OtaValidationPolicy(uint32_t bootMs, uint32_t holdMs, uint32_t deadlineMs)
        : _boot(bootMs), _hold(holdMs), _deadline(deadlineMs) {}

    OtaDecision update(uint32_t now, const OtaHealthInput& in) {
        if (otaHealthy(in)) {
            _everHealthy = true;
            if (!_running) { _since = now; _running = true; }
            if (elapsedMs(now, _since) >= _hold) return OtaDecision::Validate;
        } else {
            _running = false;
        }
        if (!_everHealthy && elapsedMs(now, _boot) >= _deadline)
            return OtaDecision::Rollback;
        return OtaDecision::Wait;
    }

    bool everHealthy() const { return _everHealthy; }

private:
    uint32_t _boot, _hold, _deadline;
    uint32_t _since = 0;
    bool _running = false;
    bool _everHealthy = false;
};

#endif
