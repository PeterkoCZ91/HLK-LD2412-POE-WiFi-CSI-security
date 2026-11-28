// Host stub: just enough of Arduino.h for services/MQTTOfflineBuffer.{h,cpp}
// a pro lib/LD2412_Extended (test_ld2412_parser).
// Defines DEBUG_H so the real include/debug.h (portENTER_CRITICAL, Serial...) is skipped.
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <cstdio>
#include <deque>
#include <vector>
#define DEBUG_H
#define DBG(tag, ...) do {} while (0)

// Řiditelné millis(): výchozí hodnota zůstává 1000 (původní chování stubu).
inline unsigned long g_stubMillis = 1000;
inline unsigned long millis() { return g_stubMillis; }
inline void delay(unsigned long) {}
inline void yield() {}

// Stream + Serial stuby (jen povrch, který používá lib/LD2412_Extended).
struct Stream {
    std::deque<uint8_t> rx;          // bajty "z radaru"
    std::vector<uint8_t> tx;         // bajty zapsané knihovnou
    // Bajty, které "dorazí během pollingu": objeví se až po prázdném available(),
    // tj. po vyprázdnění bufferu a před dalším dotazem (simuluje průběžný UART).
    std::deque<uint8_t> pending;
    int emptyReports = 0;
    virtual ~Stream() = default;
    virtual int available() {
        if (rx.empty() && !pending.empty()) {
            if (emptyReports == 0) { emptyReports = 1; return 0; }
            emptyReports = 0;
            rx.push_back(pending.front()); pending.pop_front();
        }
        return (int)rx.size();
    }
    virtual int read() {
        if (rx.empty()) return -1;
        uint8_t b = rx.front(); rx.pop_front(); return b;
    }
    virtual size_t readBytes(uint8_t* buf, size_t n) {
        size_t i = 0;
        while (i < n && !rx.empty()) { buf[i++] = rx.front(); rx.pop_front(); }
        return i;
    }
    virtual size_t write(const uint8_t* d, size_t n) { tx.insert(tx.end(), d, d + n); return n; }
    virtual void flush() {}
};
struct HostSerial {
    int printf(const char*, ...) { return 0; }
    int println(const char*) { return 0; }
};
inline HostSerial Serial;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) ((void)(m))
#define portEXIT_CRITICAL(m) ((void)(m))
