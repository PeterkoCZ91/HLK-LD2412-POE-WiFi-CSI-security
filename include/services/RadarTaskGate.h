#pragma once
// Kooperativní pauza radar tasku (náhrada za vTaskSuspend).
//
// vTaskSuspend(radar_task) může task zastavit uvnitř LD2412Service::update(),
// tedy se zamčeným _mutex -> stop()/getData() pak čekají na mutex, který nikdo
// neuvolní, dokud task nevzkřísíme. Tady task sám odevzdá řízení na bezpečném
// místě (mezi dvěma update(), mimo mutex) a volající se na to dozví potvrzení.
//
// Čistá logika, jen std::atomic (bez Arduino/FreeRTOS), aby šla testovat nativně.
// Čekání (vTaskDelay) řeší volající přes lambdu do pauseAndWait().
#include <atomic>
#include <cstdint>

class RadarTaskGate {
public:
    // --- strana řídicí (loop / web / OTA callback) ---------------------------
    void requestPause()  { _pauseRequested.store(true); }
    void requestResume() { _pauseRequested.store(false); }
    bool pauseRequested() const { return _pauseRequested.load(); }

    // Task je zaparkovaný = mimo update(), nedrží mutex a nesahá na UART.
    bool isParked() const { return _parked.load(); }

    // Task zatím neběží / už neběží -> pauza je triviálně splněna.
    void setTaskAlive(bool alive) {
        _taskAlive.store(alive);
        if (!alive) _parked.store(false);
    }
    bool taskAlive() const { return _taskAlive.load(); }

    // Pauza je účinná: task buď neexistuje, nebo je potvrzeně zaparkovaný.
    bool isQuiescent() const { return !_taskAlive.load() || _parked.load(); }

    // Vyžádá pauzu a čeká (max. maxPolls krát delayFn()), až se task zaparkuje.
    // Nesmí se volat z radar tasku samotného. Vrací true = task je mimo update().
    template <typename DelayFn>
    bool pauseAndWait(uint32_t maxPolls, DelayFn delayFn) {
        requestPause();
        for (uint32_t i = 0; i < maxPolls; ++i) {
            if (isQuiescent()) return true;
            delayFn();
        }
        return isQuiescent();
    }

    // --- strana tasku ---------------------------------------------------------
    // Volat na začátku každé iterace, MIMO mutex. Vrací true, pokud má task
    // iteraci přeskočit (je/zůstává zaparkovaný); pak ať chvíli počká a zavolá
    // znovu. Při false task pokračuje v update().
    bool taskCheckpoint() {
        if (_pauseRequested.load()) {
            _parked.store(true);
            return true;
        }
        _parked.store(false);
        return false;
    }

private:
    std::atomic<bool> _pauseRequested{false};
    std::atomic<bool> _parked{false};
    std::atomic<bool> _taskAlive{false};
};
