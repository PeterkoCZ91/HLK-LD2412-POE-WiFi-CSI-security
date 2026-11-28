#ifndef BOOT_LOOP_POLICY_H
#define BOOT_LOOP_POLICY_H

#include <stdint.h>
#include "TimePolicy.h"

// Ochrana proti boot-loopu (vzor ESPHome safe_mode num_attempts / WLED bootloop-recovery).
//
// Čítač "rychlých" restartů žije v RTC_NOINIT paměti (přežije panic, WDT i SW reset,
// ne výpadek napájení). Čte se hned na začátku setup(), před spuštěním služeb.
//   - počítá se jen pád (panic / task-wdt / int-wdt / other-wdt / brownout / SW reset bez
//     úmyslu), po kterém předchozí běh trval < FAST_UPTIME_S,
//   - power-on, tlačítko EN, deep-sleep a úmyslný restart (safeRestart: /api/restart, OTA,
//     ArduinoOTA) čítač nulují,
//   - pád po delším běhu čítač také nuluje (nejde o smyčku),
//   - >= SAFE_MODE_COUNT => safe mode (jen Ethernet, web, OTA, MQTT status),
//   - >= ROLLBACK_COUNT  => navíc rollback OTA obrazu, pokud je pending-verify,
//   - po STABLE_MS souvislého běhu se čítač nuluje (safe mode se opouští restartem).
// Čisté, bez Arduina, pokryté test_boot_loop_policy. RTC instance a esp_* volání jsou v main.cpp.

enum class BootReason : uint8_t {
    Unknown = 0, PowerOn, External, Software, Panic, IntWdt, TaskWdt, OtherWdt,
    DeepSleep, Brownout, Sdio
};

static constexpr uint32_t BOOTLOOP_MAGIC        = 0x424C5031u;   // "BLP1"
static constexpr uint8_t  BOOTLOOP_SAFE_COUNT   = 3;
static constexpr uint8_t  BOOTLOOP_ROLLBACK_COUNT = 6;
static constexpr uint32_t BOOTLOOP_FAST_UPTIME_S = 60;
static constexpr uint32_t BOOTLOOP_STABLE_MS    = 600000;   // 10 min

struct BootLoopRecord {
    uint32_t magic;
    uint8_t  count;
    uint8_t  lastReason;     // BootReason poslední vyhodnocený reset
    uint8_t  intentional;    // 1 = další reset je úmyslný (safeRestart / OTA)
    uint8_t  pad;
    uint32_t uptimeS;        // uptime aktuálního běhu v s (RTC_NOINIT přežije reset)
    uint32_t check;
};

struct BootLoopState {
    uint8_t    count;
    bool       safeMode;
    bool       rollback;     // true = požádat o rollback (jen když je obraz pending-verify)
    BootReason lastReason;
};

inline uint32_t bootLoopChecksum(const BootLoopRecord& r) {
    return r.magic ^ ((uint32_t)r.count << 8) ^ ((uint32_t)r.lastReason << 16) ^
           ((uint32_t)r.intentional << 24) ^ (r.uptimeS * 2654435761u) ^ 0x5AFE100Fu;
}

inline void bootLoopSeal(BootLoopRecord& r) {
    r.magic = BOOTLOOP_MAGIC;
    r.pad = 0;
    r.check = bootLoopChecksum(r);
}

inline bool bootLoopRecordValid(const BootLoopRecord& r) {
    return r.magic == BOOTLOOP_MAGIC && r.check == bootLoopChecksum(r);
}

// Poznamená uptime běžícího firmwaru (volat z loop(), stačí 1x za sekundu).
// Při příštím startu je to doba, jakou předchozí běh vydržel — RTC_DATA_ATTR
// proměnné se při resetu nuluje, tohle je RTC_NOINIT záznam, takže přežije.
inline void bootLoopNoteUptime(BootLoopRecord& r, uint32_t uptimeS) {
    if (!bootLoopRecordValid(r)) { r.count = 0; r.lastReason = 0; r.intentional = 0; }
    r.uptimeS = uptimeS;
    bootLoopSeal(r);
}

// Uptime předchozího běhu; known=false, když záznam nebyl platný (první start po
// aktualizaci s jiným rozložením, poškozená RTC paměť).
inline uint32_t bootLoopPrevUptimeS(const BootLoopRecord& r, bool& known) {
    known = bootLoopRecordValid(r);
    return known ? r.uptimeS : 0;
}

// Další reset je úmyslný (volat těsně před restartem).
inline void bootLoopMarkIntentional(BootLoopRecord& r) {
    if (!bootLoopRecordValid(r)) { r.count = 0; r.lastReason = 0; }
    r.intentional = 1;
    bootLoopSeal(r);
}

// Souvislý běh STABLE_MS => čítač na nulu.
inline void bootLoopMarkStable(BootLoopRecord& r) {
    r.count = 0;
    r.intentional = 0;
    bootLoopSeal(r);
}

// Latch "běžíme dost dlouho" (wrap-safe, volat každý průchod loop()).
inline bool bootLoopStableReached(bool& done, uint32_t nowMs, uint32_t bootMs) {
    if (!done && elapsedMs(nowMs, bootMs) >= BOOTLOOP_STABLE_MS) done = true;
    return done;
}

// Vyhodnocení při startu. prevUptimeKnown=false => RTC uptime tracker nebyl platný
// (pád před jeho armováním) => pád se počítá jako rychlý.
inline BootLoopState bootLoopEvaluate(BootLoopRecord& r, BootReason reason,
                                      bool prevUptimeKnown, uint32_t prevUptimeS) {
    const bool valid = bootLoopRecordValid(r);
    uint8_t count = valid ? r.count : 0;
    const bool intentional = valid && r.intentional != 0;

    bool crash = false;
    switch (reason) {
        case BootReason::Panic: case BootReason::IntWdt: case BootReason::TaskWdt:
        case BootReason::OtherWdt: case BootReason::Brownout:
            crash = true; break;
        case BootReason::Software:
            if (intentional) count = 0; else crash = true;
            break;
        case BootReason::PowerOn: case BootReason::External: case BootReason::DeepSleep:
            count = 0; break;
        default: break;   // Unknown / Sdio: čítač beze změny
    }
    if (crash) {
        const bool fast = !prevUptimeKnown || prevUptimeS < BOOTLOOP_FAST_UPTIME_S;
        if (!fast) count = 0;
        else if (count < 255) count++;
    }

    r.count = count;
    r.lastReason = (uint8_t)reason;
    r.intentional = 0;
    r.uptimeS = 0;   // nový běh začíná od nuly; loop() ho průběžně obnovuje
    bootLoopSeal(r);

    BootLoopState s;
    s.count = count;
    s.safeMode = count >= BOOTLOOP_SAFE_COUNT;
    s.rollback = count >= BOOTLOOP_ROLLBACK_COUNT;
    s.lastReason = reason;
    return s;
}

inline const char* bootReasonName(BootReason r) {
    switch (r) {
        case BootReason::PowerOn:   return "power_on";
        case BootReason::External:  return "external";
        case BootReason::Software:  return "software";
        case BootReason::Panic:     return "panic";
        case BootReason::IntWdt:    return "int_wdt";
        case BootReason::TaskWdt:   return "task_wdt";
        case BootReason::OtherWdt:  return "other_wdt";
        case BootReason::DeepSleep: return "deep_sleep";
        case BootReason::Brownout:  return "brownout";
        case BootReason::Sdio:      return "sdio";
        default:                    return "unknown";
    }
}

#endif
