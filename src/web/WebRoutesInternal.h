// Interní sdílené helpery pro src/WebRoutes.cpp a src/web/WebRoutes*.cpp.
// Jen deklarace; definice zůstávají v WebRoutes.cpp. Nezahrnovat mimo src/.
#pragma once
#ifndef LITE_BUILD

#include "WebRoutes.h"
#include <ArduinoJson.h>

namespace WebRoutes {

// Kopie závislostí (definice v WebRoutes.cpp), platí po návratu z setup().
extern Dependencies _deps;

// Serializace dokumentu do jednoho přesně změřeného bufferu (viz WebRoutes.cpp).
void sendJsonBuffered(AsyncWebServerRequest* request, const JsonDocument& doc,
                      uint16_t statusCode = 200, bool closeConnection = false,
                      bool noStore = false);

// Coredump partition je v obou custom tabulkách (16MB @0xFF0000, 8MB
// @0x7F0000); arduino core zapisuje panic do flashe (ELF) sám — tady se
// jen vyčítá. Definice ve web/WebRoutesDiag.cpp, použitá i v /api/health.
bool coredumpPresent(size_t* size = nullptr);

// Body callback pro JSON POST do 4 KB: slab [status:1][payload:total+1], status
// 1 = nadlimitni telo (handler vrati 413). Autorizuje prvni chunk. Definice v
// WebRoutes.cpp; handler musi slab uvolnit a vynulovat _tempObject.
void captureSlabBody(AsyncWebServerRequest* request, uint8_t* data, size_t len,
                     size_t index, size_t total);

// Config export/import routy (definice ve web/WebRoutesConfig.cpp); volano na
// konci setupConfigRoutes(), takze poradi registrace zustava puvodni.
void setupConfigTransferRoutes();

} // namespace WebRoutes

#endif // LITE_BUILD
