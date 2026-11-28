#ifndef RADAR_PRESENCE_POLICY_H
#define RADAR_PRESENCE_POLICY_H

#include <stdint.h>

// Čistá rozhodovací logika vytažená z LD2412Service::update()/getData()
// (beze změny chování, bez Arduina/FreeRTOS), aby šla testovat nativně.
// LD2412Service drží stav (členy) a volá tyto funkce pod svým mutexem.

enum class PresenceState {
    IDLE,
    PRESENCE_DETECTED,
    HOLD_TIMEOUT,
    TAMPER
};

enum class MotionType {
    NONE,
    STATIONARY,
    MOVING
};

enum class MotionDirection {
    STATIC,
    APPROACHING,
    RECEDING,
    UNKNOWN
};

// --- Sanity clamp polí snímku -------------------------------------------------
// LD2412: vzdálenost 0..600 cm, energie 0..100; mimo rozsah = chybí (-1), aby
// poškozený UART bajt (např. 0xFFFF cm) neprotekl do zón/alarmu.
inline int ld2412ClampDistance(int cm) { return (cm < 0 || cm > 600) ? -1 : cm; }
inline int ld2412ClampEnergy(int e)    { return (e < 0 || e > 100) ? -1 : e; }

// Cílový stav radaru: 0=nic, 1=pohyb, 2=statika, 3=obojí.
inline bool ld2412HasMoving(int state) { return state == 1 || state == 3; }
inline bool ld2412HasStatic(int state) { return state == 2 || state == 3; }

// Priorita vzdálenosti: pohyb > statika, jinak 0.
inline uint16_t ld2412PickDistance(int state, int movDist, int statDist) {
    if (ld2412HasMoving(state) && movDist > 0) return (uint16_t)movDist;
    if (ld2412HasStatic(state) && statDist > 0) return (uint16_t)statDist;
    return 0;
}

inline MotionType ld2412MotionType(bool hasMoving, bool hasStatic, uint8_t movEnergy) {
    if (hasMoving && movEnergy > 10) return MotionType::MOVING;
    if (hasStatic) return MotionType::STATIONARY;
    return MotionType::NONE;
}

// Pet immunity: pod 2 m se detekce zahodí, pokud pohyb i statika jsou pod
// minimální energií (nebo chybí). minEnergy 0 = vypnuto.
inline bool ld2412PetImmunityRejects(bool isDetected, uint8_t minEnergy, uint16_t dist,
                                     bool hasMoving, bool hasStatic,
                                     uint8_t movEnergy, uint8_t statEnergy) {
    if (!(isDetected && minEnergy > 0 && dist < 200)) return false;
    bool movBelow = (!hasMoving || movEnergy < minEnergy);
    bool statBelow = (!hasStatic || statEnergy < minEnergy);
    return movBelow && statBelow;
}

// --- Vyhlazení vzdálenosti (průměr posledních N nenulových vzorků) -------------
// history/index jsou členy služby; při nedetekci se historie maže.
template <int N>
inline uint16_t ld2412SmoothDistance(uint16_t (&history)[N], uint8_t& index,
                                     bool isDetected, uint16_t dist) {
    if (isDetected && dist > 0) {
        history[index] = dist;
        index = (uint8_t)((index + 1) % N);
        uint32_t sum = 0;
        uint8_t count = 0;
        for (int i = 0; i < N; i++) {
            if (history[i] > 0) {
                sum += history[i];
                count++;
            }
        }
        if (count > 0) return (uint16_t)(sum / count);
        return dist;
    }
    for (int i = 0; i < N; i++) history[i] = 0;
    return dist;
}

// --- Směr pohybu (trend každých >350 ms) ---------------------------------------
// trendStart = vzdálenost na začátku úseku; prah ±10 cm. Vrací nový směr,
// upravuje trendStart. Volající hlídá časový interval.
constexpr int LD2412_TREND_THRESHOLD_CM = 10;
inline MotionDirection ld2412TrendStep(uint16_t& trendStart, bool isDetected, uint16_t dist) {
    if (isDetected && dist > 0) {
        if (trendStart == 0) {
            trendStart = dist;
            return MotionDirection::STATIC;
        }
        int delta = (int)dist - (int)trendStart;
        MotionDirection d;
        if (delta < -LD2412_TREND_THRESHOLD_CM) d = MotionDirection::APPROACHING;
        else if (delta > LD2412_TREND_THRESHOLD_CM) d = MotionDirection::RECEDING;
        else d = MotionDirection::STATIC;
        trendStart = dist;
        return d;
    }
    trendStart = 0;
    return MotionDirection::UNKNOWN;
}

// --- Stavový automat přítomnosti ------------------------------------------------
// IDLE -> PRESENCE_DETECTED při první detekci; zpět do HOLD až po 3 po sobě
// jdoucích minutí (single-frame dropout nesmí shodit detekci); HOLD vyprší do IDLE
// po holdTime od vstupu. Vrací true při změně stavu (-> _stateChanged).
constexpr uint8_t LD2412_MISSES_BEFORE_HOLD = 3;

struct PresenceFsm {
    PresenceState state = PresenceState::IDLE;
    unsigned long lastDetectionTime = 0;
    unsigned long holdStartTime = 0;
    uint8_t consecutiveMisses = 0;
};

inline bool ld2412PresenceStep(PresenceFsm& f, bool isDetected, unsigned long now,
                               unsigned long holdTime) {
    switch (f.state) {
        case PresenceState::IDLE:
            if (isDetected) {
                f.state = PresenceState::PRESENCE_DETECTED;
                f.lastDetectionTime = now;
                f.consecutiveMisses = 0;
                return true;
            }
            break;
        case PresenceState::TAMPER:
            break;  // řeší se jinde (getData)
        case PresenceState::PRESENCE_DETECTED:
            if (isDetected) {
                f.lastDetectionTime = now;
                f.consecutiveMisses = 0;
            } else {
                f.consecutiveMisses++;
                if (f.consecutiveMisses >= LD2412_MISSES_BEFORE_HOLD) {
                    f.holdStartTime = now;
                    f.state = PresenceState::HOLD_TIMEOUT;
                    return true;
                }
            }
            break;
        case PresenceState::HOLD_TIMEOUT:
            if (isDetected) {
                f.state = PresenceState::PRESENCE_DETECTED;
                f.lastDetectionTime = now;
                f.consecutiveMisses = 0;
                return true;
            } else if ((unsigned long)(now - f.holdStartTime) > holdTime) {
                f.state = PresenceState::IDLE;
                return true;
            }
            break;
    }
    return false;
}

// --- Čerstvost dat pro getData() -----------------------------------------------
// Bez snímku novějšího než timeout je výstup valid=false (zmrzlá detekce se
// nesmí přehrávat donekonečna po odpojení radaru).
inline bool ld2412DataFresh(bool everGotData, unsigned long now, unsigned long lastValid,
                            unsigned long timeoutMs) {
    return everGotData && (unsigned long)(now - lastValid) <= timeoutMs;
}

#endif // RADAR_PRESENCE_POLICY_H
