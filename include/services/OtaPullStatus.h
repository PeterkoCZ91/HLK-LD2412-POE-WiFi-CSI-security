#ifndef OTA_PULL_STATUS_H
#define OTA_PULL_STATUS_H

#include <atomic>
#include <stddef.h>
#include <stdint.h>

// Stav pull OTA sdílený mezi tasky (ota_pull zapisuje, loop/async_tcp čtou).
// Dřív se stav četl/psal přímo přes Preferences/String z několika tasků.
// Zde: seqlock (zapisují jen ota_pull a runtime watchdog, nikdy souběžně;
// čtenáři bez zámku, nečekají na prioritně nižší task). Všechna pole jsou
// atomická, takže souběh čtení se zápisem je definovaný; čtenář navíc zahodí
// rozpůlený snímek.
//
// Zpráva se zkracuje na MSG_MAX-1 znaků. valid=false = nikdy nezapsáno
// (čtenář pak může použít perzistentní hodnotu z NVS po rebootu).

class OtaPullStatus {
public:
    static constexpr size_t PHASE_MAX = 24;
    static constexpr size_t MSG_MAX = 64;
    static constexpr int READ_RETRIES = 8;

    struct Snapshot {
        char phase[PHASE_MAX];
        char msg[MSG_MAX];
        int32_t err;
        uint32_t tsS;
        bool valid;
    };

    void set(const char* phase, const char* msg, int32_t err, uint32_t tsS) {
        uint32_t s = _seq.load(std::memory_order_relaxed);
        _seq.store(s + 1, std::memory_order_release);   // lichá = zápis běží
        std::atomic_thread_fence(std::memory_order_release);
        copyIn(_phase, PHASE_MAX, phase);
        copyIn(_msg, MSG_MAX, msg);
        _err.store(err, std::memory_order_relaxed);
        _ts.store(tsS, std::memory_order_relaxed);
        _written.store(true, std::memory_order_relaxed);
        _seq.store(s + 2, std::memory_order_release);   // sudá = hotovo
    }

    // false = konzistentní snímek se nepodařilo získat (extrémně vzácné);
    // volající použije fallback.
    bool read(Snapshot& out) const {
        for (int i = 0; i < READ_RETRIES; ++i) {
            uint32_t s1 = _seq.load(std::memory_order_acquire);
            if (s1 & 1u) continue;
            copyOut(_phase, PHASE_MAX, out.phase);
            copyOut(_msg, MSG_MAX, out.msg);
            out.err = _err.load(std::memory_order_relaxed);
            out.tsS = _ts.load(std::memory_order_relaxed);
            out.valid = _written.load(std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (_seq.load(std::memory_order_relaxed) == s1) return true;
        }
        return false;
    }

private:
    static void copyIn(std::atomic<char>* dst, size_t n, const char* src) {
        size_t i = 0;
        if (src) for (; i + 1 < n && src[i]; ++i) dst[i].store(src[i], std::memory_order_relaxed);
        dst[i].store('\0', std::memory_order_relaxed);
    }
    static void copyOut(const std::atomic<char>* src, size_t n, char* dst) {
        size_t i = 0;
        for (; i + 1 < n; ++i) {
            char c = src[i].load(std::memory_order_relaxed);
            dst[i] = c;
            if (!c) return;
        }
        dst[i] = '\0';
    }

    std::atomic<uint32_t> _seq{0};
    std::atomic<char> _phase[PHASE_MAX] = {};
    std::atomic<char> _msg[MSG_MAX] = {};
    std::atomic<int32_t> _err{0};
    std::atomic<uint32_t> _ts{0};
    std::atomic<bool> _written{false};
};

#endif
