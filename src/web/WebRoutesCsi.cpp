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

namespace WebRoutes {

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
            doc["coverage_pct"] = _deps.csiService->getCoveragePct();
            doc["ready"]       = _deps.csiService->isCoverageReady();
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
    }, NULL, captureSlabBody);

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
        doc["bssid"]   = String(cfg.csi_bssid);   // "" = no pin
        doc["channel"] = cfg.csi_channel;         // 0 = auto
        String resp; serializeJson(doc, resp);
        request->send(200, "application/json", resp);
    });

    // POST /api/csi/wifi — save runtime SSID/pass/AP pin to NVS (requires reboot to apply)
    // Body: ssid=...&pass=... [&clear_pass=1] [&bssid=..&channel=..] OR bssid/channel only OR reset=1
    _deps.server->on(AsyncURIMatcher::exact("/api/csi/wifi"), HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!checkAuth(request)) return;
        SystemConfig& cfg = _deps.configManager->getConfig();
        if (request->hasParam("reset", true) && request->getParam("reset", true)->value() == "1") {
            cfg.csi_ssid[0] = '\0';
            cfg.csi_pass[0] = '\0';
            cfg.csi_bssid[0] = '\0';  // pin belongs to the custom AP
            cfg.csi_channel = 0;
            _deps.configManager->save();
            request->send(200, "application/json", "{\"saved\":true,\"reboot_required\":true,\"reset\":true}");
            return;
        }
        // Optional AP pin (applied at boot): bssid="" clears, channel 0 = auto.
        // Validated up front so a bad pin never causes a partial save.
        const bool hasBssid = request->hasParam("bssid", true);
        const bool hasChan  = request->hasParam("channel", true);
        const bool hasSsid  = request->hasParam("ssid", true);
        String bssidIn = hasBssid ? request->getParam("bssid", true)->value() : "";
        String chanIn  = hasChan  ? request->getParam("channel", true)->value() : "";
        ApPinInput pin;
        if (!apValidatePinInput(hasBssid ? bssidIn.c_str() : nullptr,
                                hasChan ? chanIn.c_str() : nullptr, pin)) {
            request->send(400, "text/plain", "invalid bssid or channel");
            return;
        }
        if (!hasSsid && (hasBssid || hasChan)) {
            // Pin-only update: SSID/password untouched.
            if (pin.setBssid) {
                strncpy(cfg.csi_bssid, pin.bssid, sizeof(cfg.csi_bssid) - 1);
                cfg.csi_bssid[sizeof(cfg.csi_bssid) - 1] = '\0';
            }
            if (pin.setChannel) cfg.csi_channel = pin.channel;
            _deps.configManager->save();
            JsonDocument rd;
            rd["saved"] = true;
            rd["reboot_required"] = true;
            rd["bssid"] = String(cfg.csi_bssid);
            rd["channel"] = cfg.csi_channel;
            String rs; serializeJson(rd, rs);
            request->send(200, "application/json", rs);
            return;
        }
        if (!hasSsid) {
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
        if (pin.setBssid) {
            strncpy(cfg.csi_bssid, pin.bssid, sizeof(cfg.csi_bssid) - 1);
            cfg.csi_bssid[sizeof(cfg.csi_bssid) - 1] = '\0';
        }
        if (pin.setChannel) cfg.csi_channel = pin.channel;
        _deps.configManager->save();
        JsonDocument rd;
        rd["saved"] = true;
        rd["reboot_required"] = true;
        rd["bssid"] = String(cfg.csi_bssid);
        rd["channel"] = cfg.csi_channel;
        String rs; serializeJson(rd, rs);
        request->send(200, "application/json", rs);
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
