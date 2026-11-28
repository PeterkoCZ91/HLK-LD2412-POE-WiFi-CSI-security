#ifndef CSI_COVERAGE_POLICY_H
#define CSI_COVERAGE_POLICY_H

#include <stdint.h>
#include "services/TimePolicy.h"

// Časová admise CSI paketů do pevných slotů + stav READY / NOT_READY.
// Okno (5 s) je rozdělené na sloty (100 ms); pokrytí = podíl slotů, které
// obsahují alespoň jeden paket. Průměrné pps to nenahradí: shluk paketů po
// výpadku může dát vysoké pps a přitom většinu okna chybí data. Detektor
// nad řídkým/děravým tokem by pak hlásil falešný klid.
//
// Čisté, bez Arduina, wrap-safe (TimePolicy.h). Jedno vlákno: volat z loop().
//
//   READY      vstup při pokrytí >= enterPct a uplynulé warmup době od resetu
//   NOT_READY  výstup při pokrytí < exitPct (hystereze), nebo po resetu
//              (start / ztráta WiFi / reset baseline) dokud neuplyne warmup.
//
// Pokrytí se počítá z celého okna; do uplynutí warmupu je stav vždy NOT_READY
// (okno ještě není plné, pokrytí by bylo uměle nízké nebo zkreslené).
class CsiCoveragePolicy {
public:
    static constexpr uint8_t  SLOTS        = 50;      // 50 x 100 ms = 5 s
    static constexpr uint32_t SLOT_MS      = 100;
    static constexpr uint8_t  ENTER_PCT    = 70;
    static constexpr uint8_t  EXIT_PCT     = 50;
    static constexpr uint32_t WARMUP_MS    = 5000;    // = délka okna

    explicit CsiCoveragePolicy(uint32_t nowMs = 0) { reset(nowMs); }

    // Nový start měření (boot, reconnect, reset baseline).
    void reset(uint32_t nowMs) {
        _mask = 0;
        _slotStart = nowMs;
        _resetMs = nowMs;
        _ready = false;
    }

    // Zaznamenej paket přijatý v čase nowMs.
    void onPacket(uint32_t nowMs) {
        advance(nowMs);
        _mask |= 1ULL;
    }

    // Aktualizuj stav (volat periodicky) a vrať, zda je tok CSI dostatečný.
    bool update(uint32_t nowMs) {
        advance(nowMs);
        if (elapsedMs(nowMs, _resetMs) < WARMUP_MS) {
            _ready = false;
            return false;
        }
        uint8_t pct = coveragePct();
        if (_ready) {
            if (pct < EXIT_PCT) _ready = false;
        } else if (pct >= ENTER_PCT) {
            _ready = true;
        }
        return _ready;
    }

    bool ready() const { return _ready; }

    // Podíl obsazených slotů okna v procentech (0..100) k poslednímu advance().
    uint8_t coveragePct() const {
        uint8_t n = 0;
        uint64_t m = _mask;
        while (m) { n += (uint8_t)(m & 1ULL); m >>= 1; }
        return (uint8_t)((n * 100u) / SLOTS);
    }

private:
    // Posune okno tak, aby aktuální slot obsahoval nowMs. Bit 0 = aktuální slot.
    void advance(uint32_t nowMs) {
        uint32_t el = elapsedMs(nowMs, _slotStart);
        if ((int32_t)el < 0) return;                      // čas šel dozadu: ignoruj
        uint32_t steps = el / SLOT_MS;
        if (steps == 0) return;
        if (steps >= SLOTS) {
            _mask = 0;
            _slotStart = nowMs;                           // dlouhý výpadek: okno prázdné
            return;
        }
        _mask = (_mask << steps) & FULL;
        _slotStart += steps * SLOT_MS;
    }

    static constexpr uint64_t FULL = (1ULL << SLOTS) - 1ULL;

    uint64_t _mask = 0;
    uint32_t _slotStart = 0;
    uint32_t _resetMs = 0;
    bool     _ready = false;
};

#endif
