#ifndef LITE_BUILD
#include "WebRoutes.h"
#include "web/WebRoutesInternal.h"
#include "services/OriginPolicy.h"
#include "services/BootLoopPolicy.h"
#include "services/HeapActivity.h"
#include "FirmwareVersion.h"
#include "services/FirmwareBuildId.h"
#include <esp_task_wdt.h>
#include <vector>
#include "ConfigManager.h"
#include "services/ApSelectPolicy.h"
#include "services/DeviceIdPolicy.h"
#include <ETH.h>
#include "services/HeapMetrics.h"
#include "services/HeapWatermarkRing.h"
#include "services/HeapSkipTracker.h"

// Radar OUT pin - must match main.cpp definition
#ifndef RADAR_OUT_PIN
#define RADAR_OUT_PIN -1
#endif
#include "services/LD2412Service.h"
#include "services/MQTTService.h"
#include "services/SecurityMonitor.h"
#include "services/TelegramService.h"
#include "services/NotificationService.h"
#include "services/LogService.h"
#include "services/EventLog.h"
#include "services/ConfigSnapshot.h"
#include "services/ConfigImportValidation.h"
#include "services/HeapGatePolicy.h"
#include "services/WebAdmissionPolicy.h"
#include "services/GatedWebServer.h"
#include "services/EthLinkFlapTracker.h"
#include "services/OtaTlsTrustPolicy.h"
#include "services/OtaPullStatus.h"
#include "services/OtaPasswordSync.h"
#include "services/PrivateLanUrlPolicy.h"
#include "services/AuthLockout.h"
#include "services/metrics_text.h"
#include "services/SensitiveDataRedaction.h"
#ifdef USE_CSI
#include "services/CSIService.h"
#include "services/ApSelectPolicy.h"
#include "services/MlFeedbackStore.h"
#include "services/CsiAdaptiveThreshold.h"
#include "services/CsiHealthReasons.h"
#include "services/CsiModelExport.h"
#endif
#include <LittleFS.h>
#include "services/BluetoothService.h"
#include "debug.h"
#include <ArduinoJson.h>
#include <Update.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include "constants.h"
#include "web_interface.h"
#include <esp_ota_ops.h>
#include <esp_core_dump.h>
#include <esp_partition.h>
#include <memory>


// Radar task handle (defined in main.cpp) — suspended during OTA to reduce
// CPU/UART contention with flash writes.
extern TaskHandle_t radarTaskHandle;
extern bool radarTaskPause();   // main.cpp: kooperativní pauza radar tasku

// Stability-test reboot inhibit (defined in main.cpp). When ON, soft reboot
// paths are suppressed; OTA success sets g_otaRebootForce so the slot swap
// still completes regardless of the inhibit.
#include <atomic>
extern std::atomic<bool> g_rebootInhibit;
extern std::atomic<bool> g_otaRebootForce;
extern std::atomic<bool> g_espotaPrepareRequested;
extern std::atomic<bool> g_espotaMaintenance;
extern std::atomic<uint32_t> g_espotaMaintenanceSeconds;
extern std::atomic<unsigned long> g_espotaMaintenanceUntilMs;
extern std::atomic<bool> g_csiDataStarved;
extern BootLoopRecord g_bootLoop;
extern BootLoopState g_bootLoopState;
extern bool g_safeMode;
extern HeapWatermarkRtcRing g_heapWmRing;
extern HeapWatermarkRtcRing g_heapWmPrevBoot;
extern bool g_heapWmPrevBootValid;
extern std::atomic<uint32_t> g_sseBacklogSkips;
extern HeapSkipTracker g_mqttHeapSkips;   // dev19 low-heap publish skips
extern HeapSkipTracker g_sseHeapSkips;
extern HeapGatePolicy g_webHeapGate;   // dev7 L1: web low-heap accept gate
extern EthLinkFlapTracker g_ethFlap;   // real PHY link edges, not the 60 s poll
extern const char* otaRuntimeOwnerName(uint8_t owner);
extern uint8_t otaRuntimeOwner();
extern bool otaRuntimeTransferActive();
extern uint32_t otaRuntimeLastProgressMs();
extern uint32_t otaRuntimeLastBytes();
extern uint32_t otaRuntimeTimeoutMs();
extern bool otaRuntimeTryBegin(uint8_t owner, uint32_t timeoutMs);
extern void otaRuntimeMarkProgress(uint32_t bytes);
extern bool otaRuntimeEnd(uint8_t owner);
extern void otaRuntimeRestoreServices(const char* reason, bool restartRadar);
extern void otaRuntimeMarkUpdateBegun();
extern void otaPullStatusSet(const char* phase, const char* msg, int err, bool newRun);
extern OtaPullStatus g_otaPullStatus;
extern OtaPasswordSync g_otaPasswordSync;

static constexpr uint8_t OTA_OWNER_NONE = 0;
static constexpr uint8_t OTA_OWNER_HTTP = 1;
static constexpr uint8_t OTA_OWNER_PULL = 2;
static constexpr uint8_t OTA_OWNER_ESPOTA_PREPARE = 3;
static constexpr uint8_t OTA_OWNER_ESPOTA = 4;

namespace WebRoutes {

// Serialize doc once into an exactly-measured nothrow heap buffer and send
// it with a known Content-Length. AsyncResponseStream grows a contiguous
// cbuf while being written; on a fragmented heap the operator new inside
// cbuf::resize throws bad_alloc and aborts the async_tcp task — root cause
// of the 2026-07-16 panic on a 2.5-day uptime (/api/csi/events, ~11.5 KB).
// A single upfront allocation fails gracefully with 503 instead.
void sendJsonBuffered(AsyncWebServerRequest* request, const JsonDocument& doc,
                      uint16_t statusCode, bool closeConnection,
                      bool noStore) {
    const size_t len = measureJson(doc);
    char* raw = new (std::nothrow) char[len];
    if (raw == nullptr) { request->abort(); return; }  // OOM: abort() is alloc-free; request->send() would re-alloc & panic in async_tcp (coredump 2026-08-12)
    serializeJson(doc, raw, len);
    std::shared_ptr<char> buf(raw, std::default_delete<char[]>());
    AsyncWebServerResponse* response = request->beginResponse(
        "application/json", len,
        [buf, len](uint8_t* dst, size_t maxLen, size_t index) -> size_t {
            if (index >= len) return 0;
            size_t chunk = (maxLen < len - index) ? maxLen : (len - index);
            const char* source = buf.get();
            memcpy(dst, source + index, chunk);
            return chunk;
        });
    response->setCode(statusCode);
    if (closeConnection) response->addHeader("Connection", "close");
    if (noStore) response->addHeader("Cache-Control", "no-store");
    request->send(response);
}

// Static copy of dependencies - persists after setup() returns
Dependencies _deps;

static String runtimeOperationConflictText() {
    if (_deps.runtimeOperationCoordinator == nullptr) return "unknown";
    RuntimeOperationStatus status = _deps.runtimeOperationCoordinator->status();
    if (status.operation == RuntimeOperation::OTA) {
        return String("ota/") + otaRuntimeOwnerName(status.ownerId);
    }
    return runtimeOperationText(status.operation);
}

// rc3: Auth instrumentation for /healthz diag endpoint. These are diagnostic
// counters only — they are not used to make security decisions and contain no
// secrets. They let the unauth /healthz observer correlate the moment digest
// auth starts failing with heap / uptime / TCP state.
static uint32_t _authOkCount = 0;
static uint32_t _authFailCount = 0;
static unsigned long _lastAuthOkMs = 0;
static unsigned long _lastAuthFailMs = 0;

// T3: per-IP brute-force lockout. Sdílený pro Digest i Basic helper.
// Handlery běží jen v async_tcp tasku → bez zámků (stejně jako čítače výše).
static AuthLockout _authLockout;

// 429 brána. Vrací false = request už dostal odpověď, volající musí skončit.
static bool lockoutGate(AsyncWebServerRequest *request) {
    uint32_t remainMs = _authLockout.lockedForMs((uint32_t)request->client()->remoteIP(), millis());
    if (remainMs == 0) return true;
    AsyncWebServerResponse* r = request->beginResponse(429, "text/plain",
        "Too many failed login attempts, retry later");
    r->addHeader("Retry-After", String((remainMs + 999) / 1000));
    r->addHeader("Connection", "close");
    request->send(r);
    return false;
}

// WiFi is meant to be a passive CSI sensor, not a management path — the
// dashboard/API is reachable over it too (AsyncWebServer binds to every
// interface, ESPAsyncWebServer exposes no per-interface bind option without
// patching the vendored library). Rather than block WiFi outright, which
// would remove a legitimate fallback when Ethernet itself is down (real
// scenario, hit repeatedly during 2026-09-22 bring-up), only mutating
// requests (anything but GET) are refused when they arrive on the WiFi
// interface's own local IP — an attacker in WiFi range can observe
// telemetry but can never arm/disarm, change config, or trigger OTA.
// request->client()->localIP() is the server-side IP the TCP connection
// was accepted on, i.e. which interface received it — not the client's
// own address.
static bool interfaceGate(AsyncWebServerRequest *request) {
    if (request->method() == HTTP_GET) return true;
    // CSRF: prohlížeč cizí stránky vždy pošle Origin, který nelze z JS podvrhnout.
    // Přítomný Origin musí odpovídat Host; chybějící (curl, HA, skripty) projde.
    if (request->hasHeader("Origin")) {
        String origin = request->header("Origin");
        String host = request->hasHeader("Host") ? request->header("Host") : String();
        if (!originAllowed(origin.c_str(), host.c_str())) {
            request->send(403, "text/plain", "Cross-origin request rejected");
            DBG("SECURITY", "Blocked %s %s: Origin mismatch", request->methodToString(),
                request->url().c_str());
            return false;
        }
    }
    IPAddress wifiIp = WiFi.localIP();
    if (wifiIp != IPAddress((uint32_t)0) && request->client()->localIP() == wifiIp) {
        request->send(403, "text/plain",
            "Mutating requests are not allowed over the WiFi CSI interface — use Ethernet");
        DBG("SECURITY", "Blocked %s %s over WiFi interface (CSI-only path)",
            request->methodToString(), request->url().c_str());
        return false;
    }
    return true;
}

static void noteAuthFailure(AsyncWebServerRequest *request) {
    _authFailCount++;
    _lastAuthFailMs = millis();
    // První request prohlížeče nenese Authorization hlavičku — 401 challenge
    // je součást normálního Basic/Digest handshaku, ne hádání hesla.
    // Do lockoutu počítáme jen pokusy, které credentials skutečně poslaly.
    if (request->hasHeader("Authorization")) {
        _authLockout.onFailure((uint32_t)request->client()->remoteIP(), millis());
    }
}

// Authentication helper implementation
bool checkAuth(AsyncWebServerRequest *request) {
    if (_deps.config == nullptr) {
        // Hardening: never leave a request unanswered (bare return = empty reply,
        // indistinguishable from an AsyncTCP drop). Send an explicit status.
        request->send(503, "text/plain", "Config not ready");
        return false;
    }
    if (!interfaceGate(request)) return false;
    if (!lockoutGate(request)) return false;
    if (!request->authenticate(_deps.config->auth_user, _deps.config->auth_pass)) {
        noteAuthFailure(request);
        request->requestAuthentication();
        return false;
    }
    _authOkCount++;
    _lastAuthOkMs = millis();
    _authLockout.onSuccess((uint32_t)request->client()->remoteIP());
    return true;
}

// Basic-auth variant for heavy JSON endpoints. On auth failure we challenge
// with Basic instead of Digest. Digest keeps nonce/body-hash state that
// AsyncTCP on LAN8720A loses under write-buffer backpressure, causing
// RemoteDisconnected on large JSON payloads — the same root cause as the
// classic 64 KB OTA stall. Basic is stateless and avoids this.
bool checkAuthBasic(AsyncWebServerRequest *request) {
    if (_deps.config == nullptr) {
        // Hardening: never leave a request unanswered (bare return = empty reply,
        // indistinguishable from an AsyncTCP drop). Send an explicit status.
        request->send(503, "text/plain", "Config not ready");
        return false;
    }
    if (!interfaceGate(request)) return false;
    if (!lockoutGate(request)) return false;
    if (!request->authenticate(_deps.config->auth_user, _deps.config->auth_pass)) {
        noteAuthFailure(request);
        // false = Basic challenge (default true would be Digest)
        request->requestAuthentication(nullptr, false);
        return false;
    }
    _authOkCount++;
    _lastAuthOkMs = millis();
    _authLockout.onSuccess((uint32_t)request->client()->remoteIP());
    return true;
}

// /events (SSE) was the only read path without auth. AsyncEventSource::canHandle
// and ::handleRequest are `final` and setAuthentication() stores the credentials
// once at boot, so neither subclassing nor the built-in middleware can follow
// live config (password change, sse_auth toggle). setFilter() is no use either:
// a false filter just skips the handler (404), it cannot answer 401. Instead this
// handler sits in front, claims the same requests (it asks the real source
// via canHandle), runs the same Basic/lockout gate as checkAuthBasic, and on
// success calls the real AsyncEventSource::handleRequest (public, only final).
// Basic like checkAuthBasic (stateless, no Digest nonce state on a long-lived
// stream); the browser re-sends the credentials it cached for the origin.
static bool checkSseAuth(AsyncWebServerRequest *request) {
    if (_deps.config == nullptr) {
        request->send(503, "text/plain", "Config not ready");
        return false;
    }
    if (!_deps.config->sse_auth) return true;
    return checkAuthBasic(request);
}

namespace {
class SseAuthHandler : public AsyncWebHandler {
public:
    explicit SseAuthHandler(AsyncEventSource& source) : _source(source) {}
    bool canHandle(AsyncWebServerRequest *request) const override {
        return _source.canHandle(request);
    }
    void handleRequest(AsyncWebServerRequest *request) override {
        if (!checkSseAuth(request)) return;
        _source.handleRequest(request);
    }
private:
    AsyncEventSource& _source;
};
}  // namespace

void addAuthenticatedEvents(AsyncWebServer& server, AsyncEventSource& events) {
    static SseAuthHandler handler(events);
    server.addHandler(&handler);
}

void captureSlabBody(AsyncWebServerRequest *request, uint8_t *data, size_t len,
                     size_t index, size_t total) {
    if (!index && !checkAuth(request)) return;

    // Slab layout: [status:1][payload:total+1]. Status 1 = oversize sentinel
    // so the main handler can return 413 instead of silently succeeding.
    if (index == 0) {
        if (total > 4096) {
            request->_tempObject = malloc(1);
            if (request->_tempObject) ((uint8_t*)request->_tempObject)[0] = 1;
            return;
        }
        request->_tempObject = malloc(1 + total + 1);
        if (request->_tempObject) {
            ((uint8_t*)request->_tempObject)[0] = 0;
            ((char*)request->_tempObject)[1] = '\0';
        }
    }

    uint8_t* slab = (uint8_t*)request->_tempObject;
    if (slab && slab[0] == 0 && index + len <= total) {
        memcpy(slab + 1 + index, data, len);
        ((char*)slab)[1 + index + len] = '\0';
    }
}

// Body callback for the TLS CA trust routes (plain NUL-terminated buffer; the
// handler authenticates, parses and frees it).
static void captureTrustBody(AsyncWebServerRequest *request, uint8_t *data, size_t len,
                             size_t index, size_t total) {
    if (index == 0) {
        if (total > OTA_TLS_CA_MAX_LEN + 128) { request->_tempObject = nullptr; return; }
        request->_tempObject = malloc(total + 1);
        if (request->_tempObject) static_cast<char*>(request->_tempObject)[total] = '\0';
    }
    if (request->_tempObject && index + len <= total)
        memcpy(static_cast<char*>(request->_tempObject) + index, data, len);
}

// TLS trust anchors are deliberately write-only: operators can check whether a
// usable CA is present, but neither diagnostics nor configuration exports can
// disclose the PEM.
//
// `ota` selects the /api/ota/trust response flavour (https_configured/mode
// fields and OTA-specific messages); the other services share the generic one.
static void registerTlsTrustRoute(const char* route, const char* preferenceKey,
                                  const char* serviceName, bool ota = false) {
    _deps.server->on(route, HTTP_GET, [preferenceKey, ota](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        const String ca = _deps.preferences ? _deps.preferences->getString(preferenceKey, "") : "";
        JsonDocument doc;
        if (ota) {
            doc["https_configured"] = otaTlsPemValid(ca.c_str());
            doc["mode"] = otaTlsPemValid(ca.c_str()) ? "ca" : "none";
        } else {
            doc["configured"] = otaTlsPemValid(ca.c_str());
        }
        doc["ca_configured"] = ca.length() > 0;
        sendJsonBuffered(request, doc);
    });
    _deps.server->on(route, HTTP_POST, [preferenceKey, serviceName, ota](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        char* body = static_cast<char*>(request->_tempObject);
        if (!body) { request->send(400, "text/plain", "Body required or too large"); return; }
        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, body);
        free(body);
        request->_tempObject = nullptr;
        if (err) { request->send(400, "text/plain", "Invalid JSON"); return; }
        if (!_deps.preferences) { request->send(503, "text/plain", "Preferences unavailable"); return; }
        if (doc["clear"] | false) {
            if (!_deps.preferences->remove(preferenceKey)) {
                request->send(500, "text/plain", ota ? "Could not clear OTA CA" : "Could not clear TLS CA"); return;
            }
            request->send(200, "text/plain",
                          ota ? String("OTA HTTPS trust cleared") : String(serviceName) + " TLS trust cleared"); return;
        }
        const char* ca = doc["ca_pem"] | "";
        if (!otaTlsPemValid(ca)) {
            request->send(400, "text/plain", "'ca_pem' must be one PEM certificate (max 3072 bytes)"); return;
        }
        if (_deps.preferences->putString(preferenceKey, ca) != strlen(ca) ||
            !_deps.preferences->getString(preferenceKey, "").equals(ca)) {
            request->send(500, "text/plain", ota ? "Could not persist OTA CA" : "Could not persist TLS CA"); return;
        }
        request->send(200, "text/plain",
                      ota ? String("OTA HTTPS CA saved") : String(serviceName) + " TLS CA saved; reboot required");
    }, NULL, captureTrustBody);
}

// Pull-OTA URL whitelist: only private RFC1918 ranges and mDNS .local/.lan.
// Trust anchor for OTA integrity is the required MD5 hash; the URL check
// prevents accidental fetches from external mirrors and limits the blast
// radius of a stolen admin password to the local network.
//
// F-08 self-audit fix (2026-09-22): the old version tested the host with
// String::startsWith("192.168.") etc — a pure text-prefix test. A DNS name
// like "192.168.attacker.example" passed the whitelist (its label just
// starts with that text) and then resolved to whatever address its owner
// controls; the forwarded `auth` header could leave the LAN with it. Fixed:
// a bare IPv4 literal is now parsed properly (isPrivateIPv4Literal(),
// PrivateLanUrlPolicy.h — no text-prefix ambiguity possible), and a
// .local/.lan hostname is now actually resolved and its RESOLVED address
// checked, not trusted by name suffix alone (closes the "public .lan name"
// variant of the same bypass). Userinfo (`user@host`) is rejected outright
// — this project's URLs never need it and it's a classic authority-parsing
// confusion vector.
//
// Residual, accepted risk: this validates the destination once, up front;
// HTTPClient::begin(url) (the actual connection, below) re-resolves the
// hostname itself and could in principle get a different answer on a
// classic DNS-rebinding attack (validate against one address, connect to
// another). Closing that fully means resolving here and connecting to the
// pinned literal address instead of handing HTTPClient the original
// hostname — a real fix, but a larger change to the pull-OTA connection
// path than this same-day pass covers. Worth doing if this endpoint is ever
// exposed beyond a single trusted admin.
static bool isPrivateLanUrl(const String& url) {
    if (!otaTlsSupportedUrl(url.c_str())) return false;
    int s = url.indexOf("://");
    if (s < 0) return false;
    s += 3;
    int e = url.indexOf('/', s);
    if (e < 0) e = url.length();
    int colon = url.indexOf(':', s);
    if (colon > 0 && colon < e) e = colon;
    if (e <= s) return false;
    String host = url.substring(s, e);
    // Reject userinfo (`user:pass@host` or `user@host`) outright rather than
    // trying to parse past it — this project's OTA URLs never legitimately
    // need it, and it's exactly the kind of authority-parsing edge case that
    // turns into a bypass if handled wrong.
    if (host.indexOf('@') >= 0) return false;
    host.toLowerCase();

    if (isPrivateIPv4Literal(host.c_str())) return true;

    if (host.endsWith(".local") || host.endsWith(".lan")) {
        IPAddress resolved;
        if (WiFi.hostByName(host.c_str(), resolved) != 1) return false;
        char resolvedStr[16];
        snprintf(resolvedStr, sizeof(resolvedStr), "%u.%u.%u.%u",
                 resolved[0], resolved[1], resolved[2], resolved[3]);
        return isPrivateIPv4Literal(resolvedStr);
    }
    return false;
}

// Validate hex-encoded MD5 (32 chars, [0-9a-fA-F]).
static bool isValidMd5Hex(const char* s) {
    if (!s || strlen(s) != 32) return false;
    for (int i = 0; i < 32; i++) {
        char c = s[i];
        if (!((c>='0'&&c<='9') || (c>='a'&&c<='f') || (c>='A'&&c<='F'))) return false;
    }
    return true;
}

void setup(Dependencies& deps) {
    _deps = deps;

    DefaultHeaders::Instance().addHeader("X-Frame-Options", "DENY");
    DefaultHeaders::Instance().addHeader("X-Content-Type-Options", "nosniff");
    DefaultHeaders::Instance().addHeader("Referrer-Policy", "no-referrer");

    DBG("WEB", "Setting up web routes...");

    // Root handler — serve from LittleFS if available, otherwise fall back to PROGMEM
    _deps.server->on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (LittleFS.exists("/index.html.gz")) {
            AsyncWebServerResponse *response = request->beginResponse(LittleFS, "/index.html.gz", "text/html");
            response->addHeader("Content-Encoding", "gzip");
            response->addHeader("X-Asset-Source", "littlefs");
            request->send(response);
        } else {
            // Vestavena kopie je gzip (index_html_gz, generuje tools/build_web.py).
            AsyncWebServerResponse *response = request->beginResponse(200, "text/html", index_html_gz, index_html_gz_len);
            response->addHeader("Content-Encoding", "gzip");
            response->addHeader("X-Asset-Source", "progmem");
            request->send(response);
        }
    });

    setupTelemetryRoutes();
    setupConfigRoutes();
    setupSecurityRoutes();
    setupSystemRoutes();
    setupAlarmRoutes();
    setupLogRoutes();
    setupCoredumpRoutes();
    setupSnapshotRoutes();
    setupWwwRoutes();
    setupCSIRoutes();

    DBG("WEB", "Web routes initialized");
}

void setupTelemetryRoutes() {
    _deps.server->on("/api/telemetry", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        JsonDocument doc;
        _deps.radar->getTelemetryJson(doc);
        doc["hold_time"] = _deps.radar->getHoldTime();
        doc["connected"] = _deps.radar->isRadarConnected();
        #if RADAR_OUT_PIN >= 0
        doc["out_pin"] = digitalRead(RADAR_OUT_PIN);
        #endif
        // Pre-sized response buffer avoids cbuf growth on a fragmented heap.
        // sendJsonBuffered returns 503 rather than aborting async_tcp on OOM.
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/health", HTTP_GET, [](AsyncWebServerRequest *request) {
        HeapActivityScope activity(HeapActivity::HttpHealth);
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["uptime"] = millis() / 1000;
        doc["fw_version"] = _deps.fwVersion;
        {
            char gitId[24];
            fwBuildId(gitId, sizeof gitId, FW_GIT_SHA, FW_GIT_DIRTY != 0);
            doc["fw_git"] = gitId;
        }
        doc["sdk_version"] = ESP.getSdkVersion();
        doc["arduino_major"] = ESP_ARDUINO_VERSION_MAJOR;
        doc["resolution"] = _deps.config->radar_resolution;
        // Compare/assign the char[] config fields directly instead of via a
        // temporary String — ArduinoJson copies a const char* straight into
        // its own pool with no intermediate heap allocation; every avoided
        // String here is one fewer malloc+free pair inside this handler's
        // transient footprint (see docs/RELEASE_5.7.1_VALIDATION.md).
        doc["is_default_pass"] = (strcmp(_deps.config->auth_user, "admin") == 0 &&
                                   strcmp(_deps.config->auth_pass, "admin") == 0);
        doc["hostname"] = _deps.config->hostname;
        // Stored as ready-made JSON (see main.cpp reset-reason logging); embed it
        // raw instead of as a string value — otherwise every quote inside it gets
        // backslash-escaped, nearly doubling this field's contribution to the
        // handler's transient JsonDocument + serialize footprint for no reason.
        String resetHistoryJson = _deps.preferences->getString("reset_history", "[]");
        doc["reset_history"] = serialized(resetHistoryJson);

        // Extended Health Stats (REQ-002)
        doc["uart_state"] = _deps.radar->getUARTStateString();
        doc["frame_rate"] = _deps.radar->getFrameRate();
        doc["error_count"] = _deps.radar->getErrorCount();
        doc["health_score"] = _deps.radar->getHealthScore();
        doc["radar_monitoring_disabled"] = _deps.securityMonitor->isRadarMonitoringDisabled();
        doc["csi_data_ok"] = !g_csiDataStarved.load();
        doc["crossmodal_desync"] = (_deps.securityMonitor->getCrossModalFlags() != 0);
        doc["coredump_present"] = coredumpPresent();
        {
            JsonObject bl = doc["boot_loop"].to<JsonObject>();
            bl["count"] = g_bootLoop.count;
            bl["safe_mode"] = g_safeMode;
            bl["last_reason"] = bootReasonName(g_bootLoopState.lastReason);
        }
        doc["free_heap"] = heapFreeUsable();
        doc["min_heap"] = heapMinFreeUsable();
        // dev12: free_heap/min_heap above are now MALLOC_CAP_8BIT — the heap a
        // failing `new` actually sees. Before dev12 they read MALLOC_CAP_INTERNAL
        // and ran ~42 kB higher for the same physical state on this board, which
        // is how nine field OOMs hid behind an apparently healthy 78-87 kB. Both
        // capabilities are published so that inflation stays auditable from the
        // outside on any hardware (see HeapMetrics.h).
        {
            HeapReading hr = heapReadingNow();
            JsonObject hp = doc["heap"].to<JsonObject>();
            hp["free_8bit"]           = hr.freeUsable;
            hp["largest_8bit"]        = hr.largestUsable;
            hp["min_free_8bit"]       = hr.minFreeUsable;
            hp["free_internal"]       = hr.freeInternal;
            hp["largest_internal"]    = hr.largestInternal;
            hp["unusable_internal"]   = heapUnusableInternalBytes(hr);
            hp["internal_misleading"] = heapInternalIsMisleading(hr);
        }
        // dev13: SSE was invisible from outside, which is why an undrained
        // client could drain the heap unnoticed. Publish its depth.
        if (_deps.events) {
            JsonObject se = doc["sse"].to<JsonObject>();
            se["clients"]       = _deps.events->count();
            se["avg_waiting"]   = _deps.events->avgPacketsWaiting();
            se["backlog_skips"] = g_sseBacklogSkips.load();
        }

        // dev19: how often the node dropped a publish/telemetry cycle because
        // the heap was under HEAP_MIN_FOR_PUBLISH, and how deep it went. The
        // serial line is rate-limited; these counters are not, so `skips` well
        // above `logged` means the dip repeats faster than the log admits.
        {
            JsonObject hs = doc["heap_skips"].to<JsonObject>();
            hs["mqtt"]          = g_mqttHeapSkips.skips();
            hs["mqtt_logged"]   = g_mqttHeapSkips.logged();
            hs["sse"]           = g_sseHeapSkips.skips();
            uint32_t low = g_mqttHeapSkips.lowestFree() < g_sseHeapSkips.lowestFree()
                         ? g_mqttHeapSkips.lowestFree() : g_sseHeapSkips.lowestFree();
            // Sentinel stays out of the JSON — a literal 4294967295 in a
            // dashboard reads as a number, not as "never happened".
            if (low != HEAP_SKIP_NO_READING) hs["lowest_free"] = low;
        }
        doc["chip_temp"] = temperatureRead();
        doc["reboot_inhibit"] = g_rebootInhibit.load();

        // dev7 L1: low-heap accept gate state (see HeapGatePolicy.h)
        JsonObject wg = doc["web_gate"].to<JsonObject>();
        wg["enabled"]       = g_webHeapGate.config().enabled;
        wg["closed"]        = g_webHeapGate.isClosed();
        wg["rejects_total"] = g_webHeapGate.rejectsTotal();
        wg["close_count"]   = g_webHeapGate.closeCount();
        // dev17: concurrent-request admission control. The gate above reads the
        // heap at accept time, which lags what an admitted connection will
        // spend — a burst of 15-20 parallel requests passed it and still ran
        // the node out of heap. These counters say which limit is actually
        // biting in the field (see WebAdmissionPolicy.h).
        if (GatedAsyncWebServer* gs = GatedAsyncWebServer::active()) {
            const WebAdmissionPolicy& adm = gs->admission();
            JsonObject ac = wg["admission"].to<JsonObject>();
            ac["max_in_flight"]   = adm.config().maxInFlight;
            ac["reserve_bytes"]   = adm.config().reserveBytes;
            ac["in_flight"]       = adm.inFlight();
            ac["peak_in_flight"]  = adm.peakInFlight();
            ac["admitted_total"]  = adm.admittedTotal();
            ac["rejects_conc"]    = adm.rejectsConcurrency();
            ac["rejects_reserve"] = adm.rejectsReserve();
            ac["slots_expired"]   = adm.slotsExpired();
        }

        // OTA rollback state
        const esp_partition_t* running = esp_ota_get_running_partition();
        esp_ota_img_states_t ota_state;
        const char* otaStateText = "unavailable";
        if (esp_ota_get_state_partition(running, &ota_state) == ESP_OK) {
            switch (ota_state) {
                case ESP_OTA_IMG_NEW:            otaStateText = "new"; break;
                case ESP_OTA_IMG_PENDING_VERIFY: otaStateText = "pending_verify"; break;
                case ESP_OTA_IMG_VALID:          otaStateText = "valid"; break;
                case ESP_OTA_IMG_INVALID:        otaStateText = "invalid"; break;
                case ESP_OTA_IMG_ABORTED:        otaStateText = "aborted"; break;
                case ESP_OTA_IMG_UNDEFINED:      otaStateText = "undefined"; break;
                default:                         otaStateText = "unknown"; break;
            }
        }
        doc["ota_state"] = otaStateText;

        JsonObject build = doc["build"].to<JsonObject>();
        build["rx_pin"]  = RADAR_RX_PIN;
        build["tx_pin"]  = RADAR_TX_PIN;
        build["out_pin"] = RADAR_OUT_PIN;

        // ETH.macAddress() and IPAddress::toString() each heap-allocate a
        // String that ArduinoJson then copies again into its own pool. The
        // MAC in particular was requested twice (chip.mac and ethernet.mac)
        // — two String allocations for the same six bytes. Format both
        // straight into stack buffers instead; zero extra heap traffic.
        uint8_t macBytes[6];
        ETH.macAddress(macBytes);
        char macStr[18];
        snprintf(macStr, sizeof(macStr), "%02X:%02X:%02X:%02X:%02X:%02X",
                 macBytes[0], macBytes[1], macBytes[2], macBytes[3], macBytes[4], macBytes[5]);
        IPAddress localIp = ETH.localIP();
        char ipStr[16];
        snprintf(ipStr, sizeof(ipStr), "%u.%u.%u.%u", localIp[0], localIp[1], localIp[2], localIp[3]);

        JsonObject chip = doc["chip"].to<JsonObject>();
        chip["model"]      = ESP.getChipModel();
        chip["revision"]   = ESP.getChipRevision();
        chip["cores"]      = ESP.getChipCores();
        chip["mac"]        = macStr;
        chip["flash_size"] = ESP.getFlashChipSize();

        JsonObject eth = doc["ethernet"].to<JsonObject>();
        eth["link_up"] = ETH.linkUp();
        eth["ip"] = ipStr;
        eth["mac"] = macStr;
        eth["speed"] = ETH.linkSpeed();
        // Flap accounting straight off the driver's own edges. link_up above is
        // a single sample and says nothing about a link that drops for 2 s at a
        // time; down_permille is the number that shows whether it is healthy.
        EthLinkFlapStats flap = g_ethFlap.stats(millis());
        JsonObject ethFlap = eth["flap"].to<JsonObject>();
        ethFlap["count"]           = flap.downCount;
        ethFlap["down_total_s"]    = flap.downTotalMs / 1000;
        ethFlap["longest_down_s"]  = flap.longestDownMs / 1000;
        ethFlap["current_down_s"]  = flap.currentDownMs / 1000;
        ethFlap["down_permille"]   = flap.downPermille;
        ethFlap["window_s"]        = flap.sinceMs / 1000;

        // dev15: which interface outbound TCP actually leaves by. This node is
        // dual-homed with both interfaces on one subnet, and WiFi STA outranks
        // ETH on route_prio, so the default silently moves. Until this field
        // existed the only way to answer it was a tcpdump on the LAN segment.
        // USE_CSI-only: the routing contest exists solely because the CSI
        // capture interface is a second netif. A runtime null check is not
        // enough — without the flag CSIService is an incomplete type here.
        #ifdef USE_CSI
        if (_deps.csiService) {
            JsonObject route = eth["route"].to<JsonObject>();
            route["eth_is_default"] = _deps.csiService->ethIsDefaultNetif();
            route["asserts"]        = _deps.csiService->ethNetifAssertCount();
            route["changes"]        = _deps.csiService->ethNetifChangeCount();
        }
        #endif

        JsonObject mqtt = doc["mqtt"].to<JsonObject>();
        mqtt["enabled"] = _deps.config->mqtt_enabled;
        mqtt["connected"] = _deps.mqttService->connected();
        mqtt["server"] = _deps.config->mqtt_server;
        mqtt["port"] = _deps.config->mqtt_port;
        mqtt["user"] = strlen(_deps.config->mqtt_user) > 0 ? "***" : "";
        mqtt["id"] = _deps.config->mqtt_id;
        mqtt["tls"] = (strcmp(_deps.config->mqtt_port, "8883") == 0);

        // Publish health diagnostics (v4.5.6 — detect stuck sessions before DMS)
        unsigned long lastPubMs = _deps.mqttService->getLastPublishTime();
        mqtt["last_publish_age_s"] = lastPubMs > 0 ? (millis() - lastPubMs) / 1000 : 0;
        mqtt["publish_fail_streak"] = _deps.mqttService->getPublishFailStreak();
        mqtt["publish_fail_total"]  = _deps.mqttService->getPublishFailTotal();
        mqtt["reconnect_total"]     = _deps.mqttService->getReconnectTotal();
        mqtt["last_fail_topic"]     = _deps.mqttService->getLastFailTopic();
        mqtt["last_fail_state"]     = _deps.mqttService->getLastFailState();
        mqtt["dms_restart_count"]   = _deps.preferences->getUInt("dms_count", 0);

        // CSI status (compiled flag + runtime active flag)
        JsonObject csi = doc["csi"].to<JsonObject>();
        #ifdef USE_CSI
        csi["compiled"] = true;
        csi["enabled"]  = _deps.config->csi_enabled;
        csi["active"]   = (_deps.csiService != nullptr) && _deps.csiService->isActive();
        if (_deps.csiService != nullptr) {
            csi["wifi_scan_state"] = wifiScanStateText(_deps.csiService->getWifiScanState());
            csi["capture_active"]  = _deps.csiService->isWifiCaptureActive();
            csi["threshold"]        = _deps.csiService->getThreshold();
            csi["idle_ready"]       = _deps.csiService->isIdleInitialized();
            csi["auto_cal_enabled"] = _deps.csiService->isAutoCalEnabled();
            csi["auto_cal_done"]    = _deps.csiService->isAutoCalDone();
            csi["auto_cal_quiet_s"] = _deps.csiService->getAutoCalQuietSeconds();
            csi["auto_cal_elapsed"] = _deps.csiService->getAutoCalQuietElapsed();
            // WiFi RSSI diagnostics (Codex 2026-04-22: device observed -81..-83 dBm,
            // surface warning for HA operators so they can see CSI is degraded).
            int rssi = _deps.csiService->getWifiRSSI();
            csi["wifi_rssi"]     = rssi;
            csi["rssi_low_snr"]  = (rssi != 0 && rssi < CSI_RSSI_WEAK_DBM);
            csi["rssi_too_hot"]  = (rssi != 0 && rssi > CSI_RSSI_HOT_DBM);
            // dev7: motion ticks frozen by packet starvation (threshold-path gate)
            csi["starved_ticks"]    = _deps.csiService->getStarvedTickCount();
            // csi2 stuck-motion state
            csi["stuck_motion_count"] = _deps.csiService->getStuckMotionCount();
            csi["stuck_raise_count"]  = _deps.csiService->getStuckRaiseCount();
            csi["queue_drops"]        = _deps.csiService->getQueueDrops();
            csi["ml_saturated"]       = _deps.csiService->isMlSaturated();
            csi["ml_duty_pct"]        = _deps.csiService->getMlDutyPct();
            csi["base_threshold"]     = _deps.csiService->getBaseThreshold();
            // csi3 BSSID change diagnostics
            csi["bssid_change_count"] = _deps.csiService->getBssidChangeCount();
            // csi4 adaptive threshold
            csi["adaptive_enabled"]   = _deps.csiService->isAdaptiveThresholdEnabled();
            csi["adaptive_threshold"] = _deps.csiService->getAdaptiveThreshold();
            csi["effective_threshold"]= _deps.csiService->getEffectiveThreshold();
            csi["p95_samples"]        = _deps.csiService->getP95SampleCount();
            csi["adaptive_percentile"]= _deps.csiService->getAdaptivePercentile();
            // csi5 NBVI subcarrier auto-selection
            csi["nbvi_enabled"]       = _deps.csiService->isNbviEnabled();
            csi["nbvi_ready"]         = _deps.csiService->isNbviReady();
            csi["nbvi_mask"]          = _deps.csiService->getNbviMask();
            csi["nbvi_active"]        = _deps.csiService->getNbviActiveCount();
            csi["nbvi_samples"]       = _deps.csiService->getNbviSamples();
            csi["nbvi_recalc_count"]  = _deps.csiService->getNbviRecalcCount();
            csi["nbvi_best_sc"]       = _deps.csiService->getNbviBestSC();
            csi["nbvi_worst_sc"]      = _deps.csiService->getNbviWorstSC();
            csi["nbvi_best_cv"]       = _deps.csiService->getNbviBestScore();
            csi["nbvi_worst_cv"]      = _deps.csiService->getNbviWorstScore();
            // csi6 site learning
            csi["learning_active"]           = _deps.csiService->isSiteLearning();
            csi["learning_progress"]         = _deps.csiService->getSiteLearningProgress() * 100.0f;
            csi["learning_elapsed_s"]        = _deps.csiService->getSiteLearningElapsedSec();
            csi["learning_duration_s"]       = _deps.csiService->getSiteLearningDurationSec();
            csi["learning_samples"]          = _deps.csiService->getSiteLearningAcceptedSamples();
            csi["learning_rejected_motion"]  = _deps.csiService->getSiteLearningRejectedMotion();
            csi["learning_rejected_radar"]   = _deps.csiService->getSiteLearningRejectedRadar();
            csi["learning_bssid_resets"]     = _deps.csiService->getSiteLearningResetBssid();
            csi["learning_threshold_estimate"] = _deps.csiService->getSiteLearningThresholdEstimate();
            csi["model_ready"]               = _deps.csiService->hasLearnedSiteModel();
            csi["learned_threshold"]         = _deps.csiService->getLearnedThreshold();
            csi["learned_mean_variance"]     = _deps.csiService->getLearnedVarianceMean();
            csi["learned_std_variance"]      = _deps.csiService->getLearnedVarianceStd();
            csi["learned_max_variance"]      = _deps.csiService->getLearnedVarianceMax();
            csi["learned_samples"]           = _deps.csiService->getLearnedSampleCount();
            csi["learn_refresh_count"]       = _deps.csiService->getLearnRefreshCount();
            // csi8 MLP
            csi["ml_enabled"]     = _deps.csiService->isMlEnabled();
            csi["ml_probability"] = _deps.csiService->getMlProbability();
            csi["ml_motion"]      = _deps.csiService->getMlMotionState();
            csi["ml_threshold"]   = _deps.csiService->getMlThreshold();
        }
        #else
        csi["compiled"] = false;
        csi["enabled"]  = false;
        csi["active"]   = false;
        #endif

        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/radar/learn-static", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        uint16_t dur = 180;
        if (request->hasParam("duration")) dur = request->getParam("duration")->value().toInt();
        dur = constrain(dur, 30, 28800);
        if (_deps.radar->startStaticLearn(dur)) {
            request->send(200, "text/plain", "Learn started");
        } else {
            request->send(409, "text/plain", "Already running");
        }
    });

    _deps.server->on("/api/radar/learn-static", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        _deps.radar->getLearnResultJson(doc);
        sendJsonBuffered(request, doc);
    });

    // Auto-create ignore_static_only zone from learn results
    _deps.server->on("/api/radar/apply-learn", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;

        // Get learn results
        JsonDocument learnDoc;
        _deps.radar->getLearnResultJson(learnDoc);

        if (!(learnDoc["suggest_ready"] | false)) {
            request->send(409, "text/plain", "No valid learn data — run /learn first");
            return;
        }

        int minCm = learnDoc["suggest_min_cm"] | 0;
        int maxCm = learnDoc["suggest_max_cm"] | 0;
        int topGate = learnDoc["top_gate"] | 0;

        // Optional custom name from query param
        String zoneName = "refl_g" + String(topGate);
        if (request->hasParam("name")) {
            zoneName = request->getParam("name")->value();
            zoneName = zoneName.substring(0, 15); // fit AlertZone.name[16]
        }

        // Parse existing zones. BA-05: if the read lock times out, DO NOT fall
        // back to "[]" — that would treat every existing zone as absent and, on
        // the write below, overwrite the whole zone list with just this one new
        // zone (silent data loss, inv #12). Fail closed with 503 instead.
        JsonDocument zonesDoc;
        String currentZones;
        if (!(_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE)) {
            request->send(503, "text/plain", "Zone config busy, retry");
            return;
        }
        currentZones = *_deps.zonesJson;
        xSemaphoreGive(*_deps.zonesMutex);
        deserializeJson(zonesDoc, currentZones);
        JsonArray arr = zonesDoc.to<JsonArray>();

        // Check for overlapping zone
        for (JsonObject z : arr) {
            int zMin = z["min"] | 0;
            int zMax = z["max"] | 0;
            if (minCm <= zMax && maxCm >= zMin) {
                request->send(409, "text/plain",
                    "Overlaps with existing zone '" + String((const char*)(z["name"] | "?")) + "' (" + String(zMin) + "-" + String(zMax) + "cm)");
                return;
            }
        }

        // Append new ignore_static_only zone
        JsonObject newZone = arr.add<JsonObject>();
        newZone["name"] = zoneName;
        newZone["min"] = minCm;
        newZone["max"] = maxCm;
        newZone["level"] = 0;
        newZone["delay"] = 0;
        newZone["enabled"] = true;
        newZone["alarm_behavior"] = 3;  // ignore_static_only

        String newJson;
        serializeJson(zonesDoc, newJson);
        if (!configZonesJsonFits(newJson.length())) {
            request->send(413, "text/plain", "Zone list full (NVS limit 999 bytes)");
            return;
        }

        // Schedule zones update (same mechanism as POST /api/zones). BA-05: if
        // the write lock times out, report 503 — do not fall through to a
        // "created" success below when nothing was actually queued.
        if (!(_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE)) {
            request->send(503, "text/plain", "Zone config busy, retry");
            return;
        }
        *_deps.pendingZonesJson = newJson;
        *_deps.pendingZonesUpdate = true;
        xSemaphoreGive(*_deps.zonesMutex);

        DBG("WEB", "Auto-zone from learn: %s %d-%dcm (behavior=3)", zoneName.c_str(), minCm, maxCm);

        JsonDocument respDoc;
        respDoc["status"] = "created";
        respDoc["zone_name"] = zoneName;
        respDoc["min_cm"] = minCm;
        respDoc["max_cm"] = maxCm;
        respDoc["alarm_behavior"] = 3;
        sendJsonBuffered(request, respDoc);
    });

    // T1: Prometheus text exposition pro Grafana/Prometheus mimo Home Assistant.
    // Basic auth (ne Digest) — prometheus scrape_config umí jen basic_auth a
    // platí stejná AsyncTCP rationale jako u checkAuthBasic.
    _deps.server->on("/metrics", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        MetricsSnapshot m;
        m.fw_version = _deps.fwVersion ? _deps.fwVersion : "";
        m.uptime_s   = millis() / 1000;
        m.heap_free  = heapFreeUsable();
        m.heap_min   = heapMinFreeUsable();
        m.heap_largest = heapLargestUsable();
        m.chip_temp_c  = temperatureRead();
        m.radar_connected    = _deps.radar->isRadarConnected();
        m.radar_monitoring_disabled = _deps.securityMonitor->isRadarMonitoringDisabled();
        m.radar_frame_rate   = _deps.radar->getFrameRate();
        m.radar_error_count  = _deps.radar->getErrorCount();
        m.radar_health_score = _deps.radar->getHealthScore();
        m.eth_link_up    = ETH.linkUp();
        EthLinkFlapStats flapMetrics = g_ethFlap.stats(millis());
        m.eth_flap_count     = flapMetrics.downCount;
        m.eth_down_total_s   = flapMetrics.downTotalMs / 1000;
        m.eth_down_permille  = flapMetrics.downPermille;
        m.eth_speed_mbps = ETH.linkSpeed();
        m.mqtt_connected = _deps.mqttService->connected();
        m.mqtt_publish_fail_total = _deps.mqttService->getPublishFailTotal();
        m.mqtt_reconnect_total    = _deps.mqttService->getReconnectTotal();
        m.auth_ok_total   = _authOkCount;
        m.auth_fail_total = _authFailCount;
        m.alarm_state = (int)_deps.securityMonitor->getAlarmState();
        m.alarm_armed = _deps.securityMonitor->isArmed();
        m.fusion_enabled    = _deps.config->fusion_enabled;
        m.fusion_presence   = _deps.securityMonitor->isFusionPresence();
        m.fusion_confidence = _deps.securityMonitor->getFusionConfidence();
        #ifdef USE_CSI
        if (_deps.csiService != nullptr) {
            m.csi_present = true;
            m.csi_active = _deps.csiService->isActive();
            m.csi_packets_total = _deps.csiService->getPacketCount();
            m.csi_packet_rate   = _deps.csiService->getPacketRate();
            m.csi_wifi_rssi_dbm = _deps.csiService->getWifiRSSI();
            m.csi_effective_threshold = _deps.csiService->getEffectiveThreshold();
            m.csi_motion = _deps.csiService->getMotionState();
            m.csi_ml_probability = _deps.csiService->getMlProbability();
            m.csi_data_ok = !g_csiDataStarved.load();
        }
        #endif
        // static = BSS, ne stack async_tcp tasku; handlery běží sériově v jednom tasku
        static char buf[4096];
        size_t len = buildMetricsText(m, buf, sizeof(buf));
        if (len == 0) {
            request->send(500, "text/plain", "metrics buffer overflow");
            return;
        }
        // Known-length buffered response instead of beginResponseStream() —
        // its AsyncResponseStream cbuf grows via a throwing operator new, the
        // same bad_alloc/async_tcp-abort failure mode sendJsonBuffered() above
        // was built to avoid (2026-07-16 panic RCA). Copy out of the static
        // build buffer: the response is asynchronous and a later request may
        // overwrite that buffer before this response has drained.
        char* raw = new (std::nothrow) char[len];
        if (raw == nullptr) { request->abort(); return; }  // OOM: abort() is alloc-free; request->send() would re-alloc & panic in async_tcp (coredump 2026-08-12)
        memcpy(raw, buf, len);
        std::shared_ptr<char> responseBuf(raw, std::default_delete<char[]>());
        AsyncWebServerResponse* response2 = request->beginResponse(
            "text/plain; version=0.0.4; charset=utf-8", len,
            [responseBuf, len](uint8_t* dst, size_t maxLen, size_t index) -> size_t {
                if (index >= len) return 0;
                size_t chunk = (maxLen < len - index) ? maxLen : (len - index);
                // cppcheck-suppress arithOperationsOnVoidPointer ; shared_ptr<char>::get() je char*, ne void* (cppcheck nerozřeší šablonu)
                memcpy(dst, responseBuf.get() + index, chunk);
                return chunk;
            });
        request->send(response2);
    });
}

void setupConfigRoutes() {
    // --- Global Config ---
    // NOTE: exact() is required so that /api/config/export and /api/config/import
    // reach their own handlers below. Without it, /api/config's prefix match
    // silently swallows the /export and /import subroutes.
    _deps.server->on(AsyncURIMatcher::exact("/api/config"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;

        doc["min_gate"] = _deps.radar->getMinGate();
        doc["max_gate"] = _deps.radar->getMaxGate();
        doc["duration"] = _deps.radar->getMaxGateDuration();
        doc["hold_time"] = _deps.radar->getHoldTime();
        doc["resolution"] = _deps.config->radar_resolution;
        doc["led_start"] = _deps.config->startup_led_sec;
        doc["led_en"] = _deps.config->led_enabled;
        doc["sse_auth"] = _deps.config->sse_auth;
        doc["chip_temp_interval"] = _deps.config->chip_temp_interval;
        doc["eng_mode"] = _deps.radar->isEngineeringMode();

        JsonArray mov = doc["mov_sens"].to<JsonArray>();
        JsonArray stat = doc["stat_sens"].to<JsonArray>();

        const uint8_t* m = _deps.radar->getMotionSensitivityArray();
        const uint8_t* s = _deps.radar->getStaticSensitivityArray();

        for(int i=0; i<14; i++) {
            mov.add(m[i]);
            stat.add(s[i]);
        }

        sendJsonBuffered(request, doc);
    });

    _deps.server->on(AsyncURIMatcher::exact("/api/config"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;

        // Validate hostname before any other field is applied so a bad value
        // leaves the whole request unsaved. Config field is 33 bytes -> max 32.
        if (request->hasParam("hostname")) {
            const String& hn = request->getParam("hostname")->value();
            if (hn.length() > 32 || !hostnameIsValid(hn.c_str())) {
                request->send(400, "text/plain",
                    "Invalid hostname (1-32 chars, letters/digits/'-', no leading or trailing '-')");
                return;
            }
        }

        bool changed = false;
        bool needsReboot = false;

        if (request->hasParam("min_gate") && request->hasParam("gate")) {
             int min_gate = request->getParam("min_gate")->value().toInt();
             int max_gate = request->getParam("gate")->value().toInt();

             if (min_gate >= 0 && min_gate <= 13 && max_gate >= 1 && max_gate <= 13 && min_gate <= max_gate) {
                 _deps.radar->setParamConfig((uint8_t)min_gate, (uint8_t)max_gate, 10);
                 _deps.preferences->putUInt("radar_min", min_gate);
                 _deps.preferences->putUInt("radar_max", max_gate);
                 changed = true;
             }
        }

        if (request->hasParam("hold")) {
            unsigned long hold = request->getParam("hold")->value().toInt();
            if (hold >= 1 && hold <= 300000) {
                _deps.radar->setHoldTime(hold);
                _deps.preferences->putULong("hold_time", hold);
                changed = true;
            }
        }

        if (request->hasParam("mov")) {
            int mov = request->getParam("mov")->value().toInt();
            _deps.radar->setMotionSensitivity((uint8_t)mov);
            changed = true;
        }

        if (request->hasParam("led_en")) {
            bool en = request->getParam("led_en")->value() == "1";
            _deps.config->led_enabled = en;
            _deps.preferences->putBool("led_en", en);
            changed = true;
        }

        if (request->hasParam("sse_auth")) {
            bool en = request->getParam("sse_auth")->value() == "1";
            _deps.config->sse_auth = en;
            _deps.preferences->putBool("sse_auth", en);
            changed = true;
        }

        if (request->hasParam("chip_temp_interval")) {
            int intv = request->getParam("chip_temp_interval")->value().toInt();
            if (intv >= 0 && intv <= 86400) {
                _deps.config->chip_temp_interval = (uint16_t)intv;
                _deps.preferences->putUShort("temp_intv", (uint16_t)intv);
                changed = true;
            }
        }

        if (request->hasParam("hostname")) {
            String hn = request->getParam("hostname")->value();
            {   // already validated above
                strncpy(_deps.config->hostname, hn.c_str(), sizeof(_deps.config->hostname)-1);
                _deps.preferences->putString("hostname", hn);
                changed = true;
                needsReboot = true;
            }
        }

        if (request->hasParam("resolution")) {
            float res = request->getParam("resolution")->value().toFloat();
            if (res >= 0.19f && res <= 0.21f) res = 0.20f;
            else if (res >= 0.49f && res <= 0.51f) res = 0.50f;
            else if (res >= 0.74f && res <= 0.76f) res = 0.75f;
            if (res == 0.20f || res == 0.50f || res == 0.75f) {
               _deps.config->radar_resolution = res;
               _deps.preferences->putFloat("radar_res", res);
               _deps.radar->setResolution(res);  // Send cmd 0x01 to radar
               changed = true;
               needsReboot = true;
            }
        }

        if (changed) {
            request->send(200, "text/plain", needsReboot ? "Config saved, rebooting..." : "Config saved");
            if (needsReboot) *_deps.shouldReboot = true;
        } else {
            request->send(400, "text/plain", "No valid parameters provided");
        }
    });

    // /api/wifi/config removed — POE board has no WiFi

    // --- MQTT Config ---
    _deps.server->on("/api/mqtt/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;

        // POST body only (2nd arg = true) — the broker password must never ride
        // in the query string, where it leaks into logs / the /api/debug buffer.
        // The whole form is read from the body so all fields stay together (S-0).
        bool en = true;
        if (request->hasParam("enabled", true)) {
             en = (request->getParam("enabled", true)->value() == "1");
             _deps.preferences->putBool("mqtt_en", en);
             _deps.config->mqtt_enabled = en;
        }

        if (request->hasParam("server", true)) {
            if (request->hasParam("id", true) &&
                !configMqttIdValid(request->getParam("id", true)->value().c_str())) {
                request->send(400, "text/plain", "id must be 1-30 chars [A-Za-z0-9_-]");
                return;
            }
            String s = request->getParam("server", true)->value();
            _deps.preferences->putString("mqtt_server", s);
            s.toCharArray(_deps.config->mqtt_server, 60);

            if (request->hasParam("port", true)) {
                String p = request->getParam("port", true)->value();
                _deps.preferences->putString("mqtt_port", p);
                p.toCharArray(_deps.config->mqtt_port, 6);
            }
            if (request->hasParam("user", true)) {
                String u = request->getParam("user", true)->value();
                if (u != "***") { _deps.preferences->putString("mqtt_user", u); u.toCharArray(_deps.config->mqtt_user, 40); }
            }
            if (request->hasParam("pass", true)) {
                String pw = request->getParam("pass", true)->value();
                if (pw != "***") { _deps.preferences->putString("mqtt_pass", pw); pw.toCharArray(_deps.config->mqtt_pass, 40); }
            }

            String id = request->hasParam("id", true) ? request->getParam("id", true)->value() : String(_deps.config->mqtt_id);
            _deps.preferences->putString("mqtt_id", id);
            id.toCharArray(_deps.config->mqtt_id, 40);
        }

        request->send(200, "text/plain", "Saved");
        *_deps.shouldReboot = true;
    });

    _deps.server->on("/api/preset", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (request->hasParam("name")) {
            String name = request->getParam("name")->value();
            DBG("WEB", "Applying preset: %s", name.c_str());
            
            if (name == "indoor") {
                _deps.radar->setMotionSensitivity(50);
                _deps.radar->setStaticSensitivity(40);
                _deps.securityMonitor->setPetImmunity(5);
                _deps.preferences->putUInt("sec_pet", 5);
            } 
            else if (name == "outdoor") {
                uint8_t m[14] = {20,30,40,40,40,40,40,40,40,40,40,30,20,10};
                _deps.radar->setMotionSensitivity(m);
                _deps.radar->setStaticSensitivity(20);
                _deps.securityMonitor->setPetImmunity(15);
                _deps.preferences->putUInt("sec_pet", 15);
            }
            else if (name == "pet") {
                uint8_t m[14] = {10,10,15,30,45,50,50,50,50,50,50,50,50,50};
                _deps.radar->setMotionSensitivity(m);
                _deps.radar->setStaticSensitivity(25);
                _deps.securityMonitor->setPetImmunity(25);
                _deps.preferences->putUInt("sec_pet", 25);
            }
            
            request->send(200, "text/plain", "Preset applied");
        } else {
            request->send(400, "text/plain", "Missing name");
        }
    });

    _deps.server->on("/api/security_preset", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["preset"] = secPresetName(_deps.securityMonitor->getSecurityPreset());
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/security_preset", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!request->hasParam("name")) {
            request->send(400, "text/plain", "Missing name");
            return;
        }
        SecPreset preset;
        String name = request->getParam("name")->value();
        if (!parseSecPreset(name.c_str(), preset)) {
            request->send(400, "text/plain", "Unknown security preset");
            return;
        }
        _deps.securityMonitor->applySecurityPreset(preset);
        _deps.preferences->putUInt("sec_preset", (uint32_t)preset);
        if (_deps.mqttService) {
            _deps.mqttService->requestPresetPublish(preset);
        }
        JsonDocument doc;
        doc["preset"] = secPresetName(preset);
        sendJsonBuffered(request, doc);
    });

    // --- Telegram Config ---
    _deps.server->on("/api/telegram/config", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["enabled"] = _deps.telegramBot->isEnabled();
        doc["token"] = strlen(_deps.telegramBot->getToken()) > 0 ? "***" : "";
        doc["chat_id"] = strlen(_deps.telegramBot->getChatId()) > 0 ? "***" : "";

        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/telegram/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        auto getP = [&](const char* n) -> String {
            if (request->hasParam(n, true)) return request->getParam(n, true)->value();
            if (request->hasParam(n))       return request->getParam(n)->value();
            return "";
        };
        String token = getP("token");
        String chat  = getP("chat_id");
        bool enabled = getP("enabled") == "1";

        if (token.length() > 0 && token != "***") {
            _deps.telegramBot->setToken(token.c_str());
        }
        if (chat.length() > 0 && chat != "***") {
            _deps.telegramBot->setChatId(chat.c_str());
        }
        _deps.notificationService->setTelegramConfig(
            _deps.telegramBot->getToken(), _deps.telegramBot->getChatId());
        _deps.telegramBot->setEnabled(enabled);

        request->send(200, "text/plain", "Telegram config saved");
        if (enabled) *_deps.shouldReboot = true;
    });

    // Webhook provisioning (docs/PHYSICAL_SECURITY_HARDENING_CZ.md §6.4 —
    // všechna tajemství musí jít nahrát za běhu, bez compile-time defaultů).
    _deps.server->on("/api/notifications/config", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["enabled"] = _deps.notificationService->isEnabled();
        doc["dc_webhook"] = strlen(_deps.notificationService->getConfig().discord_webhook) > 0 ? "***" : "";
        doc["gen_webhook"] = strlen(_deps.notificationService->getConfig().generic_webhook) > 0 ? "***" : "";
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/notifications/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        auto getP = [&](const char* n, bool& present) -> String {
            if (request->hasParam(n, true)) { present = true; return request->getParam(n, true)->value(); }
            if (request->hasParam(n))       { present = true; return request->getParam(n)->value(); }
            present = false;
            return "";
        };
        bool hasDc = false, hasGen = false, hasEn = false;
        String dc  = getP("dc_webhook", hasDc);
        String gen = getP("gen_webhook", hasGen);
        String en  = getP("enabled", hasEn);

        // "***" = beze změny (parita s config export/import); prázdná = smazat.
        if (hasDc && configImportValueIsRedacted(dc.c_str())) hasDc = false;
        if (hasGen && configImportValueIsRedacted(gen.c_str())) hasGen = false;

        if (hasDc && !configImportWebhookValid(dc.c_str())) {
            request->send(400, "text/plain", "Invalid dc_webhook (https:// only, max 255)");
            return;
        }
        if (hasGen && !configImportWebhookValid(gen.c_str())) {
            request->send(400, "text/plain", "Invalid gen_webhook (https:// only, max 255)");
            return;
        }

        if (hasDc)  _deps.notificationService->setDiscordWebhook(dc.c_str());
        if (hasGen) _deps.notificationService->setGenericWebhook(gen.c_str());
        if (hasEn)  _deps.notificationService->setEnabled(en == "1");

        request->send(200, "text/plain", "Notification config saved");
        // Webhook fronta a task vznikají v begin() — změny se projeví po restartu.
        if ((hasDc || hasGen || hasEn) && _deps.notificationService->isEnabled()) {
            *_deps.shouldReboot = true;
        }
    });

    _deps.server->on(AsyncURIMatcher::exact("/api/telegram/test"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        String testMsg = "🔔 *Test Notifikace*\n";
        testMsg += "📡 " + String(_deps.config->mqtt_id) + "\n";
        testMsg += "🌐 " + ETH.localIP().toString() + "\n";
        testMsg += "🏷️ FW: " + String(_deps.fwVersion);
        uint32_t requestId = _deps.telegramBot->enqueueTestMessage(testMsg);
        JsonDocument resDoc;
        resDoc["accepted"] = requestId != 0;
        if (requestId != 0) {
            resDoc["request_id"] = requestId;
            resDoc["status"] = "queued";
        } else {
            resDoc["error"] = "Test already running or queue unavailable";
        }
        sendJsonBuffered(request, resDoc, requestId != 0 ? 202 : 409);
    });

    _deps.server->on(AsyncURIMatcher::exact("/api/telegram/test/status"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!request->hasParam("id")) {
            request->send(400, "application/json", "{\"error\":\"Missing request id\"}");
            return;
        }
        uint32_t requestId = strtoul(request->getParam("id")->value().c_str(), nullptr, 10);
        TelegramTestState state = _deps.telegramBot->getTestState(requestId);
        if (state == TelegramTestState::UNKNOWN) {
            request->send(404, "application/json", "{\"error\":\"Unknown request id\"}");
            return;
        }
        JsonDocument resDoc;
        resDoc["request_id"] = requestId;
        resDoc["status"] = telegramTestStateText(state);
        resDoc["done"] = telegramTestStateTerminal(state);
        resDoc["success"] = state == TelegramTestState::SUCCEEDED;
        sendJsonBuffered(request, resDoc);
    });

    // --- Auth Config ---
    _deps.server->on("/api/auth/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        // BA-02: admin username/password are secrets — read them from the POST
        // body (hasParam(name, true)), never the query string, so they don't
        // land in access logs / proxy traces / browser history (inv #8). This is
        // the same GET-query leak S-0 closed for mqtt-pin/mqtt_pass; auth/config
        // was missed then. Frontend saveAuth() now posts a urlencoded body.
        if (request->hasParam("user", true) && request->hasParam("pass", true)) {
            String user = request->getParam("user", true)->value();
            String pass = request->getParam("pass", true)->value();
            if (configAuthCredentialValid(user.c_str()) && configAuthCredentialValid(pass.c_str())) {
                strncpy(_deps.config->auth_user, user.c_str(), sizeof(_deps.config->auth_user)-1);
                strncpy(_deps.config->auth_pass, pass.c_str(), sizeof(_deps.config->auth_pass)-1);
                _deps.preferences->putString("auth_user", user);
                _deps.preferences->putString("auth_pass", pass);
                request->send(200, "text/plain", "Credentials changed, rebooting...");
                *_deps.shouldReboot = true;
            } else {
                request->send(400, "text/plain", "User and password must be 4-19 chars");
            }
        } else {
            request->send(400, "text/plain", "Missing params");
        }
    });

    // --- Zones ---
    _deps.server->on("/api/zones", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        String copy;
        if (_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            copy = *_deps.zonesJson;
            xSemaphoreGive(*_deps.zonesMutex);
        } else {
            copy = "[]";
        }
        request->send(200, "application/json", copy);
    });

    _deps.server->on("/api/zones", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;

        // Slab layout matches /api/config/import: byte[0]=status (1=oversize),
        // byte[1..]=null-terminated JSON. Validate JSON shape here before
        // queueing so the worker thread can trust pendingZonesJson.
        uint8_t* slab = (uint8_t*)request->_tempObject;
        if (!slab) {
            request->send(400, "text/plain", "Body required");
            return;
        }
        if (slab[0] == 1) {
            free(slab);
            request->_tempObject = nullptr;
            request->send(413, "text/plain", "Body too large (max 4 KB)");
            return;
        }
        char* bodyData = (char*)(slab + 1);
        if (strlen(bodyData) == 0) {
            free(slab);
            request->_tempObject = nullptr;
            request->send(400, "text/plain", "Body empty");
            return;
        }
        // NVS slot drží jen < 1000 B; delší seznam by se tiše nezapsal (200 bez efektu).
        if (!configZonesJsonFits(strlen(bodyData))) {
            free(slab);
            request->_tempObject = nullptr;
            request->send(413, "text/plain", "Zones JSON too large (max 999 bytes)");
            return;
        }
        JsonDocument validateDoc;
        DeserializationError jerr = deserializeJson(validateDoc, bodyData);
        if (jerr) {
            free(slab);
            request->_tempObject = nullptr;
            request->send(400, "text/plain", String("Invalid JSON: ") + jerr.c_str());
            return;
        }
        bool queued = false;
        if (_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            *_deps.pendingZonesJson = String(bodyData);
            *_deps.pendingZonesUpdate = true;
            xSemaphoreGive(*_deps.zonesMutex);
            queued = true;
        }
        free(slab);
        request->_tempObject = nullptr;
        if (!queued) {
            request->send(503, "text/plain", "Zone config busy, retry");
            return;
        }
        request->send(200, "text/plain", "Zones received");
    }, NULL, captureSlabBody);

    // Export/import (src/web/WebRoutesConfig.cpp) — registrovano posledni, jako driv.
    setupConfigTransferRoutes();
}

void setupSecurityRoutes() {
    _deps.server->on("/api/security/config", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        JsonDocument doc;
        doc["antimask_time"] = _deps.securityMonitor->getAntiMaskTime() / 1000;
        doc["antimask_enabled"] = _deps.securityMonitor->isAntiMaskEnabled();
        doc["loiter_time"] = _deps.securityMonitor->getLoiterTime() / 1000;
        doc["loiter_alert"] = _deps.securityMonitor->isLoiterAlertEnabled();
        doc["heartbeat"] = _deps.securityMonitor->getHeartbeatInterval() / INTERVAL_TELEMETRY_IDLE_MS;
        doc["pet_immunity"] = _deps.radar->getMinMoveEnergy();
        doc["crossmodal_enabled"] = _deps.securityMonitor->isCrossModalEnabled();
        doc["corroboration_enabled"] = _deps.securityMonitor->isCorroborationEnabled();
        doc["corroboration_window_ms"] = _deps.securityMonitor->getCorroborationWindowMs();
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/security/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;

        // Nejdřív zvalidovat všechna čísla, ať se při chybě nic nezmění.
        long amSec = 0, loSec = 0, hbHours = 0;
        if (request->hasParam("antimask") &&
            !configParseBoundedUInt(request->getParam("antimask")->value().c_str(), SEC_ANTIMASK_MAX_S, amSec)) {
            request->send(400, "text/plain", "antimask must be 0-3600 seconds");
            return;
        }
        if (request->hasParam("loiter") &&
            !configParseBoundedUInt(request->getParam("loiter")->value().c_str(), SEC_LOITER_MAX_S, loSec)) {
            request->send(400, "text/plain", "loiter must be 0-3600 seconds");
            return;
        }
        if (request->hasParam("heartbeat") &&
            !configParseBoundedUInt(request->getParam("heartbeat")->value().c_str(), SEC_HEARTBEAT_MAX_H, hbHours)) {
            request->send(400, "text/plain", "heartbeat must be 0-24 hours");
            return;
        }

        if (request->hasParam("antimask")) {
            unsigned long val = (unsigned long)amSec * 1000UL;
            _deps.securityMonitor->setAntiMaskTime(val);
            _deps.preferences->putULong("sec_antimask", val);
        }
        if (request->hasParam("antimask_en")) {
            bool en = (request->getParam("antimask_en")->value() == "1");
            _deps.securityMonitor->setAntiMaskEnabled(en);
            _deps.preferences->putBool("sec_am_en", en);
        }
        if (request->hasParam("loiter")) {
            unsigned long val = (unsigned long)loSec * 1000UL;
            _deps.securityMonitor->setLoiterTime(val);
            _deps.preferences->putULong("sec_loiter", val);
        }
        if (request->hasParam("loiter_alert")) {
            bool en = (request->getParam("loiter_alert")->value() == "1");
            _deps.securityMonitor->setLoiterAlertEnabled(en);
            _deps.preferences->putBool("sec_loit_en", en);
        }
        if (request->hasParam("heartbeat")) {
            unsigned long val = (unsigned long)hbHours * INTERVAL_TELEMETRY_IDLE_MS;
            _deps.securityMonitor->setHeartbeatInterval(val);
            _deps.preferences->putULong("sec_hb", val);
        }
        if (request->hasParam("pet")) {
            int val = request->getParam("pet")->value().toInt();
            if(val >= 0 && val <= 100) {
                 _deps.radar->setMinMoveEnergy((uint8_t)val);
                 _deps.securityMonitor->setPetImmunity((uint8_t)val);
                 _deps.preferences->putUInt("sec_pet", (uint8_t)val);
            }
        }
        if (request->hasParam("crossmodal_enabled")) {
            bool en = request->getParam("crossmodal_enabled")->value() == "1";
            _deps.securityMonitor->setCrossModalEnabled(en);
            _deps.preferences->putBool("sec_xmodal", en);
        }
        if (request->hasParam("corroboration_enabled")) {
            bool en = request->getParam("corroboration_enabled")->value() == "1";
            _deps.securityMonitor->setCorroborationEnabled(en);
            _deps.preferences->putBool("sec_corrob", en);
        }
        if (request->hasParam("corroboration_window_ms")) {
            uint32_t windowMs =
                (uint32_t)request->getParam("corroboration_window_ms")->value().toInt();
            if (windowMs > 0) {
                _deps.securityMonitor->setCorroborationWindowMs(windowMs);
                _deps.preferences->putULong("sec_corrob_ms", windowMs);
            }
        }
        request->send(200, "text/plain", "Security config saved");
    });

    // MQTT alarm PIN — required prefix for ARM_*/DISARM commands via MQTT
    // Empty pin = no PIN check (backwards compat). Set to 4+ chars to enable.
    _deps.server->on("/api/security/mqtt-pin", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        String pin = _deps.preferences->getString("sec_mqtt_pin", "");
        doc["pin_set"] = pin.length() > 0;
        doc["pin_length"] = (int)pin.length();
        sendJsonBuffered(request, doc);
    });
    _deps.server->on("/api/security/mqtt-pin", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        // Read from POST body only — a PIN in the query string leaks into access
        // logs / shell history / the /api/debug ring buffer (S-0).
        if (!request->hasParam("pin", true)) {
            request->send(400, "text/plain", "Missing 'pin' param (send in POST body; empty string to disable)");
            return;
        }
        String pin = request->getParam("pin", true)->value();
        if (pin.length() > 0 && pin.length() < 4) {
            request->send(400, "text/plain", "PIN must be empty (disable) or at least 4 characters");
            return;
        }
        _deps.preferences->putString("sec_mqtt_pin", pin);
        if (pin.length() == 0) {
            request->send(200, "text/plain", "MQTT PIN disabled");
            return;
        }
        // M-5: a PIN and Home Assistant alarm control are mutually exclusive. HA's
        // alarm_control_panel discovery is code_*_required:false, so it publishes
        // bare ARM/DISARM — which the PIN guard rejects. Warn if MQTT is enabled.
        bool mqttOn = _deps.config != nullptr && _deps.config->mqtt_enabled;
        request->send(200, "text/plain", mqttOn
            ? "MQTT PIN set. WARNING: Home Assistant sends bare ARM/DISARM and will be REJECTED while a PIN is set — use the PIN OR HA alarm control, not both."
            : "MQTT PIN set");
    });
}

void setupSystemRoutes() {
    // O-2: one runtime-operation snapshot for every HTTP consumer.
    _deps.server->on("/api/operation/status", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.runtimeOperationCoordinator == nullptr) {
            request->send(503, "application/json", "{\"error\":\"operation coordinator unavailable\"}");
            return;
        }

        RuntimeOperationStatus status = _deps.runtimeOperationCoordinator->status();
        JsonDocument doc;
        doc["active"] = status.operation != RuntimeOperation::IDLE;
        doc["operation"] = runtimeOperationText(status.operation);
        doc["failure"] = runtimeOperationFailureText(status.failure);
        doc["owner_id"] = static_cast<unsigned>(status.ownerId);
        doc["last_progress_ms"] = status.lastProgressMs;
        doc["timeout_ms"] = status.timeoutMs;
        doc["elapsed_ms"] = status.operation != RuntimeOperation::IDLE
            ? static_cast<uint32_t>(millis() - status.lastProgressMs) : 0;
        sendJsonBuffered(request, doc);
    });

    // rc3: Unauthenticated diagnostic endpoint — by design no checkAuth().
    // Purpose: be reachable when /api/* digest auth degrades (.161 pattern:
    // boot+~1h11min → 100% 401). Returns liveness + heap + auth counters so
    // an external observer can see the web server is alive and quantify auth
    // failure rate even after digest auth starts rejecting authenticated
    // requests. Payload contains no secrets, no config, no PII.
    _deps.server->on("/healthz", HTTP_GET, [](AsyncWebServerRequest *request) {
        JsonDocument doc;
        unsigned long now = millis();
        doc["fw"] = _deps.fwVersion ? _deps.fwVersion : "";
        doc["uptime_s"] = now / 1000;
        doc["heap_free"] = heapFreeUsable();
        doc["heap_largest"] = heapLargestUsable();      // largest free block (fragmentation indicator)
        doc["heap_min_ever"] = heapMinFreeUsable();
        // dev12: bytes MALLOC_CAP_INTERNAL counts that no allocation can reach
        doc["heap_unusable_internal"] = heapUnusableInternalBytes(heapReadingNow());
        // ETH flap rate — an unauthenticated observer can watch the link
        // quality without polling the whole /api/health document.
        EthLinkFlapStats ethFlapz = g_ethFlap.stats(now);
        doc["eth_flaps"] = ethFlapz.downCount;
        doc["eth_down_permille"] = ethFlapz.downPermille;
        doc["auth_ok"]   = _authOkCount;
        doc["auth_fail"] = _authFailCount;
        doc["notification_tls_blocked"] = _deps.notificationService &&
            _deps.notificationService->isWebhookTlsBlocked();
        // Age in seconds since last successful / failed auth. -1 = never seen yet.
        doc["last_auth_ok_age_s"]   = (_lastAuthOkMs   == 0) ? -1 : (long)((now - _lastAuthOkMs)   / 1000);
        doc["last_auth_fail_age_s"] = (_lastAuthFailMs == 0) ? -1 : (long)((now - _lastAuthFailMs) / 1000);
        sendJsonBuffered(request, doc, 200, true, true);
    });

    // Exact match required — default BackwardCompatible matcher would shadow
    // /api/update/pull and /api/update/pull/status (matched as prefix), routing
    // their POSTs into the multipart upload handler below.
    // Request-scoped OTA state. ESPAsyncWebServer frees a non-null _tempObject
    // when a disconnected request is destroyed, including interrupted uploads.
    enum class OtaHttpRequestState : uint8_t { OWNER, REJECTED, SUCCEEDED, FAILED };
    struct OtaHttpRequestContext { OtaHttpRequestState state; };
    _deps.server->on(AsyncURIMatcher::exact("/api/update"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        OtaHttpRequestContext* context =
            static_cast<OtaHttpRequestContext*>(request->_tempObject);
        request->_tempObject = nullptr;
        OtaHttpRequestState requestState = context
            ? context->state : OtaHttpRequestState::FAILED;
        free(context);
        if (requestState == OtaHttpRequestState::REJECTED) {
            AsyncWebServerResponse *response = request->beginResponse(409, "text/plain", "Runtime operation already in progress");
            response->addHeader("Connection", "close");
            request->send(response);
            return;
        }
        bool success = requestState == OtaHttpRequestState::SUCCEEDED;
        AsyncWebServerResponse *response = request->beginResponse(200, "text/plain", success ? "OK" : "FAIL");
        response->addHeader("Connection", "close");
        request->send(response);
        if (success) {
            DBG("OTA", "Update finished, delaying 500ms for response flush before reboot...");
            delay(500);  // Let HTTP response pass through nginx proxy before reboot
            *_deps.shouldReboot = true;
        }
    }, [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
        // Basic auth only (not Digest) — Digest keeps nonce/body-hash state
        // that AsyncTCP on LAN8720A loses under backpressure, causing the
        // classic 64 KB stall. Basic is stateless.
        //
        // MUST go through checkAuthBasic() here, not a raw request->authenticate()
        // — this upload callback does the real work; the 3-arg completion handler
        // above only runs after the whole image is already flashed, so its own
        // checkAuth() call was never actually gating anything. A raw authenticate()
        // here silently skipped both interfaceGate() (WiFi-interface restriction)
        // and lockoutGate() (brute-force lockout) — this was the one route in the
        // whole file bypassing them, giving an unthrottled password-guess channel
        // against the single shared admin credential. Found by a self-audit,
        // 2026-09-22 (see docs/SELF_AUDIT_v5.7.2.md).
        if (!index) {
            request->_tempObject = nullptr;
            if (!checkAuthBasic(request)) {
                DBG("OTA", "Upload rejected by checkAuthBasic (auth/lockout/interface)");
                // Fix A: close the connection immediately so an unauthenticated
                // client cannot stream the whole multi-MB image before the 401/403/429
                // flushes — that drain is the 180s upload hang seen on an 8 MB test node.
                request->client()->close();
                return;
            }
            OtaHttpRequestContext* context = static_cast<OtaHttpRequestContext*>(
                malloc(sizeof(OtaHttpRequestContext)));
            if (!context) {
                DBG("OTA", "Upload request state allocation failed");
                return;
            }
            context->state = OtaHttpRequestState::FAILED;
            request->_tempObject = context;
            if (!otaRuntimeTryBegin(OTA_OWNER_HTTP, 45000)) {
                context->state = OtaHttpRequestState::REJECTED;
                DBG("OTA", "Rejecting HTTP OTA; operation=%s", runtimeOperationConflictText().c_str());
                if (_deps.systemLog) {
                    _deps.systemLog->warn(String("HTTP OTA rejected; operation=") + runtimeOperationConflictText());
                }
                return;
            }
            context->state = OtaHttpRequestState::OWNER;
            // rc7-fix1c: stale-session cleanup. If a previous OTA dropped
            // mid-stream (no `final=true` callback), Update lib still has
            // _size>0, the prior runtime owner was not released, and radarTask
            // remains suspended. Clean up before starting fresh.
            if (Update.isRunning()) {
                DBG("OTA", "Stale Update session detected — aborting");
                Update.abort();
            }
            // The successful coordinator claim is the sole CSI/MQTT freeze authority.
            uint32_t heapAtStart = heapFreeUsable();
            // csi10w: same treatment for MQTT. PubSubClient's blocking
            // WiFiClient.connect() on a failing reconnect was causing
            // non-deterministic upload stalls (42-90% completion).
            // Reduce runtime load so AsyncTCP receive buffer can keep draining
            // while Update.write() blocks on flash sector writes (~10–20 ms each).
            // eTaskState check — vTaskSuspend on already-suspended task is OK
            // but log it so a stuck radarTask is visible across upload retries.
            // Kooperativní pauza (ne vTaskSuspend): task se zaparkuje mimo mutex.
            if (radarTaskHandle && !radarTaskPause()) {
                DBG("OTA", "radarTask did not park in time (long recovery?) — pause stays requested");
            }
            if (_deps.configSnapshot && _deps.preferences) {
                _deps.configSnapshot->saveSnapshot(_deps.preferences, _deps.fwVersion, "ota_http");
            }
            DBG("OTA", "Update start: %s (%u bytes), heap=%u",
                filename.c_str(), request->contentLength(), heapAtStart);
            size_t updateSize = (request->contentLength() > 0) ? request->contentLength() : UPDATE_SIZE_UNKNOWN;
            if (!Update.begin(updateSize)) {
                String berr = Update.errorString();
                DBG("OTA", "Update.begin failed: %s", berr.c_str());
                if (_deps.systemLog) _deps.systemLog->error("OTA begin: " + berr);
            } else {
                otaRuntimeMarkUpdateBegun();   // ESPOTA odmítnutí nesmí tenhle Update zrušit
            }
        }
        OtaHttpRequestContext* context =
            static_cast<OtaHttpRequestContext*>(request->_tempObject);
        if (!context || context->state != OtaHttpRequestState::OWNER ||
            otaRuntimeOwner() != OTA_OWNER_HTTP) return;
        if (!Update.hasError()) {
            size_t wrote = Update.write(data, len);
            if (wrote != len) {
                String werr = Update.errorString();
                DBG("OTA", "Update.write %u/%u failed: %s",
                    (unsigned)wrote, (unsigned)len, werr.c_str());
                if (_deps.systemLog) {
                    _deps.systemLog->error(String("OTA write @") +
                        String((unsigned)(index + len)) + " B: " + werr);
                }
            }
            otaRuntimeMarkProgress((uint32_t)(index + len));
            esp_task_wdt_reset();
            // rc7-fix1 (2026-05-02): heap-aware yield. Bench reproducer with
            // base 1 ms delay dropped at 70% with min_heap=72 KB and "Empty
            // reply from server" — AsyncTCP pbuf alloc was hitting heap
            // pressure. Keep 1 ms in the common path (preserves throughput),
            // jump to 10 ms when free heap < 80 KB so the AsyncTCP task can
            // drain pbufs and let RAM recover before the next chunk. Higher
            // values (5+ ms unconditional) caused server-side parse stalls.
            uint32_t freeHeap = heapFreeUsable();
            TickType_t yieldMs = (freeHeap < 80000) ? 10 : 1;
            vTaskDelay(pdMS_TO_TICKS(yieldMs));
        }
        if (final) {
            if (!Update.hasError() && Update.end(true)) {
                DBG("OTA", "Update success: %u B — reboot scheduled", (unsigned)(index + len));
                // OTA success bypasses reboot inhibit so the slot swap completes.
                g_otaRebootForce.store(true);
                otaRuntimeEnd(OTA_OWNER_HTTP);
                context->state = OtaHttpRequestState::SUCCEEDED;
                *_deps.shouldReboot = true;
            } else {
                Update.printError(Serial);
                String err = Update.errorString();
                Update.abort();
                otaRuntimeRestoreServices("http_ota_failed", false);
                otaRuntimeEnd(OTA_OWNER_HTTP);
                context->state = OtaHttpRequestState::FAILED;
                // Surface the failure outside the serial console so an operator
                // pushing to a sealed unit notices instead of seeing only the
                // generic 200 response from AsyncWebServer.
                if (_deps.systemLog) {
                    _deps.systemLog->error(String("OTA HTTP failed at ") +
                        String((unsigned)(index + len)) + " B: " + err);
                }
                if (_deps.telegramBot && _deps.telegramBot->isEnabled()) {
                    _deps.telegramBot->sendAlert("OTA upload failed",
                        String("at ") + String((unsigned)(index + len)) + " B: " + err);
                }
            }
        }
    });

    // HTTPS pull uses an operator-provisioned CA. The PEM is write-only through
    // this API; diagnostics and config exports intentionally expose status only.
    registerTlsTrustRoute("/api/ota/trust", "ota_tls_ca", "OTA", true);
    registerTlsTrustRoute("/api/mqtt/trust", "mqtt_tls_ca", "MQTTS");
    registerTlsTrustRoute("/api/telegram/trust", "tg_tls_ca", "Telegram");
    registerTlsTrustRoute("/api/discord/trust", "dc_tls_ca", "Discord webhook");
    registerTlsTrustRoute("/api/webhook/trust", "gen_tls_ca", "Generic webhook");

    // Pull-based OTA — device fetches binary from a URL instead of receiving
    // it over HTTP POST. Bypasses AsyncTCP backpressure (no 64 KB stall).
    //
    // Fixes vs. v4.5.10-dev-pull2:
    // - URL-scheme-aware client: WiFiClient for http://, WiFiClientSecure for
    //   https://. Previous version always used WiFiClientSecure, so plain-HTTP
    //   URLs (e.g. LAN python -m http.server) silently failed TLS handshake.
    // - Task stack raised to 16 KB. HTTPUpdate + HTTPClient + TLS buffers
    //   overflowed the old 8 KB stack on HTTPS pulls.
    // - Persistent status written to NVS at every phase, queryable via
    //   GET /api/update/pull/status — survives reboots and failures.
    // - Radar task suspend DEFERRED until http.begin() succeeds, so early
    //   connect failures don't starve the device of radar data.
    //
    // Request:  POST /api/update/pull
    //   Body (JSON): {"url":"...","auth":"Bearer <token>","md5":"<32 hex>"}
    //   - url: REQUIRED, must resolve to a private LAN host (RFC1918 or .local/.lan)
    //   - auth: optional Authorization header forwarded to the source server
    //   - md5: REQUIRED 32-char hex; Update verifies and rejects mismatch
    // Response: 200 (accepted) | 400 (bad body / non-LAN URL / missing/bad md5) | 409 (in flight)
    static std::atomic<bool> otaPullInFlight{false};

    _deps.server->on("/api/update/pull", HTTP_POST,
    [](AsyncWebServerRequest *request) {
        // Fix A: Basic (not Digest) — Digest's 401->retry round-trip loses the
        // buffered JSON body / its nonce is fragile over LAN8720A backpressure,
        // which produced the "empty reply, phase=idle" pull-OTA failure. Basic
        // is preemptive (sent on first request), so the body survives.
        if (!checkAuthBasic(request)) return;
        if (otaPullInFlight || (_deps.runtimeOperationCoordinator != nullptr &&
            _deps.runtimeOperationCoordinator->status().operation != RuntimeOperation::IDLE)) {
            request->send(409, "text/plain", String("Runtime operation already in progress: ") + runtimeOperationConflictText());
            return;
        }
        if (!request->_tempObject) {
            request->send(400, "text/plain", "Body missing or too large");
            return;
        }

        JsonDocument doc;
        DeserializationError jerr = deserializeJson(doc, (const char*)request->_tempObject);
        if (jerr) {
            request->send(400, "text/plain", String("Invalid JSON: ") + jerr.c_str());
            return;
        }
        const char* url  = doc["url"]  | "";
        const char* auth = doc["auth"] | "";
        const char* md5  = doc["md5"]  | "";
        if (strlen(url) == 0) {
            request->send(400, "text/plain", "Missing 'url' field");
            return;
        }
        if (!isPrivateLanUrl(String(url))) {
            request->send(400, "text/plain",
                "URL host must be a private LAN address (192.168/16, 10/8, 172.16/12) "
                "or *.local/*.lan");
            return;
        }
        const bool isHttps = otaTlsHttpsUrl(url);
        const String otaCa = (_deps.preferences && isHttps)
            ? _deps.preferences->getString("ota_tls_ca", "") : "";
        if (isHttps && !otaTlsPemValid(otaCa.c_str())) {
            request->send(409, "text/plain", "HTTPS trust is not configured; save a CA at /api/ota/trust first");
            return;
        }
        if (!isValidMd5Hex(md5)) {
            request->send(400, "text/plain", "'md5' is required and must be 32 hex characters");
            return;
        }

        struct PullParams { String url; String auth; String md5; String ca; };
        PullParams* p = new(std::nothrow) PullParams{ String(url), String(auth), String(md5), otaCa };
        if (!p) {
            request->send(500, "text/plain", "Out of memory");
            return;
        }

        if (!otaRuntimeTryBegin(OTA_OWNER_PULL, 300000)) {
            delete p;
            request->send(409, "text/plain", String("Runtime operation already in progress: ") + runtimeOperationConflictText());
            return;
        }
        otaPullInFlight = true;
        DBG("OTA-PULL", "Scheduling pull from '%s' (auth=%s)", p->url.c_str(),
            p->auth.length() > 0 ? "yes" : "no");
        if (_deps.systemLog) _deps.systemLog->info(String("OTA pull scheduled: ") + p->url);

        otaPullStatusSet("accepted", "", 0, true);
        if (_deps.preferences) {
            // Persist a redacted copy — p->url itself must stay intact, the
            // fetch below still needs the real credentials.
            char redactedUrl[600];
            p->url.toCharArray(redactedUrl, sizeof(redactedUrl));
            redactSensitiveText(redactedUrl, sizeof(redactedUrl));
            _deps.preferences->putString("ota_url", redactedUrl);
        }
        if (_deps.configSnapshot && _deps.preferences) {
            _deps.configSnapshot->saveSnapshot(_deps.preferences, _deps.fwVersion, "ota_pull");
        }

        request->send(200, "text/plain",
            "Pull accepted. Watch /api/update/pull/status for progress. "
            "Device reboots only on successful image swap.");

        BaseType_t taskOk = xTaskCreatePinnedToCore([](void* arg) {
            PullParams* p = static_cast<PullParams*>(arg);
            auto setPhase = [](const char* phase, const char* msg = "", int err = 0) {
                otaPullStatusSet(phase, msg, err, false);
            };

            // FIX: choose client by URL scheme (previously always WiFiClientSecure,
            // which failed on plain-HTTP URLs with a silent TLS-handshake stall).
            bool isHttps = otaTlsHttpsUrl(p->url.c_str());
            WiFiClient*       plain = nullptr;
            WiFiClientSecure* secure = nullptr;
            WiFiClient*       client = nullptr;
            if (isHttps) {
                secure = new(std::nothrow) WiFiClientSecure();
                if (secure) {
                    secure->setCACert(p->ca.c_str());
                    secure->setTimeout(30000);
                    client = secure;
                }
            } else {
                plain = new(std::nothrow) WiFiClient();
                if (plain) {
                    plain->setTimeout(30000);  // milliseconds, matches WiFiClientSecure
                    client = plain;
                }
            }
            if (!client) {
                DBG("OTA-PULL", "client alloc failed");
                setPhase("failed", "client alloc failed", -1);
                delete p;
                otaRuntimeEnd(OTA_OWNER_PULL);
                otaPullInFlight = false;
                vTaskDelete(NULL);
                return;
            }
            setPhase("connecting");

            HTTPClient http;
            http.setReuse(false);
            http.setTimeout(30000);
            // Do NOT follow redirects. isPrivateLanUrl() only gates the initial
            // URL; auto-following a 30x to an off-LAN host would defeat the
            // whitelist (SSRF) and leak the forwarded Authorization header to
            // the redirect target. Point the URL directly at the firmware.
            http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);

            bool ok = http.begin(*client, p->url);
            if (!ok) {
                DBG("OTA-PULL", "http.begin() failed for URL");
                setPhase("failed", "http.begin() refused URL", -2);
                delete client;
                delete p;
                otaRuntimeEnd(OTA_OWNER_PULL);
                otaPullInFlight = false;
                vTaskDelete(NULL);
                return;
            }
            if (p->auth.length() > 0) http.addHeader("Authorization", p->auth);
            http.addHeader("Accept", "application/octet-stream");
            http.addHeader("User-Agent", "poe2412-ota-pull");

            // Now that we're about to do the heavy flash work, free radar CPU
            // and freeze CSI WiFi/lwIP manipulation for the duration of the pull.
            if (radarTaskHandle) radarTaskPause();
#ifdef USE_CSI
#endif
            setPhase("fetching");
            otaRuntimeMarkProgress(0);

            // Manual streaming flash: the HTTPUpdate variant in this
            // arduino-esp32 build doesn't expose an MD5 setter, so we drive
            // Update directly. setMD5() must be called AFTER begin() (begin()
            // resets the expected hash), so Update.end() validates the digest
            // of all bytes written and fails closed on mismatch — primary
            // integrity defense for pulled binaries.
            bool doReboot = false;
            int httpCode = http.GET();
            if (httpCode == 301 || httpCode == 302 || httpCode == 303 ||
                httpCode == 307 || httpCode == 308) {
                DBG("OTA-PULL", "redirect rejected: HTTP %d", httpCode);
                setPhase("failed", "redirect not allowed; point URL directly at firmware", httpCode);
            } else if (httpCode != HTTP_CODE_OK) {
                DBG("OTA-PULL", "GET failed: HTTP %d", httpCode);
                setPhase("failed", (String("HTTP ") + httpCode).c_str(), httpCode);
            } else {
                int contentLength = http.getSize();
                if (contentLength <= 0) {
                    DBG("OTA-PULL", "Server didn't report size");
                    setPhase("failed", "Missing Content-Length", -3);
                } else if (!Update.begin((size_t)contentLength)) {
                    String err = Update.errorString();
                    DBG("OTA-PULL", "Update.begin failed: %s", err.c_str());
                    setPhase("failed", err.c_str(), Update.getError());
                } else if (!Update.setMD5(p->md5.c_str())) {
                    // setMD5 MUST come after begin(): begin() resets _target_md5
                    // to empty, so setting it before begin() silently disables
                    // the integrity check and any firmware would be accepted.
                    DBG("OTA-PULL", "Update.setMD5 rejected '%s'", p->md5.c_str());
                    Update.abort();
                    setPhase("failed", "setMD5 rejected", -4);
                } else {
                    otaRuntimeMarkUpdateBegun();   // ESPOTA odmítnutí nesmí tenhle Update zrušit
                    // Vlastní čtecí smyčka místo Update.writeStream(): writeStream
                    // na mrtvém socketu točil core 1 (prio 5) bez yieldu, loopTask
                    // nekrmil WDT -> Task WDT reboot. Tady: yield po každém bloku,
                    // idle timeout 15 s, progress pro OTA watchdog, abort při chybě.
                    Stream& stream = http.getStream();
                    constexpr uint32_t kPullIdleMs = 15000;
                    uint8_t buf[1024];
                    size_t written = 0;
                    uint32_t lastDataMs = millis();
                    const char* stopWhy = nullptr;
                    while (written < (size_t)contentLength) {
                        int avail = client->available();
                        if (avail > 0) {
                            size_t want = (size_t)avail;
                            if (want > sizeof(buf)) want = sizeof(buf);
                            if (want > (size_t)contentLength - written) want = (size_t)contentLength - written;
                            size_t got = stream.readBytes(buf, want);
                            if (got == 0) continue;
                            if (Update.write(buf, got) != got) { stopWhy = "flash write failed"; break; }
                            written += got;
                            lastDataMs = millis();
                            otaRuntimeMarkProgress((uint32_t)written);
                            vTaskDelay(1);
                        } else if (!client->connected()) {
                            stopWhy = "connection closed";
                            break;
                        } else if ((uint32_t)(millis() - lastDataMs) > kPullIdleMs) {
                            stopWhy = "stalled (no data 15 s)";
                            break;
                        } else {
                            vTaskDelay(pdMS_TO_TICKS(10));
                        }
                    }
                    if (written != (size_t)contentLength) {
                        String err = stopWhy ? String(stopWhy) : Update.errorString();
                        DBG("OTA-PULL", "stream short: %u/%d (%s)",
                            (unsigned)written, contentLength, err.c_str());
                        setPhase("failed", (err + " @" + String((unsigned)written)).c_str(),
                                 Update.hasError() ? Update.getError() : -7);
                        Update.abort();
                    } else if (!Update.end(true)) {
                        // MD5 mismatch surfaces here as "MD5 Check Failed".
                        String err = Update.errorString();
                        DBG("OTA-PULL", "Update.end failed: %s", err.c_str());
                        setPhase("failed", err.c_str(), Update.getError());
                    } else {
                        DBG("OTA-PULL", "Update OK — rebooting");
                        setPhase("success_rebooting", "Update applied, rebooting", 0);
                        doReboot = true;
                    }
                }
            }
            http.end();
            delete client;
            delete p;

            otaRuntimeRestoreServices(doReboot ? "pull_ota_complete" : "pull_ota_finished", false);
            otaRuntimeEnd(OTA_OWNER_PULL);
            otaPullInFlight = false;

            if (doReboot) {
                g_otaRebootForce.store(true);
                if (_deps.shouldReboot) *_deps.shouldReboot = true;
            }
            vTaskDelete(NULL);
        }, "ota_pull", 16384, p, 5, nullptr, 1);  // 16 KB stack for HTTPS+HTTPUpdate

        if (taskOk != pdPASS) {
            DBG("OTA-PULL", "xTaskCreatePinnedToCore failed");
            if (_deps.systemLog) {
                _deps.systemLog->error("OTA pull task create failed");
            }
            otaPullStatusSet("failed", "task create failed", -5, false);
            otaRuntimeRestoreServices("pull_task_create_failed", false);
            otaRuntimeEnd(OTA_OWNER_PULL);
            otaPullInFlight = false;
            delete p;
        }
    },
    NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (index == 0) {
            if (total > 2048) {
                request->_tempObject = nullptr;
                return;
            }
            request->_tempObject = malloc(total + 1);
            if (!request->_tempObject) return;
            ((char*)request->_tempObject)[total] = 0;
        }
        if (!request->_tempObject) return;
        if (index + len > total) return;
        memcpy((char*)request->_tempObject + index, data, len);
    });

    // Query last OTA pull status. Survives reboots via NVS.
    // Phases: "idle" (never pulled), "accepted", "connecting", "fetching",
    //         "success_rebooting", "no_update", "failed"
    _deps.server->on("/api/update/pull/status", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        Preferences* prefs = _deps.preferences;
        // Stav za běhu bereme ze sdíleného atomického snímku (zapisuje ho
        // ota_pull task); NVS jen po rebootu, dokud se od bootu nic nezapsalo.
        OtaPullStatus::Snapshot snap;
        if (g_otaPullStatus.read(snap) && snap.valid) {
            doc["phase"]    = snap.phase;
            doc["message"]  = snap.msg;
            doc["last_err"] = snap.err;
            doc["ts_s"]     = snap.tsS;
        } else {
            doc["phase"]    = prefs ? prefs->getString("ota_phase", "idle")   : "unknown";
            doc["message"]  = prefs ? prefs->getString("ota_msg",   "")       : "";
            doc["last_err"] = prefs ? prefs->getInt   ("ota_err",   0)        : 0;
            doc["ts_s"]     = prefs ? prefs->getUInt  ("ota_ts",    0)        : 0;
        }
        doc["url"]      = prefs ? prefs->getString("ota_url",   "")       : "";
        doc["in_flight"]= otaPullInFlight || otaRuntimeOwner() == OTA_OWNER_PULL;
        doc["runtime_owner"] = otaRuntimeOwnerName(otaRuntimeOwner());
        doc["runtime_last_bytes"] = otaRuntimeLastBytes();
        sendJsonBuffered(request, doc);
    });

    // Debug log ring buffer — remote access to last 4KB of DBG() output
    _deps.server->on("/api/debug", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        request->send(200, "text/plain", DebugLog::instance().read());
    });
    _deps.server->on("/api/debug", HTTP_DELETE, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        DebugLog::instance().clear();
        request->send(200, "text/plain", "cleared");
    });

    _deps.server->on("/api/ota/status", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        unsigned long now = millis();
        unsigned long until = g_espotaMaintenanceUntilMs.load();
        doc["fw"] = _deps.fwVersion;
        doc["ip"] = ETH.localIP().toString();
        doc["hostname"] = _deps.config ? _deps.config->hostname : "";
        doc["espota_port"] = 3232;
        // ArduinoOTA nejde přehesloat za běhu (knihovna ignoruje setPassword po
        // begin()); po změně admin hesla platí pro ESPOTA staré až do restartu.
        doc["espota_password_restart_pending"] =
            g_otaPasswordSync.restartPending(_deps.config ? _deps.config->auth_pass : "");
        doc["espota_prepare_requested"] = g_espotaPrepareRequested.load();
        doc["espota_maintenance"] = g_espotaMaintenance.load();
        uint8_t owner = otaRuntimeOwner();
        uint32_t lastProgressMs = otaRuntimeLastProgressMs();
        doc["ota_transfer_active"] = otaRuntimeTransferActive();
        doc["ota_owner"] = otaRuntimeOwnerName(owner);
        doc["ota_owner_id"] = owner;
        doc["ota_last_progress_age_s"] = lastProgressMs == 0 ? -1 : (long)((now - lastProgressMs) / 1000);
        doc["ota_last_bytes"] = otaRuntimeLastBytes();
        doc["ota_timeout_ms"] = otaRuntimeTimeoutMs();
        doc["maintenance_until_ms"] = until;
        doc["maintenance_remaining_s"] = (g_espotaMaintenance.load() && until != 0 && (long)(until - now) > 0) ? (uint32_t)((until - now) / 1000UL) : 0;
        doc["heap_free"] = heapFreeUsable();
        doc["heap_largest"] = heapLargestUsable();
        doc["reboot_inhibit"] = g_rebootInhibit.load();
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/ota/espota/prepare", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.runtimeOperationCoordinator != nullptr &&
            _deps.runtimeOperationCoordinator->status().operation != RuntimeOperation::IDLE) {
            request->send(409, "text/plain", String("Runtime operation already in progress: ") + runtimeOperationConflictText());
            return;
        }
        uint32_t seconds = 120;
        if (request->hasParam("seconds")) {
            seconds = request->getParam("seconds")->value().toInt();
        }
        if (seconds < 30) seconds = 30;
        if (seconds > 600) seconds = 600;
        if (!otaRuntimeTryBegin(OTA_OWNER_ESPOTA_PREPARE, (seconds + 5) * 1000UL)) {
            request->send(409, "text/plain", String("Runtime operation already in progress: ") + runtimeOperationConflictText());
            return;
        }
        g_espotaMaintenanceSeconds.store(seconds);
        g_espotaPrepareRequested.store(true);

        JsonDocument doc;
        doc["accepted"] = true;
        doc["seconds"] = seconds;
        doc["ip"] = ETH.localIP().toString();
        doc["espota_port"] = 3232;
        doc["message"] = "ESPOTA maintenance window requested";
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/restart", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (g_rebootInhibit.load()) {
            request->send(503, "text/plain",
                "Reboot inhibit is ON. POST /api/reboot_inhibit {\"enabled\":false} to allow manual restarts.");
            return;
        }
        if (_deps.mqttService) _deps.mqttService->requestMaintenancePublish(true);
        request->send(200, "text/plain", "Rebooting...");
        *_deps.shouldReboot = true;
    });

    // Stability-test inhibit toggle. GET reports current state; POST {"enabled":bool}
    // updates atomic + persists to NVS. Successful OTA flashes always bypass the
    // inhibit (g_otaRebootForce path) so they can swap slots regardless of this.
    _deps.server->on("/api/reboot_inhibit", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["enabled"] = g_rebootInhibit.load();
        doc["ota_force_pending"] = g_otaRebootForce.load();
        String out;
        serializeJson(doc, out);
        request->send(200, "application/json", out);
    });
    _deps.server->on("/api/reboot_inhibit", HTTP_POST,
    [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!request->_tempObject) {
            request->send(400, "text/plain", "Body missing");
            return;
        }
        JsonDocument doc;
        DeserializationError jerr = deserializeJson(doc, (const char*)request->_tempObject);
        if (jerr) {
            request->send(400, "text/plain", String("Invalid JSON: ") + jerr.c_str());
            return;
        }
        if (!doc["enabled"].is<bool>()) {
            request->send(400, "text/plain", "Missing 'enabled' boolean");
            return;
        }
        bool enabled = doc["enabled"].as<bool>();
        g_rebootInhibit.store(enabled);
        if (_deps.preferences) {
            _deps.preferences->putBool("reboot_inhibit", enabled);
        }
        if (_deps.systemLog) {
            _deps.systemLog->info(String("Reboot inhibit set ") + (enabled ? "ON" : "OFF") + " via API");
        }
        JsonDocument resp;
        resp["enabled"] = enabled;
        resp["persisted"] = true;
        String out;
        serializeJson(resp, out);
        request->send(200, "application/json", out);
    },
    NULL,
    [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (index == 0) {
            if (total > 256) return;
            request->_tempObject = malloc(total + 1);
            if (!request->_tempObject) return;
            ((char*)request->_tempObject)[total] = '\0';
        }
        if (!request->_tempObject) return;
        memcpy((char*)request->_tempObject + index, data, len);
    });

    _deps.server->on("/api/radar/restart", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        _deps.radar->restartRadar();
        request->send(200, "text/plain", "Radar restart command sent");
    });

    _deps.server->on("/api/radar/factory_reset", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.radar->factoryReset()) {
            request->send(200, "text/plain", "Radar factory reset OK");
        } else {
            request->send(500, "text/plain", "Radar factory reset failed");
        }
    });

    _deps.server->on("/api/radar/calibrate", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        _deps.radar->startCalibration();
        request->send(200, "text/plain", "Calibration started (60s)");
    });

    _deps.server->on("/api/engineering", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (request->hasParam("enable")) {
            bool en = request->getParam("enable")->value() == "1";
            _deps.radar->setEngineeringMode(en);
            request->send(200, "text/plain", en ? "Engineering mode ON" : "Engineering mode OFF");
        } else {
            request->send(400, "text/plain", "Missing enable param");
        }
    });

    // Per-gate sensitivity endpoint (CR-005)
    _deps.server->on("/api/radar/gate", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;

        if (request->hasParam("gate") && request->hasParam("mov") && request->hasParam("stat")) {
            int gate = request->getParam("gate")->value().toInt();
            int mov = request->getParam("mov")->value().toInt();
            int stat = request->getParam("stat")->value().toInt();

            if (gate >= 0 && gate <= 13 && mov >= 0 && mov <= 100 && stat >= 0 && stat <= 100) {
                // Get current values and modify just one gate
                const uint8_t* currentMov = _deps.radar->getMotionSensitivityArray();
                const uint8_t* currentStat = _deps.radar->getStaticSensitivityArray();

                uint8_t movArr[14], statArr[14];
                memcpy(movArr, currentMov, 14);
                memcpy(statArr, currentStat, 14);

                movArr[gate] = (uint8_t)mov;
                statArr[gate] = (uint8_t)stat;

                bool movOk = _deps.radar->setMotionSensitivity(movArr);
                bool statOk = _deps.radar->setStaticSensitivity(statArr);

                if (movOk && statOk) {
                    request->send(200, "text/plain", "Gate sensitivity updated");
                } else {
                    request->send(500, "text/plain", "Radar command failed");
                }
            } else {
                request->send(400, "text/plain", "Invalid values (gate 0-13, sens 0-100)");
            }
        } else {
            request->send(400, "text/plain", "Missing params: gate, mov, stat");
        }
    });

    // Batch gate sensitivity endpoint — single JSON POST for all 14 gates
    _deps.server->on("/api/radar/gates", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;

        char* bodyData = (char*)request->_tempObject;
        if (!bodyData || strlen(bodyData) == 0) {
            request->send(400, "text/plain", "Empty body");
            return;
        }

        JsonDocument doc;
        DeserializationError err = deserializeJson(doc, bodyData);
        free(bodyData);
        request->_tempObject = nullptr;

        if (err) {
            request->send(400, "text/plain", "Invalid JSON");
            return;
        }

        JsonArray movArr = doc["mov"];
        JsonArray statArr = doc["stat"];

        if (movArr.size() != 14 || statArr.size() != 14) {
            request->send(400, "text/plain", "Need mov[14] and stat[14]");
            return;
        }

        uint8_t mov[14], stat[14];
        for (int i = 0; i < 14; i++) {
            int m = movArr[i].as<int>();
            int s = statArr[i].as<int>();
            if (m < 0 || m > 100 || s < 0 || s > 100) {
                request->send(400, "text/plain", "Values must be 0-100");
                return;
            }
            mov[i] = (uint8_t)m;
            stat[i] = (uint8_t)s;
        }

        bool movOk = _deps.radar->setMotionSensitivity(mov);
        bool statOk = _deps.radar->setStaticSensitivity(stat);

        if (movOk && statOk) {
            request->send(200, "text/plain", "Gates saved");
        } else {
            request->send(500, "text/plain", "Radar command failed");
        }
    }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (!index && !checkAuth(request)) return;

        if (index == 0) {
            if (total > 512) return;
            request->_tempObject = malloc(total + 1);
            if (request->_tempObject) ((char*)request->_tempObject)[0] = '\0';
        }

        char* buf = (char*)request->_tempObject;
        if (buf && index + len <= total) {
            memcpy(buf + index, data, len);
            buf[index + len] = '\0';
        }
    });

    _deps.server->on("/api/version", HTTP_GET, [](AsyncWebServerRequest *request) {
        // No auth for version (GUI needs it for the header before auth)
        // Or keep it simple if GUI already handles auth
        // Body stays the bare version string (web UI + tools/*.sh parse it).
        // Build id: X-FW-Git header, or ?format=json for {"version","git"}.
        // Unauthenticated route: commit only, never the '-dirty' marker
        // (that stays in the authenticated /api/health "fw_git").
        char gitId[24];
        fwBuildId(gitId, sizeof gitId, FW_GIT_SHA, false);
        if (request->hasParam("format") && request->getParam("format")->value() == "json") {
            char body[96];
            snprintf(body, sizeof body, "{\"version\":\"%s\",\"git\":\"%s\"}", _deps.fwVersion, gitId);
            request->send(200, "application/json", body);
            return;
        }
        AsyncWebServerResponse *resp = request->beginResponse(200, "text/plain", _deps.fwVersion);
        resp->addHeader("X-FW-Git", gitId);
        request->send(resp);
    });

    // Query Resolution endpoint (Task #12)
    _deps.server->on("/api/radar/resolution", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        int mode = _deps.radar->getResolution();
        doc["mode"] = mode;
        // Convert to float for display
        float res = 0.75f;
        if (mode == 1) res = 0.50f;
        else if (mode == 2) res = 0.20f;
        doc["resolution"] = res;
        sendJsonBuffered(request, doc);
    });

    // Light Function/Threshold endpoints (Task #11)
    _deps.server->on("/api/radar/light", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["function"] = _deps.radar->getLightFunction();
        doc["threshold"] = _deps.radar->getLightThreshold();
        doc["current_level"] = _deps.radar->getLightLevel();
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/radar/light", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        bool changed = false;

        if (request->hasParam("function")) {
            int func = request->getParam("function")->value().toInt();
            if (func >= 0 && func <= 2) {
                if (_deps.radar->setLightFunction((uint8_t)func)) {
                    _deps.preferences->putUChar("light_func", (uint8_t)func);
                    changed = true;
                }
            }
        }
        if (request->hasParam("threshold")) {
            int thresh = request->getParam("threshold")->value().toInt();
            if (thresh >= 0 && thresh <= 255) {
                if (_deps.radar->setLightThreshold((uint8_t)thresh)) {
                    _deps.preferences->putUChar("light_thresh", (uint8_t)thresh);
                    changed = true;
                }
            }
        }

        if (changed) {
            request->send(200, "text/plain", "Light config saved");
        } else {
            request->send(400, "text/plain", "Invalid or missing params");
        }
    });

    // Presence Timeout (Unmanned Duration) endpoint (Task #13)
    _deps.server->on("/api/radar/timeout", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["duration"] = _deps.radar->getMaxGateDuration();
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/radar/timeout", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        // Accept "duration" from either query string OR form body.
        // GUI posts application/x-www-form-urlencoded; external callers may use
        // either. Without the `true` second arg, body params weren't visible —
        // that's what the post-OTA report flagged as transport failures.
        bool inBody = request->hasParam("duration", true);
        bool inQuery = request->hasParam("duration", false);
        if (!inBody && !inQuery) {
            request->send(400, "text/plain", "Missing duration param (query or form body)");
            return;
        }
        int dur = request->getParam("duration", inBody)->value().toInt();
        if (dur < 0 || dur > 255) {
            request->send(400, "text/plain", "Invalid duration (0-255)");
            return;
        }
        bool ok = _deps.radar->setParamConfig(
            _deps.radar->getMinGate(),
            _deps.radar->getMaxGate(),
            (uint8_t)dur
        );
        if (ok) {
            _deps.preferences->putUChar("radar_dur", (uint8_t)dur);
            request->send(200, "text/plain", "Timeout saved");
        } else {
            request->send(500, "text/plain", "Radar command failed");
        }
    });

    _deps.server->on("/api/radar/bluetooth", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        int state = _deps.radar->readRadarBluetoothState();
        doc["enabled"] = (state == 1);
        doc["configured"] = _deps.config->radar_bluetooth;
        doc["readable"] = (state >= 0);
        char macStr[18] = {0};
        if (_deps.radar->getRadarMacString(macStr)) {
            doc["mac"] = macStr;
        }
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/radar/bluetooth", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!request->hasParam("enable", true)) {
            request->send(400, "text/plain", "Missing 'enable' param");
            return;
        }
        String v = request->getParam("enable", true)->value();
        bool enable = (v == "1" || v == "true");
        _deps.config->radar_bluetooth = enable;
        _deps.configManager->save();
        bool ok = _deps.radar->applyBluetoothState(enable);
        if (ok) {
            request->send(200, "text/plain",
                enable ? "Bluetooth enabled (radar restarted)"
                       : "Bluetooth disabled (radar restarted)");
        } else {
            request->send(500, "text/plain",
                "Config saved but radar apply failed — will retry on next boot");
        }
    });

#ifndef NO_BLUETOOTH
    _deps.server->on("/api/bluetooth/start", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!_deps.bluetooth->isRunning()) {
            _deps.bluetooth->begin(_deps.config->mqtt_id, nullptr); // Passing nullptr for configManager as we use direct Preferences in implementation for now
            _deps.bluetooth->setTimeout(600); // 10 minutes
            request->send(200, "text/plain", "Bluetooth started for 10 minutes");
        } else {
            request->send(200, "text/plain", "Bluetooth already running");
        }
    });
#endif
}

void setupAlarmRoutes() {
    _deps.server->on("/api/alarm/status", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        JsonDocument doc;
        doc["armed"] = _deps.securityMonitor->isArmed();
        doc["state"] = _deps.securityMonitor->getAlarmStateStr();
        doc["current_zone"] = _deps.securityMonitor->getCurrentZoneName();
        doc["entry_delay"] = _deps.securityMonitor->getEntryDelay() / 1000;
        doc["exit_delay"] = _deps.securityMonitor->getExitDelay() / 1000;
        doc["debounce_frames"] = _deps.securityMonitor->getAlarmDebounceFrames();
        doc["disarm_reminder"] = _deps.securityMonitor->isDisarmReminderEnabled();
        if (_deps.securityMonitor->hasLastAlarmEvent()) {
            const AlarmTriggerEvent& evt = _deps.securityMonitor->getLastAlarmEvent();
            JsonObject last = doc["last_event"].to<JsonObject>();
            last["reason"]      = evt.reason;
            last["zone"]        = evt.zone;
            last["distance_cm"] = evt.distance_cm;
            last["energy_mov"]  = evt.energy_mov;
            last["energy_stat"] = evt.energy_stat;
            last["motion_type"] = evt.motion_type;
            last["uptime_s"]    = evt.uptime_s;
            if (evt.iso_time[0] != '\0') last["time"] = evt.iso_time;
            // rc2: forensic fields
            last["trigger_source"]    = evt.trigger_source;
            last["fusion_confidence"] = evt.fusion_confidence;
            last["static_filtered"]   = (bool)evt.static_filtered;
            last["zone_was_none"]     = (bool)evt.zone_was_none;
            last["prev_zone"]         = evt.prev_zone;
            if (evt.ring_count > 0) {
                JsonArray ring = last["pre_trigger"].to<JsonArray>();
                for (uint8_t i = 0; i < evt.ring_count; i++) {
                    JsonObject s = ring.add<JsonObject>();
                    s["age_ms"] = evt.ring[i].age_ms;
                    s["d"]      = evt.ring[i].distance_cm;
                    s["mov"]    = evt.ring[i].move_energy;
                    s["stat"]   = evt.ring[i].static_energy;
                    s["src"]    = evt.ring[i].fusion_source;
                    s["fl"]     = evt.ring[i].flags;
                }
            }
        }
        sendJsonBuffered(request, doc);
    });

    // BA-11: map the real setArmed() outcome to HTTP + report the actual
    // resulting state, so the operator is never told "Armed"/"Disarmed" when a
    // state-lock timeout (BUSY) or a PENDING/TRIGGERED refusal (REJECTED) left
    // the alarm unchanged.
    auto sendArmResult = [](AsyncWebServerRequest *request, SetArmedResult r) {
        const char* st = _deps.securityMonitor->getAlarmStateStr();
        switch (r) {
            case SetArmedResult::APPLIED:
            case SetArmedResult::IDEMPOTENT:
                request->send(200, "text/plain", String("state=") + st);
                break;
            case SetArmedResult::REJECTED:
                request->send(409, "text/plain", String("Cannot change arm state while ") + st);
                break;
            case SetArmedResult::BUSY:
                request->send(503, "text/plain", "Alarm state lock busy, retry");
                break;
        }
    };

    _deps.server->on("/api/alarm/arm", HTTP_POST, [sendArmResult](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        bool immediate = request->hasParam("immediate") && request->getParam("immediate")->value() == "1";
        sendArmResult(request, _deps.securityMonitor->setArmed(true, immediate));
    });

    _deps.server->on("/api/alarm/disarm", HTTP_POST, [sendArmResult](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        sendArmResult(request, _deps.securityMonitor->setArmed(false));
    });

    _deps.server->on("/api/alarm/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        // BA-01: reject junk/negative/oversize before the *1000 conversion. A
        // negative `entry_delay` fed through String::toInt() and stored in an
        // unsigned long wrapped to ~4.29e9 ms (~49.7 days), pinning the alarm in
        // PENDING/ARMING that whole time — a silent detection blackout (inv #5).
        // Digits-only + explicit range makes the input layer strict.
        auto parseBounded = [](const String& s, long maxVal, long& out) -> bool {
            return configParseBoundedUInt(s.c_str(), maxVal, out);
        };
        if (request->hasParam("entry_delay")) {
            long sec;
            if (!parseBounded(request->getParam("entry_delay")->value(), 3600, sec)) {
                request->send(400, "text/plain", "entry_delay must be 0-3600 seconds");
                return;
            }
            unsigned long val = (unsigned long)sec * 1000UL;
            _deps.securityMonitor->setEntryDelay(val);
            _deps.preferences->putULong("sec_entry_dl", val);
        }
        if (request->hasParam("exit_delay")) {
            long sec;
            if (!parseBounded(request->getParam("exit_delay")->value(), 3600, sec)) {
                request->send(400, "text/plain", "exit_delay must be 0-3600 seconds");
                return;
            }
            unsigned long val = (unsigned long)sec * 1000UL;
            _deps.securityMonitor->setExitDelay(val);
            _deps.preferences->putULong("sec_exit_dl", val);
        }
        if (request->hasParam("disarm_reminder")) {
            bool en = request->getParam("disarm_reminder")->value() == "1";
            _deps.securityMonitor->setDisarmReminderEnabled(en);
            _deps.preferences->putBool("sec_dis_rem", en);
        }
        if (request->hasParam("debounce_frames")) {
            long frames;
            if (!parseBounded(request->getParam("debounce_frames")->value(), 60, frames)) {
                request->send(400, "text/plain", "debounce_frames must be 0-60");
                return;
            }
            _deps.securityMonitor->setAlarmDebounceFrames((uint8_t)frames);
            _deps.preferences->putUChar("sec_debounce", (uint8_t)frames);
        }
        request->send(200, "text/plain", "Alarm config saved");
    });
}

} // namespace WebRoutes
#endif // LITE_BUILD
