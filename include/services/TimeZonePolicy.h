#ifndef TIME_ZONE_POLICY_H
#define TIME_ZONE_POLICY_H

#include <stdint.h>
#include <stddef.h>

// Maps the stored (tz_offset, dst_offset) pair, as written by the web UI presets,
// to a POSIX TZ string with explicit DST rules.
//
// Why: Arduino-ESP32 configTime(gmt, dst, ...) builds "UTC-1DST" WITHOUT a rule,
// so newlib falls back to its built-in default rule (first Sun April - last Sun
// October), not the EU/US/AU rules the presets are labelled with. A pair that
// matches a known preset gets the correct rule; anything else returns nullptr and
// the caller keeps the old configTime() behaviour (backward compatible; the
// stored values and the API are unchanged). Pure, no Arduino dependency.
inline const char* tzPosixForOffsets(int32_t tzOffsetSec, int32_t dstOffsetSec) {
    if (dstOffsetSec != 3600) return nullptr;   // presets use a +1 h DST shift only
    switch (tzOffsetSec) {
        case 0:      return "GMT0BST,M3.5.0/1,M10.5.0";           // Europe/London
        case 3600:   return "CET-1CEST,M3.5.0,M10.5.0/3";         // Prague, Berlin
        case 7200:   return "EET-2EEST,M3.5.0/3,M10.5.0/4";       // Athens
        case -18000: return "EST5EDT,M3.2.0,M11.1.0";             // New York
        case -21600: return "CST6CDT,M3.2.0,M11.1.0";             // Chicago
        case -25200: return "MST7MDT,M3.2.0,M11.1.0";             // Denver
        case -28800: return "PST8PDT,M3.2.0,M11.1.0";             // Los Angeles
        case 36000:  return "AEST-10AEDT,M10.1.0,M4.1.0/3";       // Sydney
        default:     return nullptr;
    }
}

#endif
