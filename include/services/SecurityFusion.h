#ifndef SECURITY_FUSION_H
#define SECURITY_FUSION_H

#include <stdint.h>
#include <stddef.h>
#include <algorithm>

// Čistá rozhodovací logika vytažená z SecurityMonitor::processRadarData()
// (beze změny chování, bez Arduina/FreeRTOS/Stringu), aby šla testovat nativně.
// SecurityMonitor drží stav (členy) a volá tyto funkce; logování (DBG) a
// notifikace zůstávají v něm.

// --- Zdroj fúze (bitmaska) ---------------------------------------------------
// bit0 = radar, bit1 = CSI variance, bit2 = CSI MLP.
inline const char* securityFusionSourceName(uint8_t source) {
    switch (source & 0x7) {
        case 0: return "none";
        case 1: return "radar";
        case 2: return "csi";
        case 3: return "radar+csi";
        case 4: return "ml";
        case 5: return "radar+ml";
        case 6: return "csi+ml";
        case 7: return "all";
        default: return "none";
    }
}

// --- Pet immunity ------------------------------------------------------------
// Energie pod prahem (a > 0) se nuluje; threshold 0 = vypnuto.
inline uint8_t securityPetImmunity(uint8_t energy, uint8_t threshold) {
    if (threshold > 0 && energy > 0 && energy < threshold) return 0;
    return energy;
}

// --- Výběr zóny --------------------------------------------------------------
// První povolená zóna, do níž distance padne (min <= d <= max); jinak -1.
// Šablona nad libovolným kontejnerem s .enabled/.min_cm/.max_cm.
template <class Zones>
inline int securityPickZone(const Zones& zones, uint16_t distance) {
    if (distance == 0) return -1;
    for (size_t i = 0; i < zones.size(); i++) {
        if (zones[i].enabled && distance >= zones[i].min_cm && distance <= zones[i].max_cm) {
            return (int)i;
        }
    }
    return -1;
}

// --- Static reflector filter (zóna s alarm_behavior == 3) ---------------------
// Lepivá hystereze: zapne se hned při move_energy < prah, vypne až po
// `clearFrames` po sobě jdoucích snímcích s move_energy >= prah.
struct StaticFilterState {
    bool filtered = false;
    uint8_t moveFrames = 0;
};
enum class StaticFilterEvent : uint8_t { NONE, TURNED_ON, CLEARED };

inline StaticFilterEvent securityStaticFilterStep(StaticFilterState& st, bool inFilterZone,
                                                  uint16_t distance, uint8_t moveEnergy,
                                                  uint8_t energyThreshold, uint8_t clearFrames) {
    StaticFilterEvent ev = StaticFilterEvent::NONE;
    if (inFilterZone && distance > 0) {
        if (moveEnergy < energyThreshold) {
            if (!st.filtered) ev = StaticFilterEvent::TURNED_ON;
            st.filtered = true;
            st.moveFrames = 0;
        } else {
            if (st.moveFrames < 255) st.moveFrames++;
            if (st.filtered && st.moveFrames >= clearFrames) {
                st.filtered = false;
                ev = StaticFilterEvent::CLEARED;
            }
        }
    } else {
        st.filtered = false;
        st.moveFrames = 0;
    }
    return ev;
}

// --- Fúze radar + CSI --------------------------------------------------------
constexpr uint8_t  SEC_CSI_SUPPRESS_FRAMES = 6;     // snímků nesouhlasu CSI, než se potlačí radar
constexpr float    SEC_CSI_ONLY_MIN_SCORE = 0.4f;   // min. composite score pro CSI-only
constexpr unsigned long SEC_CSI_ONLY_HOLD_MS = 3000; // CSI samo musí vydržet, než ho fúze přijme

struct FusionState {
    bool presence = false;
    float confidence = 0.0f;
    uint8_t source = 0;          // bitmaska radar|csi|ml
    uint8_t suppressCount = 0;   // debounce potlačení radaru
    unsigned long csiOnlyStart = 0;
};

struct FusionInputs {
    bool radarSees = false;
    bool csiSees = false;
    bool mlSees = false;         // mlEnabled && mlMotion
    float csiScore = 0.0f;       // composite score
    float csiBreathing = 0.0f;
    float mlProb = 0.0f;
    float mlThreshold = 0.5f;
    unsigned long now = 0;
};

// Co se má zalogovat (logování samo zůstává v SecurityMonitor).
enum class FusionNote : uint8_t {
    NONE,
    RADAR_SUPPRESSED,      // suppressCount == 6 nebo % 200 == 0 (vlastní podmínka už splněna)
    CSI_ONLY_REJECTED,     // gate přes fusionDbgGate
    CSI_HOLD,              // gate
    CSI_DEBOUNCE,          // gate
    ML_ONLY                // gate
};

struct FusionResult {
    FusionNote note = FusionNote::NONE;
    unsigned long csiOnlyDuration = 0;  // pro CSI_HOLD / CSI_DEBOUNCE
    unsigned long holdMs = 0;
};

// Jedna iterace fúze, přesně původní větve processRadarData().
inline FusionResult securityFusionStep(FusionState& s, const FusionInputs& in) {
    FusionResult r;
    s.source = (in.radarSees ? 1 : 0) | (in.csiSees ? 2 : 0) | (in.mlSees ? 4 : 0);

    if (in.radarSees && in.csiSees) {
        // Obě primární cesty souhlasí — vysoká jistota, MLP jako booster.
        s.presence = true;
        s.confidence = 0.9f + 0.1f * std::min(in.csiScore, 1.0f);
        if (in.mlSees) s.confidence = 1.0f;  // trojí shoda
        s.suppressCount = 0;
        s.csiOnlyStart = 0;
    } else if (in.radarSees && !in.csiSees) {
        if (in.mlSees) {
            s.presence = true;
            s.confidence = 0.6f + 0.2f * in.mlProb;
            s.suppressCount = 0;
        } else {
            if (s.suppressCount < 255) s.suppressCount++;
            if (s.suppressCount >= SEC_CSI_SUPPRESS_FRAMES) {
                s.presence = false;
                s.confidence = 0.2f;
                if (s.suppressCount == SEC_CSI_SUPPRESS_FRAMES || s.suppressCount % 200 == 0)
                    r.note = FusionNote::RADAR_SUPPRESSED;
            } else {
                s.presence = true;
                s.confidence = 0.5f;
            }
        }
    } else if (!in.radarSees && in.csiSees) {
        s.suppressCount = 0;
        if (in.csiScore < SEC_CSI_ONLY_MIN_SCORE && !in.mlSees) {
            s.presence = false;
            s.confidence = 0.1f;
            s.csiOnlyStart = 0;
            r.note = FusionNote::CSI_ONLY_REJECTED;
        } else {
            if (s.csiOnlyStart == 0) s.csiOnlyStart = in.now;
            unsigned long dur = in.now - s.csiOnlyStart;
            // Souhlas MLP zkrátí držení z 3000 ms na 1000 ms.
            unsigned long holdMs = in.mlSees ? (SEC_CSI_ONLY_HOLD_MS / 3) : SEC_CSI_ONLY_HOLD_MS;
            r.csiOnlyDuration = dur;
            r.holdMs = holdMs;
            if (dur >= holdMs) {
                s.presence = true;
                s.confidence = 0.4f + 0.3f * std::min(in.csiScore, 1.0f);
                if (in.csiBreathing > 0.1f) s.confidence += 0.1f;
                if (in.mlSees) s.confidence += 0.2f * in.mlProb;
                s.confidence = std::min(s.confidence, 1.0f);
                r.note = FusionNote::CSI_HOLD;
            } else {
                s.presence = false;
                s.confidence = 0.2f;
                r.note = FusionNote::CSI_DEBOUNCE;
            }
        }
    } else if (!in.radarSees && !in.csiSees && in.mlSees) {
        // MLP samotné: slabý signál, jistota jen při pravděpodobnosti výrazně nad prahem.
        s.suppressCount = 0;
        s.csiOnlyStart = 0;
        if (in.mlProb > (in.mlThreshold + 0.2f)) {
            s.presence = true;
            s.confidence = 0.3f * in.mlProb;
            r.note = FusionNote::ML_ONLY;
        } else {
            s.presence = false;
            s.confidence = 0.1f;
        }
    } else {
        s.presence = false;
        s.confidence = 0.0f;
        s.suppressCount = 0;
        s.csiOnlyStart = 0;
    }
    return r;
}

// Radar-only fallback (CSI chybí / hladoví). Bit 0x08 (FUSION_CSI_STALE) řeší volající.
inline void securityFusionRadarOnly(FusionState& s, bool radarSees) {
    s.presence = radarSees;
    s.confidence = radarSees ? 0.7f : 0.0f;
    s.source = radarSees ? 1 : 0;
}

// --- Kvalifikace pro ARMED -> PENDING/TRIGGERED -------------------------------
struct ArmedQualify {
    bool radarQualifies = false;
    bool csiOnlyQualifies = false;
};

inline ArmedQualify securityArmedQualifies(uint16_t distance, bool staticFiltered,
                                           uint8_t moveEnergy, uint8_t staticEnergy,
                                           uint8_t energyThreshold, bool fusionPresence,
                                           uint8_t fusionSource) {
    ArmedQualify q;
    q.radarQualifies = (distance > 0 && !staticFiltered &&
        (moveEnergy >= energyThreshold || staticEnergy >= energyThreshold));
    // CSI variance bez radaru kvalifikuje s ML i bez něj (bit2 se ignoruje).
    q.csiOnlyQualifies = (!q.radarQualifies && fusionPresence && (fusionSource & 0x3) == 0x2);
    return q;
}

// Chování zóny: 0=entry delay, 1=immediate, 2=ignore, 3=static zóna.
// Požaduje-li zóna předchozí zónu (requiredPrev neprázdné) a behavior==0,
// jiná cesta vynutí okamžitý trigger. CSI-only detekce vždy entry delay.
inline uint8_t securityResolveBehavior(bool inZone, uint8_t zoneBehavior,
                                       bool prevZoneMismatch, bool csiOnlyQualifies) {
    uint8_t behavior = 0;
    if (inZone) {
        behavior = zoneBehavior;
        if (prevZoneMismatch && behavior == 0) behavior = 1;
    }
    if (csiOnlyQualifies) behavior = 0;
    return behavior;
}

#endif // SECURITY_FUSION_H
