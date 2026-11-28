#ifndef LITE_BUILD
#include "WebRoutes.h"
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
#include "WebRoutesInternal.h"

// RTC_NOINIT ringy (definice v main.cpp) - jen extern, nesahat na definici.
extern HeapWatermarkRtcRing g_heapWmRing;
extern HeapWatermarkRtcRing g_heapWmPrevBoot;
extern bool g_heapWmPrevBootValid;

namespace WebRoutes {

bool coredumpPresent(size_t* size) {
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

    _deps.server->on(AsyncURIMatcher::exact("/api/events"), HTTP_GET, [](AsyncWebServerRequest *request) {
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
                    String subnetIn = request->hasParam("subnet") ? request->getParam("subnet")->value() : String();
                    String dnsIn = request->hasParam("dns") ? request->getParam("dns")->value() : String();
                    // Překlep v adrese = zařízení po rebootu nedostupné po síti.
                    if (!configIpv4Valid(ip.c_str()) || !configIpv4Valid(gw.c_str()) ||
                        !configImportIpv4OrEmptyValid(subnetIn.c_str()) ||
                        !configImportIpv4OrEmptyValid(dnsIn.c_str())) {
                        request->send(400, "text/plain", "Invalid IPv4 address");
                        return;
                    }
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
        doc["progmem_bytes"] = index_html_gz_len;  // gzip velikost vestavene kopie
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

} // namespace WebRoutes
#endif // LITE_BUILD
