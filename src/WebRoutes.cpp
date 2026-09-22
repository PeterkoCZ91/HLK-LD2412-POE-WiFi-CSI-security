#ifndef LITE_BUILD
#include "WebRoutes.h"
#include "services/HeapActivity.h"
#include <esp_task_wdt.h>
#include <vector>
#include "ConfigManager.h"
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
#include "services/PrivateLanUrlPolicy.h"
#include "services/AuthLockout.h"
#include "services/metrics_text.h"
#include "services/SensitiveDataRedaction.h"
#ifdef USE_CSI
#include "services/CSIService.h"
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

static constexpr uint8_t OTA_OWNER_NONE = 0;
static constexpr uint8_t OTA_OWNER_HTTP = 1;
static constexpr uint8_t OTA_OWNER_PULL = 2;
static constexpr uint8_t OTA_OWNER_ESPOTA_PREPARE = 3;
static constexpr uint8_t OTA_OWNER_ESPOTA = 4;

namespace WebRoutes {

// Coredump partition je v obou custom tabulkách (16MB @0xFF0000, 8MB
// @0x7F0000); arduino core zapisuje panic do flashe (ELF) sám — tady se
// jen vyčítá. Deklarace tady kvůli použití v /api/health handleru.
static bool coredumpPresent(size_t* size = nullptr);

// Serialize doc once into an exactly-measured nothrow heap buffer and send
// it with a known Content-Length. AsyncResponseStream grows a contiguous
// cbuf while being written; on a fragmented heap the operator new inside
// cbuf::resize throws bad_alloc and aborts the async_tcp task — root cause
// of the 2026-07-16 panic on a 2.5-day uptime (/api/csi/events, ~11.5 KB).
// A single upfront allocation fails gracefully with 503 instead.
static void sendJsonBuffered(AsyncWebServerRequest* request, const JsonDocument& doc,
                             uint16_t statusCode = 200, bool closeConnection = false,
                             bool noStore = false) {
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
static Dependencies _deps;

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

// TLS trust anchors are deliberately write-only: operators can check whether a
// usable CA is present, but neither diagnostics nor configuration exports can
// disclose the PEM.
static void registerTlsTrustRoute(const char* route, const char* preferenceKey,
                                  const char* serviceName) {
    _deps.server->on(route, HTTP_GET, [preferenceKey](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        const String ca = _deps.preferences ? _deps.preferences->getString(preferenceKey, "") : "";
        JsonDocument doc;
        doc["configured"] = otaTlsPemValid(ca.c_str());
        doc["ca_configured"] = ca.length() > 0;
        sendJsonBuffered(request, doc);
    });
    _deps.server->on(route, HTTP_POST, [preferenceKey, serviceName](AsyncWebServerRequest *request) {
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
                request->send(500, "text/plain", "Could not clear TLS CA"); return;
            }
            request->send(200, "text/plain", String(serviceName) + " TLS trust cleared"); return;
        }
        const char* ca = doc["ca_pem"] | "";
        if (!otaTlsPemValid(ca)) {
            request->send(400, "text/plain", "'ca_pem' must be one PEM certificate (max 3072 bytes)"); return;
        }
        if (_deps.preferences->putString(preferenceKey, ca) != strlen(ca) ||
            !_deps.preferences->getString(preferenceKey, "").equals(ca)) {
            request->send(500, "text/plain", "Could not persist TLS CA"); return;
        }
        request->send(200, "text/plain", String(serviceName) + " TLS CA saved; reboot required");
    }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (index == 0) {
            if (total > OTA_TLS_CA_MAX_LEN + 128) { request->_tempObject = nullptr; return; }
            request->_tempObject = malloc(total + 1);
            if (request->_tempObject) static_cast<char*>(request->_tempObject)[total] = '\0';
        }
        if (request->_tempObject && index + len <= total)
            memcpy(static_cast<char*>(request->_tempObject) + index, data, len);
    });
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
            AsyncWebServerResponse *response = request->beginResponse(200, "text/html", (const uint8_t*)index_html, strlen(index_html));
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

template <typename T>
static bool configImportIntegerField(JsonObjectConst obj, const char* key,
                                     T minValue, T maxValue,
                                     const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<T>()) { badField = key; return false; }
    const T parsed = value.as<T>();
    if (parsed < minValue || parsed > maxValue) { badField = key; return false; }
    return true;
}

static bool configImportBoolField(JsonObjectConst obj, const char* key,
                                  const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<bool>()) { badField = key; return false; }
    return true;
}

static bool configImportFloatField(JsonObjectConst obj, const char* key,
                                   float minValue, float maxValue,
                                   const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<float>()) { badField = key; return false; }
    const float parsed = value.as<float>();
    if (!isfinite(parsed) || parsed < minValue || parsed > maxValue) {
        badField = key;
        return false;
    }
    return true;
}

static bool configImportTextField(JsonObjectConst obj, const char* key,
                                  size_t minLen, size_t maxLen, bool allowRedacted,
                                  const char*& badField, size_t& fieldCount) {
    JsonVariantConst value = obj[key];
    if (value.isNull()) return true;
    fieldCount++;
    if (!value.is<const char*>()) { badField = key; return false; }
    const char* text = value.as<const char*>();
    if (allowRedacted && configImportValueIsRedacted(text)) return true;
    if (!configImportTextFits(text, minLen, maxLen)) { badField = key; return false; }
    return true;
}

static bool validateConfigImport(const JsonDocument& doc, const char*& badField) {
    if (!doc.is<JsonObjectConst>()) { badField = "root"; return false; }
    JsonObjectConst obj = doc.as<JsonObjectConst>();
    size_t fields = 0;

    if (!configImportTextField(obj, "mqtt_server", 0, 59, false, badField, fields) ||
        !configImportTextField(obj, "mqtt_port", 1, 5, false, badField, fields) ||
        !configImportTextField(obj, "mqtt_user", 0, 39, true, badField, fields) ||
        !configImportTextField(obj, "mqtt_pass", 0, 39, true, badField, fields) ||
        !configImportTextField(obj, "mqtt_id", 1, 39, false, badField, fields) ||
        !configImportTextField(obj, "hostname", 1, 32, false, badField, fields) ||
        !configImportTextField(obj, "auth_user", 4, 19, true, badField, fields) ||
        !configImportTextField(obj, "auth_pass", 4, 19, true, badField, fields) ||
        !configImportTextField(obj, "tg_token", 0, 127, true, badField, fields) ||
        !configImportTextField(obj, "tg_chat", 0, 31, true, badField, fields) ||
        !configImportTextField(obj, "static_ip", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "static_mask", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "static_gw", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "static_dns", 0, 15, false, badField, fields) ||
        !configImportTextField(obj, "sched_arm", 0, 5, false, badField, fields) ||
        !configImportTextField(obj, "sched_disarm", 0, 5, false, badField, fields) ||
        !configImportTextField(obj, "csi_ssid", 0, 32, false, badField, fields) ||
        !configImportTextField(obj, "csi_pass", 0, 64, true, badField, fields) ||
        !configImportTextField(obj, "dc_webhook", 0, 255, true, badField, fields) ||
        !configImportTextField(obj, "gen_webhook", 0, 255, true, badField, fields) ||
        !configImportTextField(obj, "zones", 0, 999, false, badField, fields)) return false;

    JsonVariantConst mqttPort = obj["mqtt_port"];
    if (!mqttPort.isNull() && !configImportPortValid(mqttPort.as<const char*>())) {
        badField = "mqtt_port"; return false;
    }
    const char* ipKeys[] = {"static_ip", "static_mask", "static_gw", "static_dns"};
    for (const char* key : ipKeys) {
        JsonVariantConst value = obj[key];
        if (!value.isNull() && !configImportIpv4OrEmptyValid(value.as<const char*>())) {
            badField = key; return false;
        }
    }
    const char* scheduleKeys[] = {"sched_arm", "sched_disarm"};
    for (const char* key : scheduleKeys) {
        JsonVariantConst value = obj[key];
        if (!value.isNull() && !configImportScheduleValid(value.as<const char*>())) {
            badField = key; return false;
        }
    }
    const char* webhookKeys[] = {"dc_webhook", "gen_webhook"};
    for (const char* key : webhookKeys) {
        JsonVariantConst value = obj[key];
        if (!value.isNull() && !configImportValueIsRedacted(value.as<const char*>()) &&
            !configImportWebhookValid(value.as<const char*>())) {
            badField = key; return false;
        }
    }

    if (!configImportBoolField(obj, "mqtt_en", badField, fields) ||
        !configImportBoolField(obj, "led_en", badField, fields) ||
        !configImportBoolField(obj, "radar_bt", badField, fields) ||
        !configImportBoolField(obj, "tg_enabled", badField, fields) ||
        !configImportBoolField(obj, "sec_am_en", badField, fields) ||
        !configImportBoolField(obj, "sec_loit_en", badField, fields) ||
        !configImportBoolField(obj, "sec_dis_rem", badField, fields) ||
        !configImportBoolField(obj, "csi_en", badField, fields) ||
        !configImportBoolField(obj, "fus_en", badField, fields) ||
        !configImportBoolField(obj, "csi_ticmp", badField, fields) ||
        !configImportBoolField(obj, "csi_ml_en", badField, fields)) return false;

    if (!configImportIntegerField<uint32_t>(obj, "radar_min", 0, 13, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "radar_max", 1, 13, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "led_start", 0, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "hold_time", 1, 300000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "chip_temp_interval", 0, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "auto_arm_min", 0, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_antimask", 0, 0x7FFFFFFFu, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_loiter", 0, 0x7FFFFFFFu, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_hb", 0, 0x7FFFFFFFu, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_pet", 0, 100, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_entry_dl", 0, 3600000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "sec_exit_dl", 0, 3600000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_win", 10, 200, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_pubms", 100, 60000, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_tport", 1, 65535, badField, fields) ||
        !configImportIntegerField<uint32_t>(obj, "csi_tpps", 10, 500, badField, fields)) return false;

    if (!configImportIntegerField<int32_t>(obj, "tz_offset", -50400, 50400, badField, fields) ||
        !configImportIntegerField<int32_t>(obj, "dst_offset", -7200, 7200, badField, fields) ||
        !configImportFloatField(obj, "radar_res", 0.20f, 0.75f, badField, fields) ||
        !configImportFloatField(obj, "csi_thr", 0.001f, 100.0f, badField, fields) ||
        !configImportFloatField(obj, "csi_hyst", 0.10f, 0.99f, badField, fields) ||
        !configImportFloatField(obj, "csi_ml_thr", 0.05f, 0.95f, badField, fields) ||
        !configImportFloatField(obj, "csi_adapt_pct", 0.50f, 0.999f, badField, fields)) return false;

    JsonVariantConst radarRes = obj["radar_res"];
    if (!radarRes.isNull() && !configImportRadarResolutionValid(radarRes.as<float>())) {
        badField = "radar_res"; return false;
    }
    const uint32_t minGate = obj["radar_min"].isNull()
        ? _deps.preferences->getUInt("radar_min", 0) : obj["radar_min"].as<uint32_t>();
    const uint32_t maxGate = obj["radar_max"].isNull()
        ? _deps.preferences->getUInt("radar_max", 13) : obj["radar_max"].as<uint32_t>();
    if (minGate > maxGate) { badField = "radar_min/radar_max"; return false; }

    JsonVariantConst zones = obj["zones"];
    if (!zones.isNull()) {
        JsonDocument zonesDoc;
        if (deserializeJson(zonesDoc, zones.as<const char*>()) || !zonesDoc.is<JsonArray>()) {
            badField = "zones"; return false;
        }
    }
    if (fields == 0) { badField = "root"; return false; }
    return true;
}

// #5 (BA-12): key-by-key NVS import with all-or-nothing rollback. Each key this
// import actually changes is journalled with its prior state BEFORE the write
// (the read is side-effect-free, so the success path stays byte-identical to the
// old writer). On any mid-sequence write/verify failure the caller invokes
// rollback(), which restores every journalled key in reverse order — removing
// keys that did not exist before the import. This kills the durable half-state
// that could otherwise persist e.g. auth_pass without auth_user and lock the
// device out on the next reboot. Best-effort: a restore write can itself fail
// under a genuinely full NVS (rollback() returns the failure count and the
// caller logs an error); full atomicity would need a versioned CRC blob +
// verify-then-switch, deferred as a larger rework.
class ConfigImportWriter {
public:
    // reserve: the import writes ~45 keys; grabbing the journal storage up
    // front keeps push_back from reallocating mid-import — with -fno-exceptions
    // a low-heap realloc aborts (panic reboot) AFTER keys were written but
    // BEFORE rollback() could run, recreating the half-state this class kills.
    explicit ConfigImportWriter(Preferences* prefs) : _prefs(prefs) { _journal.reserve(64); }

    bool putString(const char* key, const String& value) {
        if (!ready(key)) return false;
        const String before = _prefs->getString(key, "\x01");
        if (before == value) return true;
        journalString(key);
        const size_t written = _prefs->putString(key, value);
        if ((value.length() > 0 && written != value.length()) ||
            _prefs->getString(key, "\x01") != value) return fail(key);
        return true;
    }
    bool putBool(const char* key, bool value) {
        if (!ready(key)) return false;
        journalBool(key);
        const size_t written = _prefs->putBool(key, value);
        return putScalar(key, written, sizeof(uint8_t), _prefs->getBool(key, !value) == value);
    }
    bool putUShort(const char* key, uint16_t value) {
        if (!ready(key)) return false;
        journalUShort(key);
        const size_t written = _prefs->putUShort(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getUShort(key, static_cast<uint16_t>(value ^ 0xFFFFu)) == value);
    }
    bool putUInt(const char* key, uint32_t value) {
        if (!ready(key)) return false;
        journalUInt(key);
        const size_t written = _prefs->putUInt(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getUInt(key, value ^ 0xFFFFFFFFu) == value);
    }
    bool putULong(const char* key, uint32_t value) {
        if (!ready(key)) return false;
        journalULong(key);
        const size_t written = _prefs->putULong(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getULong(key, value ^ 0xFFFFFFFFu) == value);
    }
    bool putInt(const char* key, int32_t value) {
        if (!ready(key)) return false;
        journalInt(key);
        const size_t written = _prefs->putInt(key, value);
        return putScalar(key, written, sizeof(value),
                         _prefs->getInt(key, value ^ INT32_MIN) == value);
    }
    bool putFloat(const char* key, float value) {
        if (!ready(key)) return false;
        journalFloat(key);
        const size_t written = _prefs->putFloat(key, value);
        return putScalar(key, written, sizeof(value), _prefs->getFloat(key, NAN) == value);
    }
    const char* failedKey() const { return _failedKey; }

    // Restore every key changed by this import to its pre-import state. Reverse
    // order so a key touched twice ends on its oldest value. Best-effort:
    // returns the number of keys whose restore itself failed (0 = clean
    // rollback) so the caller can log an error instead of a false success —
    // under a genuinely full NVS the restore writes can fail too and the
    // half-state this class exists to prevent would otherwise persist silently.
    size_t rollback() {
        if (_prefs == nullptr) return 0;
        size_t failed = 0;
        for (auto it = _journal.rbegin(); it != _journal.rend(); ++it) {
            const Rec& r = *it;
            if (!r.existed) {
                // Journalled before the forward put — the key may not exist if
                // that put itself failed, which is the desired end state.
                if (_prefs->isKey(r.key) && !_prefs->remove(r.key)) failed++;
                continue;
            }
            bool ok = false;
            switch (r.type) {
                // putString returns 0 both on error and for a stored empty
                // string — isKey disambiguates the empty-string success.
                case TStr:   ok = _prefs->putString(r.key, r.s) == r.s.length()
                                  && _prefs->isKey(r.key);                        break;
                case TBool:  ok = _prefs->putBool(r.key, r.v.b) == sizeof(uint8_t); break;
                case TU16:   ok = _prefs->putUShort(r.key, r.v.u16) == sizeof(uint16_t); break;
                case TUInt:  ok = _prefs->putUInt(r.key, r.v.u32) == sizeof(uint32_t);  break;
                case TULong: ok = _prefs->putULong(r.key, r.v.u32) == sizeof(uint32_t); break;
                case TInt:   ok = _prefs->putInt(r.key, r.v.i32) == sizeof(int32_t);    break;
                case TFloat: ok = _prefs->putFloat(r.key, r.v.f) == sizeof(float);      break;
            }
            if (!ok) failed++;
        }
        _journal.clear();
        return failed;
    }

private:
    enum RecType : uint8_t { TStr, TBool, TU16, TUInt, TULong, TInt, TFloat };
    struct Rec {
        const char* key;
        RecType type;
        bool existed;
        String s;                                        // prior value when type==TStr
        union { bool b; uint16_t u16; uint32_t u32; int32_t i32; float f; } v;
    };

    bool ready(const char* key) {
        if (_failedKey != nullptr) return false;
        if (_prefs == nullptr) return fail(key);
        return true;
    }
    bool putScalar(const char* key, size_t written, size_t expected, bool readBackOk) {
        if (_failedKey != nullptr) return false;
        if (written != expected || !readBackOk) return fail(key);
        return true;
    }
    bool fail(const char* key) { _failedKey = key; return false; }

    // Snapshot the key's prior state before it is overwritten. Reads only.
    void journalString(const char* key) {
        Rec r; r.key = key; r.type = TStr; r.existed = _prefs->isKey(key);
        if (r.existed) r.s = _prefs->getString(key, "");
        _journal.push_back(std::move(r));
    }
    void journalBool(const char* key) {
        Rec r; r.key = key; r.type = TBool; r.existed = _prefs->isKey(key);
        r.v.b = r.existed ? _prefs->getBool(key, false) : false;
        _journal.push_back(std::move(r));
    }
    void journalUShort(const char* key) {
        Rec r; r.key = key; r.type = TU16; r.existed = _prefs->isKey(key);
        r.v.u16 = r.existed ? _prefs->getUShort(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalUInt(const char* key) {
        Rec r; r.key = key; r.type = TUInt; r.existed = _prefs->isKey(key);
        r.v.u32 = r.existed ? _prefs->getUInt(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalULong(const char* key) {
        Rec r; r.key = key; r.type = TULong; r.existed = _prefs->isKey(key);
        r.v.u32 = r.existed ? _prefs->getULong(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalInt(const char* key) {
        Rec r; r.key = key; r.type = TInt; r.existed = _prefs->isKey(key);
        r.v.i32 = r.existed ? _prefs->getInt(key, 0) : 0;
        _journal.push_back(std::move(r));
    }
    void journalFloat(const char* key) {
        Rec r; r.key = key; r.type = TFloat; r.existed = _prefs->isKey(key);
        r.v.f = r.existed ? _prefs->getFloat(key, 0.0f) : 0.0f;
        _journal.push_back(std::move(r));
    }

    Preferences* _prefs;
    const char* _failedKey = nullptr;
    std::vector<Rec> _journal;
};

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
            if (hn.length() > 0 && hn.length() < 32) {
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
            if (user.length() >= 4 && pass.length() >= 4) {
                strncpy(_deps.config->auth_user, user.c_str(), sizeof(_deps.config->auth_user)-1);
                strncpy(_deps.config->auth_pass, pass.c_str(), sizeof(_deps.config->auth_pass)-1);
                _deps.preferences->putString("auth_user", user);
                _deps.preferences->putString("auth_pass", pass);
                request->send(200, "text/plain", "Credentials changed, rebooting...");
                *_deps.shouldReboot = true;
            } else {
                request->send(400, "text/plain", "Too short (min 4 chars)");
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
        JsonDocument validateDoc;
        DeserializationError jerr = deserializeJson(validateDoc, bodyData);
        if (jerr) {
            free(slab);
            request->_tempObject = nullptr;
            request->send(400, "text/plain", String("Invalid JSON: ") + jerr.c_str());
            return;
        }
        if (_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            *_deps.pendingZonesJson = String(bodyData);
            *_deps.pendingZonesUpdate = true;
            xSemaphoreGive(*_deps.zonesMutex);
        }
        free(slab);
        request->_tempObject = nullptr;
        request->send(200, "text/plain", "Zones received");
    }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (!index && !checkAuth(request)) return;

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
    });

    // --- Config Export/Import ---
    _deps.server->on("/api/config/export", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["mqtt_server"] = String(_deps.config->mqtt_server);
        doc["mqtt_port"] = String(_deps.config->mqtt_port);
        doc["mqtt_user"] = strlen(_deps.config->mqtt_user) > 0 ? "***" : "";
        doc["mqtt_pass"] = strlen(_deps.config->mqtt_pass) > 0 ? "***" : "";
        doc["mqtt_id"] = String(_deps.config->mqtt_id);
        doc["mqtt_en"] = _deps.config->mqtt_enabled;
        doc["hostname"] = String(_deps.config->hostname);
        doc["auth_user"] = "***";
        doc["auth_pass"] = "***";
        doc["radar_res"] = _deps.config->radar_resolution;
        doc["radar_min"] = _deps.radar->getMinGate();
        doc["radar_max"] = _deps.radar->getMaxGate();
        doc["led_en"] = _deps.config->led_enabled;
        doc["led_start"] = _deps.config->startup_led_sec;
        doc["hold_time"] = _deps.radar->getHoldTime();
        doc["pet_immunity"] = _deps.radar->getMinMoveEnergy();
        doc["chip_temp_interval"] = _deps.config->chip_temp_interval;
        doc["radar_bt"] = _deps.config->radar_bluetooth;

        // Telegram (token redacted)
        doc["tg_enabled"] = _deps.telegramBot ? _deps.telegramBot->isEnabled() : false;
        doc["tg_token"] = (_deps.telegramBot && strlen(_deps.telegramBot->getToken()) > 0) ? "***" : "";
        doc["tg_chat"] = (_deps.telegramBot && strlen(_deps.telegramBot->getChatId()) > 0)
            ? "***" : "";

        // Webhooks (URL redacted — obsahuje credential path)
        doc["dc_webhook"] = strlen(_deps.notificationService->getConfig().discord_webhook) > 0 ? "***" : "";
        doc["gen_webhook"] = strlen(_deps.notificationService->getConfig().generic_webhook) > 0 ? "***" : "";

        // Timezone
        doc["tz_offset"] = _deps.config->tz_offset;
        doc["dst_offset"] = _deps.config->dst_offset;

        // Static network (empty => DHCP)
        doc["static_ip"] = String(_deps.config->static_ip);
        doc["static_mask"] = String(_deps.config->static_mask);
        doc["static_gw"] = String(_deps.config->static_gw);
        doc["static_dns"] = String(_deps.config->static_dns);

        // Schedule
        doc["sched_arm"] = String(_deps.config->sched_arm_time);
        doc["sched_disarm"] = String(_deps.config->sched_disarm_time);
        doc["auto_arm_min"] = _deps.config->auto_arm_minutes;

        // Security (read back from NVS — reflects persisted state)
        doc["sec_antimask"] = _deps.preferences->getULong("sec_antimask", 0);
        doc["sec_am_en"] = _deps.preferences->getBool("sec_am_en", false);
        doc["sec_loiter"] = _deps.preferences->getULong("sec_loiter", 0);
        doc["sec_loit_en"] = _deps.preferences->getBool("sec_loit_en", true);
        doc["sec_hb"] = _deps.preferences->getULong("sec_hb", 0);
        doc["sec_pet"] = _deps.preferences->getUInt("sec_pet", 0);
        doc["sec_entry_dl"] = _deps.preferences->getULong("sec_entry_dl", 0);
        doc["sec_exit_dl"] = _deps.preferences->getULong("sec_exit_dl", 0);
        doc["sec_dis_rem"] = _deps.preferences->getBool("sec_dis_rem", false);

        // CSI runtime config
        doc["csi_en"] = _deps.config->csi_enabled;
        doc["csi_thr"] = _deps.config->csi_threshold;
        doc["csi_hyst"] = _deps.config->csi_hysteresis;
        doc["csi_win"] = _deps.config->csi_window;
        doc["csi_pubms"] = _deps.config->csi_publish_ms;
        doc["csi_ssid"] = String(_deps.config->csi_ssid);
        doc["csi_pass"] = strlen(_deps.config->csi_pass) > 0 ? "***" : "";
        doc["fus_en"] = _deps.config->fusion_enabled;
        // CSI traffic gen + ML (NVS-only, no struct mirror)
        doc["csi_tport"] = _deps.preferences->getUShort("csi_tport", 7);
        doc["csi_ticmp"] = _deps.preferences->getBool("csi_ticmp", true);
        doc["csi_tpps"] = _deps.preferences->getUInt("csi_tpps", 100);
        doc["csi_ml_en"] = _deps.preferences->getBool("csi_ml_en", true);
        doc["csi_ml_thr"] = _deps.preferences->getFloat("csi_ml_thr", 0.50f);
        doc["csi_adapt_pct"] = _deps.preferences->getFloat("csi_adapt_pct", 0.95f);

        if (_deps.zonesMutex && xSemaphoreTake(*_deps.zonesMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            doc["zones"] = *_deps.zonesJson;
            xSemaphoreGive(*_deps.zonesMutex);
        }

        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/config/import", HTTP_POST, [](AsyncWebServerRequest *request) {
        // Fix A: Basic (not Digest) — see /api/update/pull rationale. Digest's
        // 401->retry drops the buffered import JSON over LAN8720A backpressure
        // ("empty reply"). Basic is preemptive so the body survives.
        if (!checkAuthBasic(request)) return;

        // Layout written by the upload callback: byte[0] = status flag
        //   (0 = ok, 1 = oversize), byte[1..] = null-terminated JSON when ok.
        // Pre-fix the upload callback dropped oversize bodies silently and
        // the device still answered 200 + reboot — now we surface 413/400.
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
        char* importData = (char*)(slab + 1);
        if (importData) {
            if (strlen(importData) > 0) {
                JsonDocument doc;
                DeserializationError err = deserializeJson(doc, importData);
                if (err) {
                    free(slab);
                    request->_tempObject = nullptr;
                    request->send(400, "text/plain", String("Invalid JSON: ") + err.c_str());
                    return;
                }

                const char* badField = nullptr;
                if (!validateConfigImport(doc, badField)) {
                    free(slab);
                    request->_tempObject = nullptr;
                    request->send(400, "text/plain", String("Invalid config field: ") + badField);
                    return;
                }

                ConfigImportWriter writer(_deps.preferences);
                bool ok = true;
                auto writeString = [&](const char* jsonKey, const char* nvsKey, bool redacted = false) {
                    if (!ok || doc[jsonKey].isNull()) return;
                    String value = doc[jsonKey].as<String>();
                    if (redacted && configImportValueIsRedacted(value.c_str())) return;
                    ok = writer.putString(nvsKey, value);
                };
                auto writeBool = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putBool(nvsKey, doc[jsonKey].as<bool>());
                };
                auto writeUShort = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putUShort(nvsKey, doc[jsonKey].as<uint16_t>());
                };
                auto writeUInt = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putUInt(nvsKey, doc[jsonKey].as<uint32_t>());
                };
                auto writeULong = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putULong(nvsKey, doc[jsonKey].as<uint32_t>());
                };
                auto writeInt = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putInt(nvsKey, doc[jsonKey].as<int32_t>());
                };
                auto writeFloat = [&](const char* jsonKey, const char* nvsKey) {
                    if (ok && !doc[jsonKey].isNull()) ok = writer.putFloat(nvsKey, doc[jsonKey].as<float>());
                };

                // Non-connectivity settings first. If NVS fills, the currently
                // working network and credentials remain unchanged.
                writeFloat("radar_res", "radar_res");
                writeUInt("radar_min", "radar_min");
                writeUInt("radar_max", "radar_max");
                writeBool("led_en", "led_en");
                writeUInt("led_start", "led_start");
                writeULong("hold_time", "hold_time");
                writeUShort("chip_temp_interval", "temp_intv");
                writeBool("radar_bt", "radar_bt");
                writeBool("tg_enabled", "tg_direct_en");
                writeString("tg_token", "tg_token", true);
                writeString("tg_chat", "tg_chat", true);
                writeString("dc_webhook", "dc_webhook", true);
                writeString("gen_webhook", "gen_webhook", true);
                writeInt("tz_offset", "tz_offset");
                writeInt("dst_offset", "dst_offset");
                writeString("sched_arm", "sched_arm");
                writeString("sched_disarm", "sched_disarm");
                writeUShort("auto_arm_min", "auto_arm_min");
                writeULong("sec_antimask", "sec_antimask");
                writeBool("sec_am_en", "sec_am_en");
                writeULong("sec_loiter", "sec_loiter");
                writeBool("sec_loit_en", "sec_loit_en");
                writeULong("sec_hb", "sec_hb");
                writeUInt("sec_pet", "sec_pet");
                writeULong("sec_entry_dl", "sec_entry_dl");
                writeULong("sec_exit_dl", "sec_exit_dl");
                writeBool("sec_dis_rem", "sec_dis_rem");
                writeBool("csi_en", "csi_en");
                writeFloat("csi_thr", "csi_thr");
                writeFloat("csi_hyst", "csi_hyst");
                writeUShort("csi_win", "csi_win");
                writeUShort("csi_pubms", "csi_pubms");
                writeString("csi_ssid", "csi_ssid");
                writeString("csi_pass", "csi_pass", true);
                writeBool("fus_en", "fus_en");
                writeUShort("csi_tport", "csi_tport");
                writeBool("csi_ticmp", "csi_ticmp");
                writeUInt("csi_tpps", "csi_tpps");
                writeBool("csi_ml_en", "csi_ml_en");
                writeFloat("csi_ml_thr", "csi_ml_thr");
                writeFloat("csi_adapt_pct", "csi_adapt_pct");
                writeString("zones", "zones_json");

                // Connectivity and access-control settings last. Write the
                // static-IP activation key and username last within their groups.
                writeBool("mqtt_en", "mqtt_en");
                writeString("mqtt_server", "mqtt_server");
                writeString("mqtt_port", "mqtt_port");
                writeString("mqtt_user", "mqtt_user", true);
                writeString("mqtt_pass", "mqtt_pass", true);
                writeString("mqtt_id", "mqtt_id");
                writeString("hostname", "hostname");
                writeString("static_mask", "static_mask");
                writeString("static_gw", "static_gw");
                writeString("static_dns", "static_dns");
                writeString("static_ip", "static_ip");
                writeString("auth_pass", "auth_pass", true);
                writeString("auth_user", "auth_user", true);

                if (!ok) {
                    const char* failed = writer.failedKey() ? writer.failedKey() : "unknown";
                    DBG("CONFIG", "Import NVS write/verify failed at key=%s", failed);
                    if (_deps.systemLog) _deps.systemLog->error(String("Config import NVS failure at key=") + failed);
                    // #5: undo the keys already written so a partial import never
                    // leaves a durable half-state (e.g. auth_pass without auth_user).
                    const size_t unrestored = writer.rollback();
                    if (unrestored == 0) {
                        if (_deps.systemLog) _deps.systemLog->warn("Config import rolled back to pre-import state");
                    } else {
                        DBG("CONFIG", "Import rollback incomplete: %u keys not restored", (unsigned)unrestored);
                        if (_deps.systemLog) _deps.systemLog->error(
                            String("Config import rollback INCOMPLETE - ") + (unsigned)unrestored +
                            " keys not restored (NVS full?); verify settings before reboot");
                    }
                    free(slab);
                    request->_tempObject = nullptr;
                    request->send(500, "text/plain", String("Config write failed at field: ") + failed);
                    return;
                }
            } else {
                free(slab);
                request->_tempObject = nullptr;
                request->send(400, "text/plain", "Body empty");
                return;
            }

            free(slab);
            request->_tempObject = nullptr;
        }

        request->send(200, "text/plain", "Config received, applying and rebooting...");
        *_deps.shouldReboot = true;
    }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total){
        if (!index && !checkAuth(request)) return;

        // Slab layout: [status:1][payload:total+1]. Status 1 = oversize sentinel
        // so the main handler can return 413 instead of silently 200-rebooting.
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
    });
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

        if (request->hasParam("antimask")) {
            unsigned long val = request->getParam("antimask")->value().toInt() * 1000;
            _deps.securityMonitor->setAntiMaskTime(val);
            _deps.preferences->putULong("sec_antimask", val);
        }
        if (request->hasParam("antimask_en")) {
            bool en = (request->getParam("antimask_en")->value() == "1");
            _deps.securityMonitor->setAntiMaskEnabled(en);
            _deps.preferences->putBool("sec_am_en", en);
        }
        if (request->hasParam("loiter")) {
            unsigned long val = request->getParam("loiter")->value().toInt() * 1000;
            _deps.securityMonitor->setLoiterTime(val);
            _deps.preferences->putULong("sec_loiter", val);
        }
        if (request->hasParam("loiter_alert")) {
            bool en = (request->getParam("loiter_alert")->value() == "1");
            _deps.securityMonitor->setLoiterAlertEnabled(en);
            _deps.preferences->putBool("sec_loit_en", en);
        }
        if (request->hasParam("heartbeat")) {
            unsigned long val = request->getParam("heartbeat")->value().toInt() * INTERVAL_TELEMETRY_IDLE_MS;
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
            if (radarTaskHandle) {
                eTaskState st = eTaskGetState(radarTaskHandle);
                if (st == eSuspended) {
                    DBG("OTA", "radarTask was already suspended (prior failed OTA)");
                } else {
                    vTaskSuspend(radarTaskHandle);
                }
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
    _deps.server->on("/api/ota/trust", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        const String ca = _deps.preferences ? _deps.preferences->getString("ota_tls_ca", "") : "";
        JsonDocument doc;
        doc["https_configured"] = otaTlsPemValid(ca.c_str());
        doc["mode"] = otaTlsPemValid(ca.c_str()) ? "ca" : "none";
        doc["ca_configured"] = ca.length() > 0;
        sendJsonBuffered(request, doc);
    });
    _deps.server->on("/api/ota/trust", HTTP_POST, [](AsyncWebServerRequest *request) {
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
            if (!_deps.preferences->remove("ota_tls_ca")) {
                request->send(500, "text/plain", "Could not clear OTA CA"); return;
            }
            request->send(200, "text/plain", "OTA HTTPS trust cleared"); return;
        }
        const char* ca = doc["ca_pem"] | "";
        if (!otaTlsPemValid(ca)) {
            request->send(400, "text/plain", "'ca_pem' must be one PEM certificate (max 3072 bytes)"); return;
        }
        if (_deps.preferences->putString("ota_tls_ca", ca) != strlen(ca) ||
            !_deps.preferences->getString("ota_tls_ca", "").equals(ca)) {
            request->send(500, "text/plain", "Could not persist OTA CA"); return;
        }
        request->send(200, "text/plain", "OTA HTTPS CA saved");
    }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (index == 0) {
            if (total > OTA_TLS_CA_MAX_LEN + 128) { request->_tempObject = nullptr; return; }
            request->_tempObject = malloc(total + 1);
            if (request->_tempObject) static_cast<char*>(request->_tempObject)[total] = '\0';
        }
        if (request->_tempObject && index + len <= total)
            memcpy(static_cast<char*>(request->_tempObject) + index, data, len);
    });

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

        if (_deps.preferences) {
            _deps.preferences->putString("ota_phase", "accepted");
            _deps.preferences->putString("ota_msg", "");
            _deps.preferences->putInt("ota_err", 0);
            // Persist a redacted copy — p->url itself must stay intact, the
            // fetch below still needs the real credentials.
            char redactedUrl[600];
            p->url.toCharArray(redactedUrl, sizeof(redactedUrl));
            redactSensitiveText(redactedUrl, sizeof(redactedUrl));
            _deps.preferences->putString("ota_url", redactedUrl);
            _deps.preferences->putUInt("ota_ts", (uint32_t)(millis() / 1000));
        }
        if (_deps.configSnapshot && _deps.preferences) {
            _deps.configSnapshot->saveSnapshot(_deps.preferences, _deps.fwVersion, "ota_pull");
        }

        request->send(200, "text/plain",
            "Pull accepted. Watch /api/update/pull/status for progress. "
            "Device reboots only on successful image swap.");

        BaseType_t taskOk = xTaskCreatePinnedToCore([](void* arg) {
            PullParams* p = static_cast<PullParams*>(arg);
            Preferences* prefs = _deps.preferences;

            auto setPhase = [prefs](const char* phase, const char* msg = "", int err = 0) {
                if (!prefs) return;
                prefs->putString("ota_phase", phase);
                prefs->putString("ota_msg", msg);
                prefs->putInt("ota_err", err);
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
            if (radarTaskHandle) vTaskSuspend(radarTaskHandle);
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
                    Stream& stream = http.getStream();
                    size_t written = Update.writeStream(stream);
                    if (written != (size_t)contentLength) {
                        String err = Update.errorString();
                        DBG("OTA-PULL", "writeStream short: %u/%d (%s)",
                            (unsigned)written, contentLength, err.c_str());
                        setPhase("failed", err.c_str(), Update.getError());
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
            if (_deps.preferences) {
                _deps.preferences->putString("ota_phase", "failed");
                _deps.preferences->putString("ota_msg", "task create failed");
                _deps.preferences->putInt("ota_err", -5);
            }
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
        doc["phase"]    = prefs ? prefs->getString("ota_phase", "idle")   : "unknown";
        doc["message"]  = prefs ? prefs->getString("ota_msg",   "")       : "";
        doc["last_err"] = prefs ? prefs->getInt   ("ota_err",   0)        : 0;
        doc["url"]      = prefs ? prefs->getString("ota_url",   "")       : "";
        doc["ts_s"]     = prefs ? prefs->getUInt  ("ota_ts",    0)        : 0;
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
        request->send(200, "text/plain", _deps.fwVersion);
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
            if (s.length() == 0 || s.length() > 6) return false;
            for (size_t i = 0; i < s.length(); i++)
                if (!isdigit((unsigned char)s[i])) return false;
            long v = s.toInt();
            if (v < 0 || v > maxVal) return false;
            out = v;
            return true;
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

static bool coredumpPresent(size_t* size) {
    size_t a = 0, s = 0;
    if (esp_core_dump_image_get(&a, &s) != ESP_OK) return false;
    if (size) *size = s;
    return s > 0;
}

void setupCoredumpRoutes() {
    _deps.server->on(AsyncURIMatcher::exact("/api/coredump"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        size_t size = 0;
        bool present = coredumpPresent(&size);
        doc["present"] = present;
        doc["size"] = (uint32_t)size;
        if (present) {
            esp_core_dump_summary_t summary;
            if (esp_core_dump_get_summary(&summary) == ESP_OK) {
                doc["task"] = summary.exc_task;
                char pc[11];
                snprintf(pc, sizeof(pc), "0x%08x", (unsigned)summary.exc_pc);
                doc["exc_pc"] = pc;
                doc["core_dump_version"] = summary.core_dump_version;
            }
        }
        sendJsonBuffered(request, doc);
    });

    // Basic auth: binární payload až 64 KB — digest má na AsyncTCP/LAN8720A
    // známý problém s velkými odpověďmi (viz checkAuthBasic).
    _deps.server->on("/api/coredump/download", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        size_t size = 0;
        if (!coredumpPresent(&size)) { request->send(404, "text/plain", "No core dump"); return; }
        const esp_partition_t* part = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
        if (!part) { request->send(500, "text/plain", "No coredump partition"); return; }
        const size_t total = size;
        AsyncWebServerResponse* response = request->beginResponse(
            "application/octet-stream", total,
            [part, total](uint8_t* buffer, size_t maxLen, size_t index) -> size_t {
                if (index >= total) return 0;
                size_t chunk = (maxLen < total - index) ? maxLen : (total - index);
                if (esp_partition_read(part, index, buffer, chunk) != ESP_OK) return 0;
                return chunk;
            });
        response->addHeader("Content-Disposition", "attachment; filename=coredump.bin");
        request->send(response);
    });

    _deps.server->on("/api/coredump/erase", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (esp_core_dump_image_erase() == ESP_OK)
            request->send(200, "text/plain", "Core dump erased");
        else
            request->send(500, "text/plain", "Erase failed");
    });

#ifdef DEV_STRESS
    // dev7 lab-only OOM stressor (build with -D DEV_STRESS, never in release
    // envs): exhaust the heap with throwing allocations until the
    // std::set_new_handler last resort fires — bench validation of the
    // oom_gate restart + RTC marker + reset_history path.
    _deps.server->on("/api/dev/oom", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        request->send(200, "text/plain", "OOM stress started");
        for (;;) {
            volatile char* p = new char[4096];   // throwing new → oomNewHandler
            memset((void*)p, 0xAA, 4096);
        }
    });
#endif
}

static void _heapWmRingToJson(const HeapWatermarkRtcRing& r, JsonArray out) {
    if (!heapWmRingValid(r)) return;
    uint32_t n = heapWmRingCount(r);
    for (uint32_t i = 0; i < n; i++) {
        const HeapWatermarkRecord& e = r.records[i];
        JsonObject o = out.add<JsonObject>();
        o["uptime_s"]   = e.uptimeS;
        o["from"]       = e.prevWatermark;
        o["to"]         = e.watermark;
        o["largest"]    = e.largest;
        o["free"]       = e.freeNow;
        o["mqtt_conn"]  = e.mqttConnected != 0;
        o["mqtt_rec"]   = e.mqttReconnects;
        o["discovery"]  = e.discoveryIndex;
        o["runtime_op"] = e.runtimeOp;
        o["rssi"]       = e.rssi;
        o["http_in_flight"] = e.inFlight;
        o["sse_clients"] = e.sseClients;
        o["sse_waiting"] = e.sseWaiting;
        o["activity_mask"] = e.activityMask;
    }
}

void setupLogRoutes() {
    // dev18: every recorded drop of the heap low-water mark, with the context
    // that was live at that moment. Deliberately NOT part of /api/health — that
    // payload is already 3.9 kB and its size is precisely what makes a burst of
    // concurrent requests expensive.
    _deps.server->on("/api/heap/watermarks", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["capacity"] = (uint32_t)HEAP_WM_RING_CAPACITY;
        doc["min_free_8bit"] = heapMinFreeUsable();
        JsonObject activities = doc["activity_windows"].to<JsonObject>();
        for (unsigned i = 0; i < (unsigned)HeapActivity::Count; ++i) {
            JsonObject o = activities[heapActivityName(i)].to<JsonObject>();
            const auto& stat = g_heapActivities[i];
            o["calls"] = stat.calls.load();
            o["drops"] = stat.drops.load();
            o["largest_drop"] = stat.largestDrop.load();
            o["last_ms"] = stat.lastMs.load();
        }
        _heapWmRingToJson(g_heapWmRing, doc["current_boot"].to<JsonArray>());
        if (g_heapWmPrevBootValid)
            _heapWmRingToJson(g_heapWmPrevBoot, doc["previous_boot"].to<JsonArray>());
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/logs", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        _deps.systemLog->getLogJSON(doc);
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/logs", HTTP_DELETE, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        _deps.systemLog->clear();
        request->send(200, "text/plain", "Logs cleared");
    });

    _deps.server->on("/api/events", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        uint32_t offset = request->hasParam("offset") ? request->getParam("offset")->value().toInt() : 0;
        uint32_t limit  = request->hasParam("limit")  ? request->getParam("limit")->value().toInt()  : 50;
        int8_t   type   = request->hasParam("type")   ? request->getParam("type")->value().toInt()   : -1;
        if (limit > 100) limit = 100; // cap
        JsonDocument doc;
        _deps.eventLog->getEventsJSON(doc, offset, limit, type);
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/events/clear", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        _deps.eventLog->clear();
        request->send(200, "text/plain", "History cleared");
    });

    // CSV export of events
    _deps.server->on("/api/events/csv", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;

        uint32_t limit = 100;
        if (request->hasParam("limit")) {
            int l = request->getParam("limit")->value().toInt();
            if (l > 0 && l <= 150) limit = (uint32_t)l;
            else if (l > 150) limit = 150;
        }

        // Bound allocation size based on actual disk count and limit to prevent heap exhaustion
        size_t eventCount = _deps.eventLog ? _deps.eventLog->getDiskCount() : 0;
        if (eventCount > limit) eventCount = limit;
        size_t maxAlloc = 64 + eventCount * 128;

        char* raw = new (std::nothrow) char[maxAlloc];
        if (raw == nullptr) { request->abort(); return; }  // OOM: abort() is alloc-free

        size_t total = _deps.eventLog ? _deps.eventLog->getEventsCSV(raw, maxAlloc, limit) : 0;

        std::shared_ptr<char> buf(raw, std::default_delete<char[]>());
        AsyncWebServerResponse* response = request->beginResponse(
            "text/csv", total,
            [buf, total](uint8_t* dst, size_t maxLen, size_t index) -> size_t {
                if (index >= total) return 0;
                size_t chunk = (maxLen < total - index) ? maxLen : (total - index);
                // cppcheck-suppress arithOperationsOnVoidPointer ; shared_ptr<char>::get() je char*, ne void* (cppcheck nerozřeší šablonu)
                memcpy(dst, buf.get() + index, chunk);
                return chunk;
            });
        response->addHeader("Content-Disposition", "attachment; filename=\"events.csv\"");
        request->send(response);
    });

    // --- Network Config (Static IP / DHCP) ---
    _deps.server->on("/api/network/config", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["mode"] = strlen(_deps.config->static_ip) > 0 ? "static" : "dhcp";
        doc["ip"] = strlen(_deps.config->static_ip) > 0 ? _deps.config->static_ip : ETH.localIP().toString().c_str();
        doc["gateway"] = strlen(_deps.config->static_gw) > 0 ? _deps.config->static_gw : ETH.gatewayIP().toString().c_str();
        doc["subnet"] = _deps.config->static_mask;
        doc["dns"] = strlen(_deps.config->static_dns) > 0 ? _deps.config->static_dns : ETH.dnsIP().toString().c_str();
        doc["mac"] = ETH.macAddress();
        doc["link_speed"] = ETH.linkSpeed();
        doc["full_duplex"] = ETH.fullDuplex();
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/network/config", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        bool needsReboot = false;

        if (request->hasParam("mode")) {
            String mode = request->getParam("mode")->value();
            if (mode == "dhcp") {
                _deps.config->static_ip[0] = '\0';
                _deps.config->static_gw[0] = '\0';
                _deps.config->static_dns[0] = '\0';
                needsReboot = true;
            } else if (mode == "static") {
                if (request->hasParam("ip") && request->hasParam("gateway")) {
                    String ip = request->getParam("ip")->value();
                    String gw = request->getParam("gateway")->value();
                    strncpy(_deps.config->static_ip, ip.c_str(), sizeof(_deps.config->static_ip)-1);
                    strncpy(_deps.config->static_gw, gw.c_str(), sizeof(_deps.config->static_gw)-1);
                    if (request->hasParam("subnet")) {
                        strncpy(_deps.config->static_mask, request->getParam("subnet")->value().c_str(), sizeof(_deps.config->static_mask)-1);
                    }
                    if (request->hasParam("dns")) {
                        strncpy(_deps.config->static_dns, request->getParam("dns")->value().c_str(), sizeof(_deps.config->static_dns)-1);
                    }
                    needsReboot = true;
                }
            }
        }

        if (needsReboot) {
            _deps.configManager->save();
            request->send(200, "text/plain", "Network config saved, rebooting...");
            *_deps.shouldReboot = true;
        } else {
            request->send(400, "text/plain", "Invalid parameters");
        }
    });

    // --- Timezone Config ---
    _deps.server->on("/api/timezone", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["tz_offset"] = _deps.config->tz_offset;
        doc["dst_offset"] = _deps.config->dst_offset;
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/timezone", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        bool changed = false;
        if (request->hasParam("tz_offset")) {
            _deps.config->tz_offset = request->getParam("tz_offset")->value().toInt();
            changed = true;
        }
        if (request->hasParam("dst_offset")) {
            _deps.config->dst_offset = request->getParam("dst_offset")->value().toInt();
            changed = true;
        }
        if (changed) {
            _deps.configManager->save();
            request->send(200, "text/plain", "Timezone saved, rebooting...");
            *_deps.shouldReboot = true;
        } else {
            request->send(400, "text/plain", "No parameters");
        }
    });

    // --- Scheduled Arm/Disarm Config ---
    _deps.server->on("/api/schedule", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        doc["arm_time"] = _deps.config->sched_arm_time;
        doc["disarm_time"] = _deps.config->sched_disarm_time;
        doc["auto_arm_minutes"] = _deps.config->auto_arm_minutes;
        sendJsonBuffered(request, doc);
    });

    _deps.server->on("/api/schedule", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        bool changed = false;
        if (request->hasParam("arm_time")) {
            String t = request->getParam("arm_time")->value();
            strncpy(_deps.config->sched_arm_time, t.c_str(), sizeof(_deps.config->sched_arm_time)-1);
            changed = true;
        }
        if (request->hasParam("disarm_time")) {
            String t = request->getParam("disarm_time")->value();
            strncpy(_deps.config->sched_disarm_time, t.c_str(), sizeof(_deps.config->sched_disarm_time)-1);
            changed = true;
        }
        if (request->hasParam("auto_arm_minutes")) {
            int val = request->getParam("auto_arm_minutes")->value().toInt();
            if (val >= 0 && val <= 1440) {
                _deps.config->auto_arm_minutes = (uint16_t)val;
                changed = true;
            }
        }
        if (changed) {
            _deps.configManager->save();
            request->send(200, "text/plain", "Schedule saved");
        } else {
            request->send(400, "text/plain", "No parameters");
        }
    });
}

void setupWwwRoutes() {
    static File _uploadFile;
    static unsigned long _uploadStartMs = 0;

    // GET /api/www/info — current web asset metadata
    _deps.server->on("/api/www/info", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        bool hasFs = LittleFS.exists("/index.html.gz");
        doc["source"]   = hasFs ? "littlefs" : "progmem";
        doc["progmem_bytes"] = strlen(index_html);
        if (hasFs) {
            File f = LittleFS.open("/index.html.gz", "r");
            if (f) {
                doc["fs_bytes"] = f.size();
                doc["fs_mtime"] = (uint32_t)0; // LittleFS has no mtime
                f.close();
            }
        }
        doc["fs_free_kb"]  = (LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024;
        doc["fs_total_kb"] = LittleFS.totalBytes() / 1024;
        String resp; serializeJson(doc, resp);
        request->send(200, "application/json", resp);
    });

    // DELETE /api/www — remove LittleFS asset, revert to PROGMEM
    _deps.server->on("/api/www", HTTP_DELETE, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (LittleFS.exists("/index.html.gz")) {
            LittleFS.remove("/index.html.gz");
            request->send(200, "application/json", "{\"ok\":true,\"source\":\"progmem\"}");
        } else {
            request->send(404, "application/json", "{\"error\":\"no fs asset\"}");
        }
    });

    // POST /api/www/upload — upload index.html.gz to LittleFS
    //
    // F-07 self-audit fix (2026-09-22): three separate problems in the
    // original version, all stemming from _uploadFile being ONE shared
    // static with no per-request isolation:
    //  1. Two concurrent uploads (two browser tabs, or a retry racing the
    //     original) each reassigned the same static File — the second one's
    //     `if (_uploadFile) _uploadFile.close()` silently stole and closed
    //     the first request's handle mid-stream, corrupting/truncating it.
    //  2. Every chunk write's return value was discarded, so a short/failed
    //     write went unnoticed.
    //  3. The completion handler reported success via
    //     `LittleFS.exists("/index.html.gz")` — true for ANY prior
    //     successful upload or a stale pre-existing file, regardless of
    //     whether THIS request's own upload actually completed correctly.
    // Fixed by: writing to a temp file and only renaming it over the live
    // asset (LittleFS has no atomic overwrite-rename, so remove-then-rename;
    // the live file is only ever touched once the temp upload is fully
    // verified, so an interrupted upload never leaves it truncated — the
    // PROGMEM fallback stays reachable the whole time), rejecting a second
    // concurrent upload outright instead of stealing the handle, tracking
    // per-request success via request->_tempObject (freed by the framework
    // itself on a dropped connection — must stay a malloc'd POD byte here,
    // not a C++ object, since that cleanup path calls plain free(), not
    // delete — see the OTA upload handler's own comment on this same
    // constraint above), and recovering from an abandoned upload (dropped
    // connection, no `final=true` ever received) via a staleness timeout
    // instead of leaving _uploadFile permanently "busy".
    _deps.server->on("/api/www/upload", HTTP_POST,
        [](AsyncWebServerRequest *request) {
            if (!checkAuth(request)) return;
            uint8_t* ok = static_cast<uint8_t*>(request->_tempObject);
            bool success = ok && *ok;
            if (ok) { free(ok); request->_tempObject = nullptr; }
            request->send(success ? 200 : 500, "application/json",
                          success ? "{\"ok\":true}" : "{\"error\":\"upload failed\"}");
        },
        [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
            if (!index && !checkAuth(request)) return;
            if (!index) {
                DBG("WWW", "Upload start: %s (%u bytes)", filename.c_str(), request->contentLength());
                if (_uploadFile) {
                    // Recover from a previous upload that dropped mid-stream
                    // (no final=true ever arrived, so nothing closed it) —
                    // otherwise every future upload would be rejected forever.
                    if (millis() - _uploadStartMs > 30000) {
                        DBG("WWW", "Reclaiming stale upload handle (>30s abandoned)");
                        _uploadFile.close();
                        LittleFS.remove("/index.html.gz.tmp");
                    } else {
                        DBG("WWW", "Upload rejected: another upload already in progress");
                        return;
                    }
                }
                _uploadFile = LittleFS.open("/index.html.gz.tmp", "w");
                if (!_uploadFile) {
                    DBG("WWW", "Cannot open /index.html.gz.tmp for write");
                    return;
                }
                _uploadStartMs = millis();
                uint8_t* ok = static_cast<uint8_t*>(malloc(1));
                if (ok) *ok = 1;  // optimistic; cleared below on any short write
                request->_tempObject = ok;
            }
            if (!_uploadFile) return;  // first-chunk open failed — ignore the rest

            uint8_t* ok = static_cast<uint8_t*>(request->_tempObject);
            if (len > 0) {
                size_t written = _uploadFile.write(data, len);
                if (written != len) {
                    DBG("WWW", "Short write (%u/%u) — upload will be discarded",
                        (unsigned)written, (unsigned)len);
                    if (ok) *ok = 0;
                }
            }
            if (final) {
                _uploadFile.close();
                bool success = ok && *ok;
                if (success) {
                    LittleFS.remove("/index.html.gz");  // best-effort; rename is the real gate
                    success = LittleFS.rename("/index.html.gz.tmp", "/index.html.gz");
                    if (!success) DBG("WWW", "Rename .tmp -> live asset failed");
                } else {
                    LittleFS.remove("/index.html.gz.tmp");
                }
                if (ok) *ok = success ? 1 : 0;
                DBG("WWW", "Upload %s: %u bytes", success ? "done" : "FAILED", (unsigned)(index + len));
            }
        }
    );
}

void setupSnapshotRoutes() {
    // GET /api/config/snapshots — list available snapshots
    _deps.server->on(AsyncURIMatcher::exact("/api/config/snapshots"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!_deps.configSnapshot) {
            request->send(503, "application/json", "{\"error\":\"snapshots unavailable\"}");
            return;
        }
        JsonDocument doc;
        _deps.configSnapshot->getMetaJSON(doc);
        sendJsonBuffered(request, doc);
    });

    // GET /api/config/snapshots/:slot — view content of one slot (passwords masked)
    _deps.server->on("/api/config/snapshots/0", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        if (!_deps.configSnapshot || !_deps.configSnapshot->getSnapshotJSON(doc, 0)) {
            request->send(404, "application/json", "{\"error\":\"slot 0 not found\"}");
            return;
        }
        String resp; serializeJson(doc, resp);
        request->send(200, "application/json", resp);
    });
    _deps.server->on("/api/config/snapshots/1", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        if (!_deps.configSnapshot || !_deps.configSnapshot->getSnapshotJSON(doc, 1)) {
            request->send(404, "application/json", "{\"error\":\"slot 1 not found\"}");
            return;
        }
        String resp; serializeJson(doc, resp);
        request->send(200, "application/json", resp);
    });
    _deps.server->on("/api/config/snapshots/2", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        if (!_deps.configSnapshot || !_deps.configSnapshot->getSnapshotJSON(doc, 2)) {
            request->send(404, "application/json", "{\"error\":\"slot 2 not found\"}");
            return;
        }
        String resp; serializeJson(doc, resp);
        request->send(200, "application/json", resp);
    });

    // POST /api/config/restore?slot=N — restore NVS from snapshot, then reboot
    _deps.server->on("/api/config/restore", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (!_deps.configSnapshot || !_deps.preferences) {
            request->send(503, "application/json", "{\"error\":\"snapshots unavailable\"}");
            return;
        }
        int slot = request->hasParam("slot") ? request->getParam("slot")->value().toInt() : -1;
        bool ok = _deps.configSnapshot->restoreSnapshot(_deps.preferences, slot);
        if (!ok) {
            request->send(400, "application/json", "{\"error\":\"restore failed\"}");
            return;
        }
        request->send(200, "application/json", "{\"ok\":true,\"rebooting\":true}");
        *_deps.shouldReboot = true;
    });
}

// ============================================================================
// WiFi CSI Routes — /api/csi GET / POST / actions
// Conditionally compiled: USE_CSI defines real handlers, otherwise stubs
// return 503 so the GUI can show "not compiled in" instead of 404.
// ============================================================================
#ifdef USE_CSI
// Map a model-manager result to an HTTP status + message. Keeps apply/rollback/
// clear responses consistent (spec §8.1).
static int csiModelOpHttp(CsiModelOp op, const char*& msg) {
    switch (op) {
        case CsiModelOp::OK:                msg = "OK";                         return 200;
        case CsiModelOp::NO_CANDIDATE:      msg = "No candidate model";         return 404;
        case CsiModelOp::NO_PREVIOUS:       msg = "No previous model";          return 404;
        case CsiModelOp::VALIDATION_FAILED: msg = "Model failed validation";    return 422;
        case CsiModelOp::STORE_FAILED:      msg = "NVS write/verify failed";    return 500;
        case CsiModelOp::INCOMPATIBLE_AP:   msg = "Candidate BSSID incompatible with current AP — pass force=1 to override"; return 409;
    }
    msg = "Unknown"; return 500;
}
static int csiModelRequestHttp(CSIService* service, CsiModelCommand command,
                               bool force, const char*& msg) {
    CsiModelOp result = CsiModelOp::STORE_FAILED;
    CsiModelRequestStatus status = service->requestModelOperation(
        command, force, 2000, result);
    if (status == CsiModelRequestStatus::BUSY) {
        msg = "Another model operation is in progress";
        return 409;
    }
    if (status == CsiModelRequestStatus::TIMED_OUT) {
        msg = "Model operation timed out";
        return 503;
    }
    return csiModelOpHttp(result, msg);
}

// #3 (48h audit): import variant — routed through the command slot so the
// candidate write serializes with APPLY on csi_proc (no async_tcp _cand race).
static int csiModelImportHttp(CSIService* service, const CsiSiteModel& m, const char*& msg) {
    CsiModelOp result = CsiModelOp::STORE_FAILED;
    CsiModelRequestStatus status = service->requestModelImport(m, 2000, result);
    if (status == CsiModelRequestStatus::BUSY) {
        msg = "Another model operation is in progress";
        return 409;
    }
    if (status == CsiModelRequestStatus::TIMED_OUT) {
        msg = "Model operation timed out";
        return 503;
    }
    return csiModelOpHttp(result, msg);
}
// Serialize one model slot into a JSON object (only meaningful fields when valid).
static void csiSlotToJson(JsonObject o, const CsiSiteModel& m) {
    o["valid"] = m.valid;
    if (!m.valid) return;
    o["generation"]      = m.generation;
    o["threshold"]       = m.threshold;
    o["samples"]         = m.sampleCount;
    o["rejected_motion"] = m.rejectedMotion;
    o["rejected_radar"]  = m.rejectedRadar;
    o["duration_s"]      = m.durationSec;
    o["mean_variance"]   = m.meanVariance;
    o["std_variance"]    = m.stdVariance;
    o["max_variance"]    = m.maxVariance;
}

// Numeric mapping avoids conditional compilation against enum members that
// differ between the two Arduino cores this project builds. Values 0-8 are
// shared; the newer IDF adds the modes below them.
static const char* wifiAuthText(uint8_t mode) {
    switch (mode) {
        case 0: return "open";
        case 1: return "WEP";
        case 2: return "WPA";
        case 3: return "WPA2";
        case 4: return "WPA/WPA2";
        case 5: return "WPA2-EAP";
        case 6: return "WPA3";
        case 7: return "WPA2/WPA3";
        case 8: return "WAPI";
        case 9: return "OWE";
        case 10: return "WPA3-EAP-192";
        case 11: return "WPA3";
        case 12: return "WPA3 mixed";
        case 13: return "DPP";
        case 14: return "WPA3-EAP";
        case 15: return "WPA2/WPA3-EAP";
        case 16: return "WPA-EAP";
        default: return "unknown";
    }
}
#endif
void setupCSIRoutes() {
#ifdef USE_CSI
    // GET — runtime config + live values + status
    _deps.server->on(AsyncURIMatcher::exact("/api/csi"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        JsonDocument doc;
        doc["compiled"] = true;
        doc["enabled"]  = _deps.config->csi_enabled;
        bool csiActive = (_deps.csiService != nullptr) && _deps.csiService->isActive();

        // Config (mirrors NVS-stored values)
        doc["threshold"]   = csiActive ? _deps.csiService->getThreshold() : _deps.config->csi_threshold;
        doc["hysteresis"]  = _deps.config->csi_hysteresis;
        doc["window"]      = csiActive ? _deps.csiService->getWindowSize() : _deps.config->csi_window;
        doc["publish_ms"]  = csiActive ? _deps.csiService->getPublishInterval() : _deps.config->csi_publish_ms;

        // WiFi link diagnostics — ALWAYS emitted (NOT gated on csiActive) so the
        // out-of-coverage state is pullable over Ethernet via API, no serial/USB.
        // The device stays reachable on Ethernet even when the CSI WiFi STA drops.
        if (_deps.csiService) {
            doc["wifi_status"]     = (int)WiFi.status();                            // raw WL_* (3=CONNECTED, 6=DISCONNECTED)
            doc["wifi_last_reason"]= _deps.csiService->getLastDisconnectReason();   // 200=beacon timeout/out-of-range, 201=no AP, 15/205=bad PSK
            doc["wifi_reconnects"] = _deps.csiService->getReconnectAttempts();      // background reconnect attempts (climbs while out of coverage)
            doc["wifi_rssi"]       = _deps.csiService->getWifiRSSI();               // 0 when not associated
            doc["wifi_ssid"]       = _deps.csiService->getWifiSSID();
            doc["wifi_bssid"]      = WiFi.BSSIDstr();
            doc["wifi_channel"]    = (int)WiFi.channel();
            doc["wifi_ip"]         = WiFi.localIP().toString();
        }

        // Live values (only meaningful if active)
        if (csiActive) {
            doc["active"]      = true;
            doc["motion"]      = _deps.csiService->getMotionState();
            doc["composite"]   = _deps.csiService->getCompositeScore();
            doc["turbulence"]  = _deps.csiService->getTurbulence();
            doc["phase_turb"]  = _deps.csiService->getPhaseTurbulence();
            doc["ratio_turb"]  = _deps.csiService->getRatioTurbulence();
            doc["breathing"]   = _deps.csiService->getBreathingScore();
            doc["dser"]        = _deps.csiService->getDser();
            doc["plcr"]        = _deps.csiService->getPlcr();
            doc["variance"]    = _deps.csiService->getVariance();
            doc["packets"]     = (uint32_t)_deps.csiService->getPacketCount();
            doc["pps"]         = _deps.csiService->getPacketRate();
            doc["idle_ready"]  = _deps.csiService->isIdleInitialized();
            doc["ht_ltf_seen"] = _deps.csiService->isHtLtfSeen();
            doc["traffic_gen"]  = _deps.csiService->isTrafficGenRunning();
            doc["traffic_port"] = _deps.csiService->getTrafficPort();
            doc["traffic_icmp"] = _deps.csiService->getTrafficICMP();
            doc["traffic_pps"]  = _deps.csiService->getTrafficRate();
            doc["calibrating"] = _deps.csiService->isCalibrating();
            doc["calib_pct"]   = _deps.csiService->getCalibrationProgress();
            doc["learning_active"] = _deps.csiService->isSiteLearning();
            doc["learning_progress"] = _deps.csiService->getSiteLearningProgress() * 100.0f;
            doc["learning_elapsed_s"] = _deps.csiService->getSiteLearningElapsedSec();
            doc["learning_duration_s"] = _deps.csiService->getSiteLearningDurationSec();
            doc["learning_samples"] = _deps.csiService->getSiteLearningAcceptedSamples();
            doc["learning_rejected_motion"] = _deps.csiService->getSiteLearningRejectedMotion();
            doc["learning_threshold_estimate"] = _deps.csiService->getSiteLearningThresholdEstimate();
            doc["model_ready"] = _deps.csiService->hasLearnedSiteModel();
            doc["learned_threshold"] = _deps.csiService->getLearnedThreshold();
            doc["learned_mean_variance"] = _deps.csiService->getLearnedVarianceMean();
            doc["learned_std_variance"] = _deps.csiService->getLearnedVarianceStd();
            doc["learned_max_variance"] = _deps.csiService->getLearnedVarianceMax();
            doc["learned_samples"] = _deps.csiService->getLearnedSampleCount();
            doc["learn_refresh_count"] = _deps.csiService->getLearnRefreshCount();
        } else {
            doc["active"] = false;
        }

        // Fusion state
        doc["fusion_enabled"] = _deps.config->fusion_enabled;
        if (_deps.securityMonitor->isFusionActive()) {
            JsonObject fusion = doc["fusion"].to<JsonObject>();
            fusion["presence"]   = _deps.securityMonitor->isFusionPresence();
            fusion["confidence"] = _deps.securityMonitor->getFusionConfidence();
            fusion["source"]     = _deps.securityMonitor->getFusionSourceStr();
        }

        sendJsonBuffered(request, doc);
    });

    // POST /api/csi/calibrate — sample idle variance and auto-set threshold
    _deps.server->on("/api/csi/calibrate", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr || !_deps.csiService->isActive()) {
            request->send(503, "text/plain", "CSI service inactive");
            return;
        }
        uint32_t dur = 10000;
        if (request->hasParam("duration_ms")) {
            int d = request->getParam("duration_ms")->value().toInt();
            if (d >= 1000 && d <= 60000) dur = (uint32_t)d;
        }
        if (!_deps.csiService->calibrateThreshold(dur)) {
            request->send(409, "text/plain", "Runtime operation already in progress");
            return;
        }
        request->send(200, "text/plain", "Calibration started");
    });

    // POST /api/csi/site_learning — learn long-term quiet-site baseline and threshold
    _deps.server->on("/api/csi/site_learning", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr || !_deps.csiService->isActive()) {
            request->send(503, "text/plain", "CSI service inactive");
            return;
        }

        // action=start|stop kept as documented aliases; any other value is
        // rejected so an unrecognized request can never silently start a
        // multi-hour learning run
        if (request->hasParam("action")) {
            String action = request->getParam("action")->value();
            if (action == "stop") {
                _deps.csiService->stopSiteLearning();
                request->send(200, "text/plain", "Site learning stopped");
                return;
            }
            if (action != "start") {
                request->send(400, "text/plain", "Unknown action (use start|stop)");
                return;
            }
        }

        if (request->hasParam("stop")) {
            _deps.csiService->stopSiteLearning();
            request->send(200, "text/plain", "Site learning stopped");
            return;
        }

        if (request->hasParam("clear_model")) {
            // BA-10: report the real NVS outcome — a STORE_FAILED means the model
            // is still on flash and will resurrect on reboot, so a 200 "cleared"
            // would be a lie (inv #6).
            const char* msg = "";
            int code = csiModelRequestHttp(_deps.csiService,
                                           CsiModelCommand::CLEAR_ALL, false, msg);
            request->send(code, "text/plain", msg);
            return;
        }

        uint32_t durMs = 172800000UL; // 48h default
        if (request->hasParam("duration_h")) {
            float h = request->getParam("duration_h")->value().toFloat();
            // accept 5 min (0.083 h) to 168 h
            if (h >= 0.083f && h <= 168.0f) durMs = (uint32_t)(h * 3600000.0f);
        } else if (request->hasParam("duration_s")) {
            int s = request->getParam("duration_s")->value().toInt();
            if (s >= 60 && s <= 604800) durMs = (uint32_t)s * 1000UL;
        }

        // A finished-but-unapplied candidate is not silently overwritten: require
        // replace_candidate=1 (mapped to HTTP 409 otherwise).
        bool replace = request->hasParam("replace_candidate");
        if (!_deps.csiService->startSiteLearning(durMs, replace)) {
            if (_deps.csiService->getRuntimeOperation() != RuntimeOperation::IDLE) {
                request->send(409, "text/plain", "Runtime operation already in progress");
                return;
            }
            request->send(409, "text/plain", "Candidate exists — pass replace_candidate=1 to overwrite");
            return;
        }
        request->send(202, "text/plain", "Site learning started");
    });

    // GET /api/csi/site_model — active/candidate/previous slots + runtime generation
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/site_model"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        JsonDocument doc;
        doc["learning_active"]   = _deps.csiService->isSiteLearning();
        doc["learning_progress"] = _deps.csiService->getSiteLearningProgress();
        csiSlotToJson(doc["active"].to<JsonObject>(),    _deps.csiService->modelActive());
        csiSlotToJson(doc["candidate"].to<JsonObject>(), _deps.csiService->modelCandidate());
        csiSlotToJson(doc["previous"].to<JsonObject>(),  _deps.csiService->modelPrevious());
        doc["runtime_model_generation"] = _deps.csiService->activeModelGeneration();
        // M-2: report each slot's BSSID compatibility vs the current AP so the UI
        // can warn before an apply and surface a model running on a roamed link.
        doc["active"]["ap_compat"]    = csiModelCompatText(_deps.csiService->modelCompatibility(_deps.csiService->modelActive()));
        doc["candidate"]["ap_compat"] = csiModelCompatText(_deps.csiService->modelCompatibility(_deps.csiService->modelCandidate()));
        // apply_required only when the candidate is genuinely newer than the active
        // model — after an apply, candidate==active and must not read as pending.
        doc["apply_required"] = _deps.csiService->hasCandidateModel() &&
            (_deps.csiService->modelCandidate().generation != _deps.csiService->modelActive().generation);
        sendJsonBuffered(request, doc);
    });

    // POST /api/csi/site_model/apply — activate the candidate (keeps previous for rollback)
    _deps.server->on("/api/csi/site_model/apply", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        if (_deps.csiService->isSiteLearning()) {
            request->send(409, "text/plain", "Learning in progress — stop it before applying");
            return;
        }
        const char* msg = "";
        // M-2: force=1 overrides the AP-compatibility block for a candidate
        // learned on a different BSSID (conscious operator decision).
        bool force = request->hasParam("force") || request->hasParam("force", true);
        int code = csiModelRequestHttp(_deps.csiService,
                                       CsiModelCommand::APPLY, force, msg);
        request->send(code, "text/plain", msg);
    });

    // POST /api/csi/site_model/rollback — swap active<->previous
    _deps.server->on("/api/csi/site_model/rollback", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        const char* msg = "";
        int code = csiModelRequestHttp(_deps.csiService,
                                       CsiModelCommand::ROLLBACK, false, msg);
        request->send(code, "text/plain", msg);
    });

    // DELETE /api/csi/site_model/candidate — discard candidate; active/previous untouched
    _deps.server->on("/api/csi/site_model/candidate", HTTP_DELETE, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        const char* msg = "";
        int code = csiModelRequestHttp(_deps.csiService,
                                       CsiModelCommand::CLEAR_CANDIDATE, false, msg);
        request->send(code, "text/plain", msg);
    });

    // GET /api/csi/model/quality — last finalized candidate's quality report
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/model/quality"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        CsiModelQuality q;
        if (!_deps.csiService->getModelQuality(q)) { request->send(404, "text/plain", "No quality report"); return; }
        static const char* CLAMP[] = {"none","absolute_floor","configured_floor","maximum_limit","insufficient_samples"};
        JsonDocument doc;
        doc["generation"]      = q.generation;
        doc["accepted"]        = q.accepted;
        doc["rejected_motion"] = q.rejectedMotion;
        doc["rejected_radar"]  = q.rejectedRadar;
        doc["p50"] = q.p50; doc["p90"] = q.p90; doc["p95"] = q.p95; doc["p99"] = q.p99;
        doc["mean"] = q.mean; doc["std"] = q.std; doc["max"] = q.max;
        doc["threshold_clamp_reason"] = (q.thresholdClampReason < 5) ? CLAMP[q.thresholdClampReason] : "unknown";
        String out; serializeJson(doc, out);
        request->send(200, "application/json", out);
    });

    // GET /api/csi/site_model/export?slot=active|candidate|previous — P1.5
    // (navrh 17.5). Portable, validated model JSON: schema/algo-compat, model
    // fields, generation, anonymized BSSID fingerprint and CRC. Never contains
    // credentials or the raw MAC.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/site_model/export"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        String slot = request->hasParam("slot") ? request->getParam("slot")->value() : "active";
        const CsiSiteModel* m = nullptr;
        if      (slot == "active")    m = &_deps.csiService->modelActive();
        else if (slot == "candidate") m = &_deps.csiService->modelCandidate();
        else if (slot == "previous")  m = &_deps.csiService->modelPrevious();
        else { request->send(400, "text/plain", "slot must be active|candidate|previous"); return; }
        if (!m->valid) { request->send(404, "text/plain", "Slot empty"); return; }

        JsonDocument doc;
        doc["slot"]            = slot;
        doc["schema_version"]  = m->schemaVersion;
        doc["algo_compat"]     = CSI_MODEL_ALGO_COMPAT;
        doc["fw_version"]      = _deps.fwVersion;
        doc["generation"]      = m->generation;
        doc["created_at"]      = m->createdAt;
        doc["sample_count"]    = m->sampleCount;
        doc["rejected_motion"] = m->rejectedMotion;
        doc["rejected_radar"]  = m->rejectedRadar;
        doc["duration_s"]      = m->durationSec;
        doc["threshold"]       = m->threshold;
        doc["mean_variance"]   = m->meanVariance;
        doc["std_variance"]    = m->stdVariance;
        doc["max_variance"]    = m->maxVariance;
        doc["idle_mean_turbulence"]     = m->idleMeanTurbulence;
        doc["idle_mean_phase"]          = m->idleMeanPhase;
        doc["idle_amplitude_baseline"]  = m->idleAmplitudeBaseline;
        doc["bssid_hash"]      = csiBssidHash(m->bssid);   // anonymized, raw MAC never exported
        doc["model_crc"]       = m->checksum;
        sendJsonBuffered(request, doc);
    });

    // POST /api/csi/site_model/import?slot=candidate — P1.5. Import ALWAYS lands
    // as a validated candidate and requires an explicit apply; writing active is
    // rejected outright.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/site_model/import"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;   // Basic (preemptive) so the body survives; body handler re-checks
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        String slot = request->hasParam("slot") ? request->getParam("slot")->value() : "candidate";
        if (slot != "candidate") {
            request->send(400, "text/plain", "Import only accepts slot=candidate (never active)");
            return;
        }
        if (_deps.csiService->isSiteLearning()) {
            request->send(409, "text/plain", "Learning in progress — stop it before importing");
            return;
        }
        uint8_t* slab = (uint8_t*)request->_tempObject;
        if (!slab) { request->send(400, "text/plain", "Body required"); return; }
        if (slab[0] == 1) { free(slab); request->_tempObject = nullptr; request->send(413, "text/plain", "Body too large (max 4 KB)"); return; }
        char* bodyData = (char*)(slab + 1);
        JsonDocument doc;
        DeserializationError jerr = deserializeJson(doc, bodyData);
        free(slab);
        request->_tempObject = nullptr;
        if (jerr) { request->send(400, "text/plain", String("Invalid JSON: ") + jerr.c_str()); return; }

        // Reject incompatible algorithm versions rather than silently applying a
        // model the current detection math cannot honour (navrh 17.10).
        if (doc["algo_compat"].is<uint32_t>() && doc["algo_compat"].as<uint32_t>() != CSI_MODEL_ALGO_COMPAT) {
            request->send(422, "text/plain", "Incompatible algo_compat version"); return;
        }

        CsiSiteModel m;
        m.schemaVersion         = doc["schema_version"] | CSI_MODEL_SCHEMA;
        m.sampleCount           = doc["sample_count"]    | 0u;
        m.rejectedMotion        = doc["rejected_motion"] | 0u;
        m.rejectedRadar         = doc["rejected_radar"]  | 0u;
        m.durationSec           = doc["duration_s"]      | 0u;
        m.threshold             = doc["threshold"]       | 0.0f;
        m.meanVariance          = doc["mean_variance"]   | 0.0f;
        m.stdVariance           = doc["std_variance"]    | 0.0f;
        m.maxVariance           = doc["max_variance"]    | 0.0f;
        m.idleMeanTurbulence    = doc["idle_mean_turbulence"]    | 0.0f;
        m.idleMeanPhase         = doc["idle_mean_phase"]         | 0.0f;
        m.idleAmplitudeBaseline = doc["idle_amplitude_baseline"] | 0.0f;
        // bssid intentionally left zero — the export carries only a hash, and the
        // model is re-associated with the local AP on apply.

        const char* msg = "";
        int code = csiModelImportHttp(_deps.csiService, m, msg);
        request->send(code, "text/plain", msg);
    }, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total) {
        if (!index && !checkAuth(request)) return;
        if (index == 0) {
            if (total > 4096) {
                request->_tempObject = malloc(1);
                if (request->_tempObject) ((uint8_t*)request->_tempObject)[0] = 1;
                return;
            }
            request->_tempObject = malloc(1 + total + 1);
            if (request->_tempObject) { ((uint8_t*)request->_tempObject)[0] = 0; ((char*)request->_tempObject)[1] = '\0'; }
        }
        uint8_t* slab = (uint8_t*)request->_tempObject;
        if (slab && slab[0] == 0 && index + len <= total) {
            memcpy(slab + 1 + index, data, len);
            ((char*)slab)[1 + index + len] = '\0';
        }
    });

    // GET /api/csi/decision — P1.2 decision trace: why the last motion verdict
    // was reached (navrh 17.3). Read-only diagnostics; no side effects.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/decision"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        const CsiDecisionTrace& t = _deps.csiService->getDecisionTrace();
        JsonDocument doc;
        doc["valid"]                 = t.valid;
        doc["decision"]              = t.decision;
        doc["reason"]                = csiDecisionReasonStr(t.reason);
        doc["variance"]              = t.variance;
        doc["configured_threshold"]  = t.configuredThreshold;
        doc["adaptive_threshold"]    = t.adaptiveThreshold;
        doc["effective_threshold"]   = t.effectiveThreshold;
        doc["hysteresis_threshold"]  = t.hysteresisThreshold;
        doc["raw_motion"]            = t.rawMotion;
        doc["data_starved"]          = t.dataStarved;
        doc["packet_rate"]           = t.packetRate;
        doc["smoothing_votes"]       = t.smoothingVotes;
        doc["smoothing_window"]      = t.smoothingWindow;
        doc["enter_votes"]           = t.enterVotes;
        doc["exit_votes"]            = t.exitVotes;
        doc["breathing_hold"]        = t.breathingHold;
        doc["breath_hold_count"]     = t.breathHoldCount;
        doc["ml_motion"]             = t.mlMotion;
        doc["ml_probability"]        = t.mlProbability;
        doc["radar_present"]         = t.radarPresent;
        doc["active_generation"]     = t.activeGeneration;
        doc["uptime_ms"]             = t.uptimeMs;
        sendJsonBuffered(request, doc);
    });

    // POST /api/csi/feedback?label=motion|no_motion — T9 ML false-alarm
    // feedback loop. Labels the EXACT 17-feature vector behind the last ML
    // decision (stashed by CSIService::_runMlInference()) and persists it to
    // the on-device feedback ring for later export/retrain. Nothing to label
    // yet (fresh boot, ML never ran) -> 400, not a garbage write.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/feedback"), HTTP_POST, [](AsyncWebServerRequest *request) {
        HeapActivityScope activity(HeapActivity::FeedbackWrite);
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr || _deps.mlFeedbackStore == nullptr) {
            request->send(503, "text/plain", "CSI not available"); return;
        }
        if (!request->hasParam("label")) { request->send(400, "text/plain", "Missing label"); return; }
        String labelStr = request->getParam("label")->value();
        uint8_t label;
        if (labelStr == "no_motion") label = 0;
        else if (labelStr == "motion") label = 1;
        else { request->send(400, "text/plain", "label must be motion|no_motion"); return; }

        MlLastInference inf;
        if (!_deps.csiService->getLastMlInference(inf)) {
            request->send(503, "text/plain", "ML snapshot busy; retry"); return;
        }
        if (!inf.valid) { request->send(400, "text/plain", "No ML inference yet — nothing to label"); return; }
        if ((uint32_t)(millis() - inf.uptimeMs) > ML_FEEDBACK_MAX_AGE_MS) {
            request->send(409, "text/plain", "ML inference is stale"); return;
        }

        if (!_deps.mlFeedbackStore->addSample(inf.feats, label)) {
            request->send(503, "text/plain", "Feedback store unavailable"); return;
        }
        JsonDocument doc;
        doc["stored"] = true;
        doc["label"] = label;
        doc["total"] = _deps.mlFeedbackStore->count();
        doc["capacity"] = _deps.mlFeedbackStore->capacity();
        doc["seq"] = _deps.mlFeedbackStore->lastSeq();
        doc["inference_uptime_ms"] = inf.uptimeMs;
        sendJsonBuffered(request, doc);
    });

    // Paginated training export. Eight 17-float vectors bound JSON heap use;
    // the client follows next_seq until it reaches its initial last_seq.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/feedback/export"), HTTP_GET, [](AsyncWebServerRequest *request) {
        HeapActivityScope activity(HeapActivity::FeedbackExport);
        if (!checkAuthBasic(request)) return;
        if (_deps.mlFeedbackStore == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        uint16_t limit = ML_FEEDBACK_PAGE_SIZE;
        uint32_t afterSeq = 0;
        if (request->hasParam("limit")) {
            String text = request->getParam("limit")->value();
            char* end = nullptr;
            unsigned long value = strtoul(text.c_str(), &end, 10);
            if (text.isEmpty() || text[0] < '0' || text[0] > '9' || *end || value == 0) {
                request->send(400, "text/plain", "Invalid limit"); return;
            }
            limit = (uint16_t)std::min<unsigned long>(value, ML_FEEDBACK_PAGE_SIZE);
        }
        if (request->hasParam("after_seq")) {
            String text = request->getParam("after_seq")->value();
            char* end = nullptr;
            unsigned long value = strtoul(text.c_str(), &end, 10);
            if (text.isEmpty() || text[0] < '0' || text[0] > '9' || *end) {
                request->send(400, "text/plain", "Invalid after_seq"); return;
            }
            afterSeq = value;
        }

        JsonDocument doc;
        _deps.mlFeedbackStore->getFeedbackJSON(doc, afterSeq, limit);
        sendJsonBuffered(request, doc);
    });

    // GET /api/csi/health — P1.4 health reason flags (navrh 17.7). motion=false
    // does NOT imply a healthy sensor: report concrete reasons + a 0-100 score.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/health"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        CSIService* csi = _deps.csiService;

        // Wall-clock validity: NTP-synced time is well past 2020-09 (epoch 1.6e9).
        time_t nowSec = time(nullptr);
        bool clockValid = nowSec > 1600000000L;

        // Model staleness: active model older than the horizon (only when clock trusted).
        static constexpr uint32_t MODEL_STALE_HORIZON_SEC = 30UL * 24UL * 3600UL;  // 30 days
        const CsiSiteModel& active = csi->modelActive();
        bool modelStale = clockValid && active.valid && active.createdAt > 0 &&
                          (uint32_t)nowSec > active.createdAt &&
                          ((uint32_t)nowSec - active.createdAt) > MODEL_STALE_HORIZON_SEC;

        // Site-learning contamination: rejecting most samples (needs a minimum to matter).
        uint32_t learnTotal = csi->getSiteLearningAcceptedSamples() +
                              csi->getSiteLearningRejectedMotion() +
                              csi->getSiteLearningRejectedRadar();
        bool learnContaminated = csi->isSiteLearning() && learnTotal >= 50 &&
                                 csi->learningRejectRatio() > 0.5f;

        CsiHealthInputs in;
        in.csiActive            = csi->isActive();
        in.htLtfSeen            = csi->isHtLtfSeen();
        in.packetRate           = csi->getPacketRate();
        in.packetRateFloorPps   = 5.0f;
        in.packetRateUnstable   = csi->isPacketRateUnstable();
        in.wifiRoamedRecently   = csi->hasRoamedWithin(60000);
        in.modelValid           = active.valid;
        in.modelStale           = modelStale;
        in.learningContaminated = learnContaminated;
        in.radarAvailable       = (_deps.radar != nullptr) && _deps.radar->isRadarConnected();
        in.mqttExpected         = _deps.config->mqtt_enabled;
        in.mqttConnected        = (_deps.mqttService != nullptr) && _deps.mqttService->connected();
        in.mlSaturated          = csi->isMlSaturated();
        in.clockValid           = clockValid;
        in.rssiDbm              = csi->getWifiRSSI();
        in.rssiHotDbm           = CSI_RSSI_HOT_DBM;
        in.rssiWeakDbm          = CSI_RSSI_WEAK_DBM;

        uint16_t flags = csiHealthReasons(in);

        JsonDocument doc;
        doc["healthy"] = (flags == CSI_HEALTH_OK);
        doc["score"]   = csiHealthScore(flags);
        JsonArray reasons = doc["reasons"].to<JsonArray>();
        if (flags == CSI_HEALTH_OK) {
            reasons.add("healthy");
        } else {
            for (uint8_t i = 0; i < CSI_HEALTH_FLAG_COUNT; i++) {
                CsiHealthFlag flag = static_cast<CsiHealthFlag>(1u << i);
                if (flags & flag) reasons.add(csiHealthFlagStr(flag));
            }
        }
        sendJsonBuffered(request, doc);
    });

    // GET /api/csi/events?limit=100&after_seq=1700 — P1.3 diagnostic event ring
    // (navrh 17.2). RAM-only edges/spikes/disagreements; oldest-first after seq.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/events"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        uint16_t limit = 100;
        uint32_t afterSeq = 0;
        if (request->hasParam("limit"))     limit = (uint16_t)request->getParam("limit")->value().toInt();
        if (request->hasParam("after_seq")) afterSeq = (uint32_t)request->getParam("after_seq")->value().toInt();
        if (limit < 1)   limit = 1;
        if (limit > 100) limit = 100;   // cap transient memory of the response

        CsiEvent* buf = new (std::nothrow) CsiEvent[limit];
        if (buf == nullptr) { request->abort(); return; }  // OOM: abort() is alloc-free; request->send() would re-alloc & panic in async_tcp (coredump 2026-08-12)
        uint16_t n = _deps.csiService->copyEventsAfter(afterSeq, limit, buf, limit);

        JsonDocument doc;
        doc["count"]     = _deps.csiService->eventCount();
        doc["capacity"]  = _deps.csiService->eventCapacity();
        doc["last_seq"]  = _deps.csiService->lastEventSeq();
        doc["returned"]  = n;
        JsonArray arr = doc["events"].to<JsonArray>();
        for (uint16_t i = 0; i < n; i++) {
            const CsiEvent& e = buf[i];
            JsonObject o = arr.add<JsonObject>();
            o["seq"]        = e.seq;
            o["uptime_ms"]  = e.uptimeMs;
            o["type"]       = csiEventTypeStr(e.type);
            o["variance"]   = e.variance;
            o["eff_thr"]    = e.effectiveThreshold;
            o["shadow_thr"] = e.shadowThreshold;
            o["active"]     = e.activeMotion;
            o["shadow"]     = e.shadowMotion;
            o["radar"]      = e.radarPresent;
            o["ml_prob"]    = e.mlProbability;
            o["rssi"]       = e.rssi;
            o["pps"]        = e.pps;
            if (e.type == CsiEventType::HEALTH_CHANGE) {
                o["health_flags"] = e.healthFlags;
                JsonArray hr = o["health_reasons"].to<JsonArray>();
                if (e.healthFlags == CSI_HEALTH_OK) hr.add("healthy");
                else for (uint8_t b = 0; b < CSI_HEALTH_FLAG_COUNT; b++) {
                    CsiHealthFlag fl = static_cast<CsiHealthFlag>(1u << b);
                    if (e.healthFlags & fl) hr.add(csiHealthFlagStr(fl));
                }
            }
        }
        delete[] buf;
        sendJsonBuffered(request, doc);
    });

    // DELETE /api/csi/events — clear the diagnostic ring (seq stays monotonic)
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/events"), HTTP_DELETE, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        _deps.csiService->clearEvents();
        request->send(200, "text/plain", "Event ring cleared");
    });

    // GET /api/csi/shadow — P1.1 shadow evaluation status (navrh 17.1).
    // DIAGNOSTIC ONLY: the candidate verdict runs in parallel and never affects
    // motion/alarm/PDU. Inactive (no counters) until a candidate model exists.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/shadow"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        if (_deps.csiService == nullptr) { request->send(503, "text/plain", "CSI not available"); return; }
        CSIService* csi = _deps.csiService;
        JsonDocument doc;
        doc["note"]           = "SHADOW - NO ALARM EFFECT";
        doc["active"]         = csi->isShadowActive();
        doc["active_motion"]  = csi->getMotionState();
        doc["shadow_motion"]  = csi->getShadowMotion();
        doc["agree"]          = csi->getShadowAgree();
        doc["disagree"]       = csi->getShadowDisagree();
        uint32_t total = csi->getShadowAgree() + csi->getShadowDisagree();
        doc["agreement_pct"]  = total ? (100.0f * csi->getShadowAgree() / total) : 0.0f;
        doc["active_threshold"] = csi->getEffectiveThreshold();
        doc["shadow_threshold"] = csi->getShadowThreshold();
        doc["candidate_generation"] = csi->hasCandidateModel() ? csi->modelCandidate().generation : 0;
        sendJsonBuffered(request, doc);
    });

    // POST /api/csi/reset_baseline — clear idle baseline (use after moving sensor)
    _deps.server->on("/api/csi/reset_baseline", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) {
            request->send(503, "text/plain", "CSI not available");
            return;
        }
        _deps.csiService->resetIdleBaseline();
        request->send(200, "text/plain", "Idle baseline reset");
    });

    // POST /api/csi/selftest/edge?state=1|0 — emit a SYNTHETIC passage edge
    // (source="selftest") on <prefix>/csi/event to validate the event wire and
    // the HA passage automation without physical motion. state=1 -> motion_started
    // (default), state=0 -> motion_ended. Never asserts a real passage.
    _deps.server->on("/api/csi/selftest/edge", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) {
            request->send(503, "text/plain", "CSI not available");
            return;
        }
        bool enter = true;
        if (request->hasParam("state")) enter = request->getParam("state")->value() != "0";
        _deps.csiService->emitTestEdge(enter);
        request->send(202, "text/plain", enter ? "selftest edge queued: motion_started"
                                               : "selftest edge queued: motion_ended");
    });

    // POST /api/csi/reconnect — force WiFi.reconnect() (useful if RSSI dropped)
    _deps.server->on("/api/csi/reconnect", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        if (_deps.csiService == nullptr) {
            request->send(503, "text/plain", "CSI not available");
            return;
        }
        _deps.csiService->forceReconnect();
        request->send(200, "text/plain", "Reconnect requested");
    });

    // POST starts an asynchronous AP scan. CSI capture is suspended while the
    // radio hops across channels; GET polls status/results. No BSSID is exposed.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/wifi/scan"), HTTP_POST,
        [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        CSIService* csi = _deps.csiService;
        if (csi == nullptr || !csi->isActive()) {
            request->send(503, "application/json", "{\"status\":\"failed\",\"reason\":\"csi_inactive\"}");
            return;
        }

        JsonDocument doc;
        if (csi->getWifiScanState() == WifiScanState::RUNNING) {
            doc["status"] = "running";
            doc["elapsed_ms"] = csi->getWifiScanElapsedMs();
            sendJsonBuffered(request, doc);
            return;
        }
        if (csi->getRuntimeOperation() == RuntimeOperation::OTA) {
            request->send(409, "application/json",
                          "{\"status\":\"busy\",\"reason\":\"ota_in_progress\"}");
            return;
        }
        if (csi->isSiteLearning()) {
            request->send(409, "application/json",
                          "{\"status\":\"busy\",\"reason\":\"site_learning_active\"}");
            return;
        }
        if (csi->isCalibrating()) {
            request->send(409, "application/json",
                          "{\"status\":\"busy\",\"reason\":\"calibration_active\"}");
            return;
        }
        WifiScanStartResult startResult = csi->startWifiScan();
        if (startResult == WifiScanStartResult::BUSY) {
            const char* reason = "operation_in_progress";
            RuntimeOperation operation = csi->getRuntimeOperation();
            if (csi->getRuntimeOperation() == RuntimeOperation::OTA || operation == RuntimeOperation::OTA) {
                reason = "ota_in_progress";
            } else if (csi->isSiteLearning()) {
                reason = "site_learning_active";
            } else if (csi->isCalibrating()) {
                reason = "calibration_active";
            } else if (operation == RuntimeOperation::WIFI_SCAN) {
                reason = "wifi_scan_active";
            }
            doc["status"] = "busy";
            doc["reason"] = reason;
            sendJsonBuffered(request, doc, 409);
            return;
        }
        if (startResult == WifiScanStartResult::FAILED) {
            request->send(500, "application/json", "{\"status\":\"failed\",\"reason\":\"scan_start_failed\"}");
            return;
        }
        doc["status"] = "running";
        doc["disrupts_csi"] = true;
        String body;
        serializeJson(doc, body);
        request->send(202, "application/json", body);
    });

    _deps.server->on(AsyncURIMatcher::exact("/api/csi/wifi/scan"), HTTP_GET,
        [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        CSIService* csi = _deps.csiService;
        if (csi == nullptr) {
            request->send(503, "application/json", "{\"status\":\"failed\",\"reason\":\"csi_unavailable\"}");
            return;
        }

        WifiScanState state = csi->getWifiScanState();
        JsonDocument doc;
        doc["status"] = wifiScanStateText(state);
        doc["disrupts_csi"] = true;
        doc["capture_active"] = csi->isWifiCaptureActive();
        doc["max_results"] = WifiScanResults::CAPACITY;
        if (state == WifiScanState::RUNNING) {
            doc["elapsed_ms"] = csi->getWifiScanElapsedMs();
        } else {
            doc["duration_ms"] = csi->getWifiScanDurationMs();
            WifiScanFailureReason reason = csi->getWifiScanFailureReason();
            if (reason != WifiScanFailureReason::NONE) {
                doc["reason"] = wifiScanFailureText(reason);
            }
        }
        if (state == WifiScanState::READY) {
            WifiScanNetwork found[WifiScanResults::CAPACITY];
            uint8_t count = csi->copyWifiScanResults(found, WifiScanResults::CAPACITY);
            doc["count"] = count;
            JsonArray networks = doc["networks"].to<JsonArray>();
            for (uint8_t i = 0; i < count; i++) {
                JsonObject item = networks.add<JsonObject>();
                item["ssid"] = found[i].ssid;
                item["rssi"] = found[i].rssi;
                item["channel"] = found[i].channel;
                item["auth_mode"] = found[i].authMode;
                item["security"] = wifiAuthText(found[i].authMode);
                item["secure"] = found[i].authMode != 0;
                item["current"] = found[i].current;
            }
        }
        sendJsonBuffered(request, doc);
    });

    // GET /api/csi/wifi — returns configured SSID (never the password)
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/wifi"), HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        JsonDocument doc;
        const SystemConfig& cfg = _deps.configManager->getConfig();
        bool custom = (cfg.csi_ssid[0] != '\0');
        doc["ssid"]    = custom ? cfg.csi_ssid : CSI_WIFI_SSID;
        doc["custom"]  = custom;
        doc["has_pass"] = custom ? (cfg.csi_pass[0] != '\0') : (String(CSI_WIFI_PASS).length() > 0);
        String resp; serializeJson(doc, resp);
        request->send(200, "application/json", resp);
    });

    // POST /api/csi/wifi — save runtime SSID/pass to NVS (requires reboot to apply)
    // Body: ssid=...&pass=... [&clear_pass=1] OR reset=1 (compile-time fallback)
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/wifi"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        SystemConfig& cfg = _deps.configManager->getConfig();
        if (request->hasParam("reset", true) && request->getParam("reset", true)->value() == "1") {
            cfg.csi_ssid[0] = '\0';
            cfg.csi_pass[0] = '\0';
            _deps.configManager->save();
            request->send(200, "application/json", "{\"saved\":true,\"reboot_required\":true,\"reset\":true}");
            return;
        }
        if (!request->hasParam("ssid", true)) {
            request->send(400, "text/plain", "missing ssid");
            return;
        }
        String ssid = request->getParam("ssid", true)->value();
        if (ssid.length() == 0 || ssid.length() >= sizeof(cfg.csi_ssid)) {
            request->send(400, "text/plain", "ssid length 1-32");
            return;
        }
        String pass = request->hasParam("pass", true) ? request->getParam("pass", true)->value() : "";
        if (pass.length() >= sizeof(cfg.csi_pass)) {
            request->send(400, "text/plain", "pass length 0-64");
            return;
        }
        bool clearPass = request->hasParam("clear_pass", true) &&
                         request->getParam("clear_pass", true)->value() == "1";
        strncpy(cfg.csi_ssid, ssid.c_str(), sizeof(cfg.csi_ssid) - 1);
        cfg.csi_ssid[sizeof(cfg.csi_ssid) - 1] = '\0';
        // Empty password means "keep existing" as documented by the GUI.
        // Open networks use explicit clear_pass=1, avoiding an accidental
        // credential wipe when an operator edits only the SSID field.
        if (clearPass) {
            cfg.csi_pass[0] = '\0';
        } else if (pass.length() > 0) {
            strncpy(cfg.csi_pass, pass.c_str(), sizeof(cfg.csi_pass) - 1);
            cfg.csi_pass[sizeof(cfg.csi_pass) - 1] = '\0';
        }
        _deps.configManager->save();
        request->send(200, "application/json", "{\"saved\":true,\"reboot_required\":true}");
    });

    // POST — update runtime config (any subset of params accepted)
    // Register as an exact match only: the AsyncWebServer default matcher is
    // backward-compatible and would otherwise also catch /api/csi/<action>.
    _deps.server->on(AsyncURIMatcher::exact("/api/csi"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        bool needsRestart = false;
        bool changed = false;

        if (request->hasParam("enabled")) {
            bool en = request->getParam("enabled")->value() == "1";
            if (en != _deps.config->csi_enabled) {
                _deps.config->csi_enabled = en;
                _deps.preferences->putBool("csi_en", en);
                needsRestart = true;  // begin()/teardown WiFi requires restart
                changed = true;
            }
        }

        if (request->hasParam("threshold")) {
            float thr = request->getParam("threshold")->value().toFloat();
            if (thr >= 0.001f && thr <= 100.0f) {
                _deps.config->csi_threshold = thr;
                _deps.preferences->putFloat("csi_thr", thr);
                if (_deps.csiService) _deps.csiService->setThreshold(thr);
                changed = true;
            }
        }

        // v5.3.2-dev: NBVI subcarrier auto-selection toggle. setNbviEnabled()
        // existed since csi5 but was never reachable over the API — needed to
        // A/B test whether NBVI's "most stable subcarriers" pick suppresses
        // motion sensitivity on strong links. Runtime-only (not persisted).
        if (request->hasParam("nbvi")) {
            bool en = request->getParam("nbvi")->value() == "1";
            if (_deps.csiService) { _deps.csiService->setNbviEnabled(en); changed = true; }
        }

        // #13: adaptive-threshold quantile. Accepts a fraction (0.95/0.99) or a
        // whole percent (95/99). Persisted. Strict parse — toFloat() returns 0
        // for garbage (e.g. a decimal comma), which the setter clamp would turn
        // into a persisted P50; invalid input is ignored like hysteresis below.
        if (request->hasParam("adaptive_pct") && _deps.csiService) {
            float p;
            if (csiParseAdaptivePercentile(request->getParam("adaptive_pct")->value().c_str(), &p)) {
                _deps.csiService->setAdaptivePercentile(p);
                _deps.preferences->putFloat("csi_adapt_pct", _deps.csiService->getAdaptivePercentile());
                changed = true;
            }
        }

        if (request->hasParam("hysteresis")) {
            float hys = request->getParam("hysteresis")->value().toFloat();
            if (hys >= 0.1f && hys <= 0.99f) {
                _deps.config->csi_hysteresis = hys;
                _deps.preferences->putFloat("csi_hyst", hys);
                if (_deps.csiService) _deps.csiService->setHysteresis(hys);
                changed = true;
            }
        }

        if (request->hasParam("window")) {
            int w = request->getParam("window")->value().toInt();
            if (w >= 10 && w <= 200) {
                _deps.config->csi_window = (uint16_t)w;
                _deps.preferences->putUShort("csi_win", (uint16_t)w);
                if (_deps.csiService) _deps.csiService->setWindowSize((uint16_t)w);
                changed = true;
            }
        }

        if (request->hasParam("publish_ms")) {
            int p = request->getParam("publish_ms")->value().toInt();
            if (p >= 100 && p <= 60000) {
                _deps.config->csi_publish_ms = (uint16_t)p;
                _deps.preferences->putUShort("csi_pubms", (uint16_t)p);
                if (_deps.csiService) _deps.csiService->setPublishInterval((uint32_t)p);
                changed = true;
            }
        }

        // Traffic generator tuning — port, ICMP mode, PPS
        if (request->hasParam("traffic_port")) {
            int p = request->getParam("traffic_port")->value().toInt();
            if (p >= 1 && p <= 65535) {
                _deps.preferences->putUShort("csi_tport", (uint16_t)p);
                if (_deps.csiService) _deps.csiService->setTrafficPort((uint16_t)p);
                changed = true;
            }
        }
        if (request->hasParam("traffic_icmp")) {
            bool icmp = request->getParam("traffic_icmp")->value() == "1";
            _deps.preferences->putBool("csi_ticmp", icmp);
            if (_deps.csiService) _deps.csiService->setTrafficICMP(icmp);
            changed = true;
        }
        if (request->hasParam("traffic_pps")) {
            int pps = request->getParam("traffic_pps")->value().toInt();
            if (pps >= 10 && pps <= 500) {
                _deps.preferences->putUInt("csi_tpps", (uint32_t)pps);
                if (_deps.csiService) _deps.csiService->setTrafficRate((uint32_t)pps);
                changed = true;
            }
        }

        // csi9: ML MLP toggle + threshold — runtime + NVS persist
        if (request->hasParam("ml_enabled")) {
            bool en = request->getParam("ml_enabled")->value() == "1";
            _deps.preferences->putBool("csi_ml_en", en);
            if (_deps.csiService) _deps.csiService->setMlEnabled(en);
            changed = true;
        }
        if (request->hasParam("ml_threshold")) {
            float thr = request->getParam("ml_threshold")->value().toFloat();
            if (thr >= 0.05f && thr <= 0.95f) {
                _deps.preferences->putFloat("csi_ml_thr", thr);
                if (_deps.csiService) _deps.csiService->setMlThreshold(thr);
                changed = true;
            }
        }

        // Fusion enable/disable — takes effect immediately (no restart needed)
        if (request->hasParam("fusion_enabled")) {
            bool en = request->getParam("fusion_enabled")->value() == "1";
            if (en != _deps.config->fusion_enabled) {
                _deps.config->fusion_enabled = en;
                _deps.preferences->putBool("fus_en", en);
                if (!en) {
                    _deps.securityMonitor->setCSISource(nullptr);
                } else if (_deps.csiService && _deps.csiService->isActive()) {
                    _deps.securityMonitor->setCSISource(_deps.csiService);
                }
                changed = true;
            }
        }

        JsonDocument doc;
        doc["ok"] = changed;
        doc["needs_restart"] = needsRestart;
        sendJsonBuffered(request, doc);
    });

#else
    // No-CSI build — stubs so GUI can detect "not compiled in"
    _deps.server->on("/api/csi", HTTP_GET, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        request->send(200, "application/json",
                      "{\"compiled\":false,\"enabled\":false,\"active\":false}");
    });
    _deps.server->on("/api/csi", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuthBasic(request)) return;
        request->send(503, "text/plain", "CSI not compiled into this firmware");
    });
#endif
}

} // namespace WebRoutes
#endif // LITE_BUILD
