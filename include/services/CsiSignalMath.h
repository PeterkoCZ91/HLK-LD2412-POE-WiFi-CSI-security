#ifndef CSI_SIGNAL_MATH_H
#define CSI_SIGNAL_MATH_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>
#include <algorithm>

// Čistá matematika a rozhodovací logika vytažená z CSIService::_processCSI()
// a _updateMotionState() (beze změny chování, bez Arduina/FreeRTOS), aby šla
// testovat nativně. CSIService drží stav (členy) a volá tyto funkce.

// --- Normalizace paketu (HT20) ------------------------------------------------
// STBC zdvojený paket (256 B) se složí průměrem dvojic na 128 B; krátký paket
// (114 B = 57 SC) se přemapuje s levým guard paddingem. Cokoli jiného než 128 B
// po normalizaci je nevalidní (vrací false, out se nepoužije).
constexpr uint16_t CSI_HT20_LEN = 128;         // 64 SC x 2 B
constexpr uint16_t CSI_HT20_LEN_DOUBLE = 256;  // STBC
constexpr uint16_t CSI_HT20_LEN_SHORT = 114;   // 57 SC x 2 B
constexpr uint8_t  CSI_HT20_SHORT_LEFT_PAD = 8;

// Vrátí ukazatel na normalizovaný 128B buffer (in nebo out) nebo nullptr.
inline const int8_t* csiNormalizeHt20(const int8_t* in, int len, int8_t out[CSI_HT20_LEN]) {
    if (len == CSI_HT20_LEN_DOUBLE) {
        for (int i = 0; i < CSI_HT20_LEN; i++) {
            out[i] = (int8_t)(((int)in[i] + (int)in[i + CSI_HT20_LEN]) / 2);
        }
        return out;
    }
    if (len == CSI_HT20_LEN_SHORT) {
        memset(out, 0, CSI_HT20_LEN);
        memcpy(out + CSI_HT20_SHORT_LEFT_PAD, in, CSI_HT20_LEN_SHORT);
        return out;
    }
    return (len == CSI_HT20_LEN) ? in : nullptr;
}

// --- Medián + Hampel ---------------------------------------------------------
// Poznámka: řadí pole na místě (jako původní calculateMedian).
inline float csiMedian(float* arr, size_t size) {
    if (size == 0) return 0.0f;
    std::sort(arr, arr + size);
    if (size % 2 == 0) return (arr[size / 2 - 1] + arr[size / 2]) / 2.0f;
    return arr[size / 2];
}

// Hampel filtr nad kruhovým bufferem `buffer` (n platných vzorků, n <= 11):
// hodnota `value` se při odchylce od mediánu > threshold*madScale*MAD nahradí
// mediánem. Pod 3 vzorky nefiltruje.
inline float csiHampelFilter(const float* buffer, uint8_t n, float value,
                             float threshold, float madScale) {
    if (n < 3) return value;
    float sorted[11];
    float deviations[11];
    memcpy(sorted, buffer, n * sizeof(float));
    float median = csiMedian(sorted, n);
    for (uint8_t i = 0; i < n; i++) deviations[i] = fabsf(buffer[i] - median);
    float mad = csiMedian(deviations, n);
    float deviation = fabsf(value - median);
    if (deviation > threshold * madScale * mad) return median;
    return value;
}

// --- NBVI maska --------------------------------------------------------------
// Vybere k subcarrierů s nejnižším CV (nejstabilnější). Vrací počet aktivních.
// Shody na hranici cutoff se berou v pořadí indexů, nejvýš k.
inline uint8_t csiNbviSelectMask(const float* scores, uint8_t numAmps, uint8_t selectK,
                                 uint8_t* mask) {
    float sorted[12];
    memcpy(sorted, scores, sizeof(float) * numAmps);
    std::sort(sorted, sorted + numAmps);
    uint8_t k = (numAmps < selectK) ? numAmps : selectK;
    float cutoff = sorted[k - 1];
    uint8_t active = 0;
    for (uint8_t i = 0; i < numAmps; i++) {
        if (scores[i] <= cutoff && active < k) {
            mask[i] = 1;
            active++;
        } else {
            mask[i] = 0;
        }
    }
    return active;
}

// --- Klouzavé okno variance (Welford, O(1)) ----------------------------------
// Přesně původní logika _processCSI: plnění okna do `window`, pak náhrada
// nejstaršího vzorku. variance je 0, dokud není okno plné.
inline void csiSlidingVariancePush(float* buf, uint16_t& index, uint16_t& count,
                                   uint16_t window, float& mean, float& m2,
                                   float& variance, float newVal) {
    if (count < window) {
        buf[index] = newVal;
        count++;
        float delta = newVal - mean;
        mean += delta / count;
        float delta2 = newVal - mean;
        m2 += delta * delta2;
    } else {
        float oldVal = buf[index];
        buf[index] = newVal;
        float newMean = mean + (newVal - oldVal) / window;
        m2 += (newVal - oldVal) * (newVal - newMean + oldVal - mean);
        if (m2 < 0) m2 = 0;
        mean = newMean;
    }
    index = (uint16_t)((index + 1) % window);
    variance = (count >= window) ? m2 / window : 0;
}

// --- N/M časové vyhlazení + hystereze ----------------------------------------
// Jedna iterace hlasování z _updateMotionState(): vstupem je variance okna a
// efektivní práh; history/count jsou bitová historie a počet platných hlasů.
struct CsiMotionVote {
    bool rawMotion = false;       // hlas tohoto ticku
    bool detectorMotion = false;  // stav po N/M vyhlazení (před breathing holdem)
    uint8_t motionCount = 0;
};

inline CsiMotionVote csiMotionVoteStep(bool motionState, float variance, float effThr,
                                       float hysteresis, uint8_t& history, uint8_t& count,
                                       uint8_t window, uint8_t enterVotes, uint8_t exitVotes) {
    CsiMotionVote r;
    r.rawMotion = motionState ? (variance >= effThr * hysteresis) : (variance > effThr);

    history = (uint8_t)(((history << 1) | (r.rawMotion ? 1 : 0)) & ((1 << window) - 1));
    if (count < window) count++;

    uint8_t h = history;
    for (uint8_t i = 0; i < count; i++) {
        r.motionCount += (h & 1);
        h >>= 1;
    }

    if (!motionState) {
        r.detectorMotion = (r.motionCount >= enterVotes && count >= enterVotes);
    } else {
        uint8_t idleCount = (uint8_t)(count - r.motionCount);
        r.detectorMotion = !(idleCount >= exitVotes && count >= exitVotes);
    }
    return r;
}

// Dýchací "hold": detektor říká klid, ale dech i fázová turbulence naznačují
// nehybnou osobu -> držet MOTION (nejvýš holdMax ticků v řadě; počítadlo řeší volající).
inline bool csiBreathHoldActive(float breathScore, float idleMeanTurb,
                                float phaseTurb, float idleMeanPhase) {
    return (breathScore > idleMeanTurb * 2.0f) && (phaseTurb > idleMeanPhase * 1.5f);
}

// --- Kompozitní skóre --------------------------------------------------------
inline float csiCompositeScore(bool idleInitialized, float runningMean, float idleMeanTurb,
                               float lastPhaseTurb, float idleMeanPhase,
                               float lastRatioTurb, float breathingScore) {
    if (!idleInitialized) return 0.0f;
    float turbDev = 0;
    if (idleMeanTurb > 1e-6f) {
        turbDev = (runningMean - idleMeanTurb) / idleMeanTurb;
        if (turbDev < 0) turbDev = 0;
    }
    float phaseDev = 0;
    if (idleMeanPhase > 1e-6f) {
        phaseDev = (lastPhaseTurb - idleMeanPhase) / idleMeanPhase;
        if (phaseDev < 0) phaseDev = 0;
    }
    return 0.35f * turbDev + 0.25f * phaseDev + 0.20f * lastRatioTurb + 0.20f * breathingScore;
}

// --- Dýchací bandpass (HP + LP + EWMA energie) -------------------------------
// Šablona: stav je anonymní struct v CSIService (hp_x_prev, hp_y_prev, lp_x_prev,
// lp_y_prev, energy, initialized); test používá vlastní struct se stejnými poli.
template <class Filter>
inline void csiBreathFilterStep(Filter& f, float ampSum, float hpB0, float hpA1,
                                float lpB0, float lpA1, float energyAlpha) {
    if (!f.initialized) {
        f.hp_x_prev = ampSum;
        f.initialized = true;
        return;
    }
    float hp = hpB0 * (ampSum - f.hp_x_prev) - hpA1 * f.hp_y_prev;
    f.hp_x_prev = ampSum;
    f.hp_y_prev = hp;
    float lp = lpB0 * (hp + f.lp_x_prev) - lpA1 * f.lp_y_prev;
    f.lp_x_prev = hp;
    f.lp_y_prev = lp;
    float sq = lp * lp;
    f.energy = energyAlpha * sq + (1.0f - energyAlpha) * f.energy;
}

#endif // CSI_SIGNAL_MATH_H
