#ifndef OTA_RESTORE_POLICY_H
#define OTA_RESTORE_POLICY_H

#include <atomic>
#include <stdint.h>

// Pravidla pro obnovu služeb po OTA (čistá logika, bez Arduino/IDF).
//
// Problém: ArduinoOTA volá onStart až PO svém vlastním Update.begin() a po
// návratu z callbacku pokračuje, i když ho odmítneme. Obnova služeb pak nesmí
//  - zrušit Update, který už patří jinému vlastníkovi (HTTP / pull OTA),
//  - restartovat radar, který odmítnutý start nikdy nezastavil,
//  - shodit maintenance příznaky jiného přenosu.

enum class OtaRestoreReason : uint8_t {
    StartRejected,    // ArduinoOTA onStart odmítnut (jiná runtime operace)
    ArduinoError,     // ArduinoOTA onError
    WatchdogTimeout,  // runtime watchdog vypršel
    WindowClosed,     // zavřelo se ESPOTA maintenance okno
    OwnerFinished,    // vlastník (pull) dokončil přenos a uklízí po sobě
};

struct OtaRestorePlan {
    bool abortUpdate;       // zavolat Update.abort()
    bool restoreServices;   // CSI WiFi, MQTT maintenance, příznaky, resume radaru
    bool restartRadar;      // radar.begin() (jen když ho někdo zastavil)
};

// foreignUpdateBegun = jiný vlastník než ESPOTA už zavolal Update.begin()
// a Update neukončil (viz OtaUpdateOwnership).
inline OtaRestorePlan otaPlanRestore(OtaRestoreReason reason,
                                     bool restartRadarRequested,
                                     bool foreignUpdateBegun) {
    OtaRestorePlan p{true, true, restartRadarRequested};
    switch (reason) {
        case OtaRestoreReason::StartRejected:
            // Nic jsme nezastavili ani nepřepnuli do maintenance, takže není co
            // obnovovat. Update běžící v tuto chvíli je jen ten, který právě
            // otevřel ArduinoOTA; cizí (HTTP/pull) nikdy nerušíme.
            p.abortUpdate = !foreignUpdateBegun;
            p.restoreServices = false;
            p.restartRadar = false;
            break;
        case OtaRestoreReason::WindowClosed:
            p.abortUpdate = !foreignUpdateBegun;
            break;
        case OtaRestoreReason::ArduinoError:
        case OtaRestoreReason::WatchdogTimeout:
        case OtaRestoreReason::OwnerFinished:
            break;
    }
    return p;
}

// Kdo má právě otevřený Update (0 = nikdo / ESPOTA, které si ho řeší samo).
// Nastavuje HTTP a pull OTA po úspěšném Update.begin(), maže se při ukončení
// operace tím samým vlastníkem.
class OtaUpdateOwnership {
public:
    void markBegun(uint8_t owner) { _owner.store(owner); }
    // true = uvolněno; false = patřilo někomu jinému (beze změny)
    bool clear(uint8_t owner) {
        uint8_t expected = owner;
        return owner != 0 && _owner.compare_exchange_strong(expected, 0);
    }
    uint8_t owner() const { return _owner.load(); }
    // Cizí = někdo jiný než `self` drží otevřený Update.
    bool foreignBegun(uint8_t self) const {
        uint8_t o = _owner.load();
        return o != 0 && o != self;
    }
private:
    std::atomic<uint8_t> _owner{0};
};

#endif
