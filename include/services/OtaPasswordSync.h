#ifndef OTA_PASSWORD_SYNC_H
#define OTA_PASSWORD_SYNC_H

#include <stdint.h>

// ArduinoOTA přijímá heslo jen před prvním begin(): setPassword() je v knihovně
// no-op, jakmile je `_initialized` nebo už nějaké heslo nastaveno, a API nemá
// způsob, jak ho smazat (ani ArduinoOTA.end()+begin() to nezmění). Změna hesla
// v configu se proto do ESPOTA propíše až po restartu. Tato logika jen sleduje,
// jestli běžící ESPOTA heslo ještě sedí s configem, aby to šlo ukázat
// v /api/ota/status a v logu. Heslo ani jeho hash se neukládá, jen 32bit
// FNV-1a otisk v RAM.

inline uint32_t otaPasswordFingerprint(const char* pass) {
    uint32_t h = 2166136261u;
    if (pass) {
        for (const unsigned char* p = (const unsigned char*)pass; *p; ++p) {
            h ^= *p;
            h *= 16777619u;
        }
    }
    return h;
}

class OtaPasswordSync {
public:
    void markApplied(const char* pass) {
        _applied = otaPasswordFingerprint(pass);
        _known = true;
    }
    // true = config má jiné heslo, než s jakým ESPOTA běží (nutný restart)
    bool restartPending(const char* currentPass) const {
        return _known && otaPasswordFingerprint(currentPass) != _applied;
    }
private:
    uint32_t _applied = 0;
    bool _known = false;
};

#endif
