#ifndef DMS_POLICY_H
#define DMS_POLICY_H

#include <stdint.h>

// v5.4.1 (navrh 2026-07-18, bod 2A): dms_count reset policy. The counter may
// only reset after a REAL publish succeeded since boot — _lastPublish is
// initialized to millis() in MQTTService::begin() to avoid a false DMS
// trigger, so "publish not stale" alone is true seconds after every boot and
// the DMS_MAX_RESTARTS cap never accumulated across the restart loop
// (observed: 8-10 consecutive dms_no_mqtt_publish resets on both test nodes
// during broker outages, ~31.5 min apart, degraded mode never reached).
inline bool dmsShouldResetCounter(uint8_t restarts, bool publishedSinceBoot,
                                  bool publishStale) {
    return restarts > 0 && publishedSinceBoot && !publishStale;
}

// v5.7.4: publish age as seen from loop(). `now` is sampled at the top of
// loop(), but _lastPublish is stamped with millis() by whichever task
// publishes — so it can land a few ms AFTER `now`. Plain unsigned
// `now - last` then wraps to ~4294967 s and DMS fires a forced reconnect
// every pass (observed on a lab node after v5.7.2 dropped the old "< 30 days"
// clamp: 50 reconnects in 14 min, log full of "publish stale 4294967s").
// A stamp up to DMS_LATE_STAMP_TOLERANCE_MS ahead of `now` is read as age 0.
// Anything further "ahead" is NOT a late stamp but a genuinely old one (age
// above ~24.8 days wraps into the negative int32 range), so it returns the
// plain unsigned difference and stays stale instead of silently looking fresh.
constexpr uint32_t DMS_LATE_STAMP_TOLERANCE_MS = 5000;

inline uint32_t dmsPublishAgeMs(uint32_t now, uint32_t lastPublish) {
    uint32_t diff = now - lastPublish;
    int32_t signedDiff = (int32_t)diff;
    if (signedDiff < 0 && signedDiff >= -(int32_t)DMS_LATE_STAMP_TOLERANCE_MS) {
        return 0u;
    }
    return diff;
}

#endif
