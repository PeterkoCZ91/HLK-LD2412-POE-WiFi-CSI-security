# :shield: POE-2412-WiFi-CSI Security :satellite:

[![PlatformIO](https://img.shields.io/badge/PlatformIO-ESP32-orange?logo=platformio)](https://platformio.org/)
[![ESP32](https://img.shields.io/badge/MCU-ESP32--WROOM--32-blue?logo=espressif)](https://www.espressif.com/)
[![License](https://img.shields.io/badge/License-GPL--3.0-blue)](LICENSE)
[![Version](https://img.shields.io/badge/Version-5.8.4-blue)]()
[![Discussions](https://img.shields.io/badge/GitHub-Discussions-purple?logo=github)](https://github.com/PeterkoCZ91/HLK-LD2412-POE-WiFi-CSI-security/discussions)

**Dual-sensor intrusion detection system** — ESP32 + HLK-LD2412 24 GHz mmWave radar + **WiFi CSI (Channel State Information) passive motion detection** over **wired Ethernet with Power over Ethernet**. Full alarm state machine, zone management, Home Assistant integration, Telegram bot, and a dark-mode web dashboard. No cloud required.

WiFi CSI detection algorithms based on [ESPectre](https://github.com/francescopace/espectre) by Francesco Pace (GPLv3).

> [!NOTE]
> **v5.8.4** — first public release since 5.7.2, rolling up the internal soak builds 5.7.4 and 5.8.0–5.8.3. **Security:** CSRF protection for every state-changing request (`Origin` must match `Host`, else `403`; curl/Home Assistant without `Origin` are unaffected), the live SSE stream `/events` now requires Basic auth (`sse_auth`, on by default), and stricter input validation on auth/network/security/zones/`mqtt_id`. **Reliability:** OTA rollback actually works now (the Arduino core used to mark every new image valid before `setup()`; a new image is now confirmed only after 60 s of real health and rolls back on its own otherwise), **boot-loop protection** with a safe mode after 3 quick restarts and a rollback after 6 (`/api/health` → `boot_loop{}`), Pull OTA no longer wedges into a Task WDT on a stalled download, a wrap-safe MQTT publish age in the Dead Man's Switch (it forced a reconnect on every pass), the MQTT offline buffer finally holds alarm events (slot 200 B → 1 KB), correct EU/US/AU daylight-saving rules for the time-zone presets, and `reboot_inhibit` defaults to OFF. **Concurrency:** cooperative radar-task pause instead of `vTaskSuspend()`, a mutex around `PubSubClient`, the web server starts only after all services. **New:** CSI Wi-Fi joins the **strongest AP** of a multi-AP SSID, with an optional BSSID/channel pin (`/api/csi/wifi`) and an automatic fallback when the pin is wrong; unique default hostname and MQTT id per device; git build id in `/api/health` and `/api/version`; gzip-embedded dashboard (−98 kB flash, which matters on the 4 MB Olimex board); AsyncTCP 3.6.1 / ESPAsyncWebServer 3.12.1. The exact 5.8.4 build soaked 25–62 h on three nodes (8 MB, 4 MB Olimex, remote 8 MB lab unit) with no restarts, no MQTT publish failures and a flat heap. See [CHANGELOG](CHANGELOG.md#584---2026-11-28).

> [!TIP]
> **v5.7.2** — a senior embedded-systems audit against v5.7.1 found and fixed 15 issues: four critical crash paths (uninitialized `RadarData` triggering false sabotage alarms off garbage stack memory, a heap use-after-free in `CSIService::setWindowSize()`, a FreeRTOS task-handle use-after-free in the CSI traffic generator, and `LD2412Service` holding its mutex 2.5s during radar recovery, starving every reader), plus SSE/web-admission starvation, an unmutexed concurrent MQTT publish path, a data race on a live-read zone vector, a permanent radar latch-off on transient dropouts, wasted SSE broadcast allocations with zero clients, an OOM risk and missing CSV-injection sanitization in the events export, excess file reopens in `EventLog`, a `millis()` overflow in the Dead Man's Switch (~30 days uptime), hidden struct padding corrupting a model's CRC32, truncated peer IDs, and missing atomics on a couple of cross-task flags. All 412 native tests pass. Also adds a second supported board, the Olimex ESP32-PoE-EA (`esp32_poe_csi_4mb` env) — see [Board variant: Olimex ESP32-PoE-EA](#board-variant-olimex-esp32-poe-ea) — and closes a security gap found while bringing it up: the dashboard/API was fully reachable (state-changing requests included) over the passive-sensor WiFi radio, not just Ethernet; `GET` still works there on purpose (a real fallback when Ethernet is down), but arm/disarm, config changes and OTA are now refused over WiFi with `403`. A same-day follow-up self-audit then found the direct HTTP firmware-upload route (`/api/update`) had its own raw auth check that bypassed both this gate and the brute-force lockout — also fixed and verified live. A second independent follow-up audit found 8 more issues (1 high, 7 medium): radar data going stale-but-still-"valid" after a disconnect, auto-arm ignoring CSI-only presence, a UART ownership race during radar recovery, a CSI command slot that could wedge permanently busy, two config-snapshot NVS type mismatches, snapshot restore silently ignoring write failures, a dashboard-upload race that could corrupt the live UI file, and a Pull-OTA URL check that a crafted DNS name could bypass — all fixed and verified (live on hardware where applicable), 417/417 native tests green. See [CHANGELOG](CHANGELOG.md#572---2026-09-22) for the full detail on every finding.

> [!TIP]
> **v5.7.1** — fixes a use-after-free in the vendored AsyncTCP library's connection-abort path (upstream [ESP32Async/AsyncTCP#118](https://github.com/ESP32Async/AsyncTCP/pull/118)) that this firmware's web admission policy hit directly: rejecting a connection under concurrent HTTP/SSE load could free an `AsyncClient` while a queued async-TCP event still referenced it, crashing the node (`oom_gate` reset, panic, or a watchdog reset, depending on timing). The bundled AsyncTCP is bumped from the pre-fix v3.4.10 to v3.5.0. Also trims several temporary allocations out of `/api/health` (fewer `String` copies, raw-JSON `reset_history` instead of double-escaped), recalibrates the web admission heap floor against the node's real ~32 kB steady-state free heap, and adds an on-device CSI/ML feedback loop (`POST /api/csi/feedback`, paginated export) for false-alarm labeling. Verified with a hardware MQTT alarm-router test, ~3.6 h of bounded HTTP/SSE load across five concurrency/SSE combinations, and a clean 24-hour quiet soak (1434 samples, zero reboots) on the fixed build — parity with the 5.7.0 validation bar. See [CHANGELOG](CHANGELOG.md#571---2026-09-08).

> [!TIP]
> **v5.7.0** — reliability release, driven by a multi-day field soak. Three defects that only a long run exposes: (1) every heap decision read `MALLOC_CAP_INTERNAL`, which also counts a leftover IRAM-only region that `malloc()` / `operator new` can never obtain — the figures ran ~41 kB high, so the dev7 **web low-heap gate could never close** (`close_count: 0` across nine OOM deaths); all heap now reads the byte-addressable `MALLOC_CAP_8BIT`, with both capabilities reported side by side in `/api/health` → `heap{}`. (2) A single **sleeping dashboard tab held ~48 kB** in its SSE queue — `AsyncEventSource` bounds that queue by message *count*, and the `SSE_MAX_QUEUED_MESSAGES=8` override was a dead define (PlatformIO `build_flags` **replace** an inherited list instead of extending it); now bounded, with a send-site backlog gate and `sse{}` counters. (3) **MQTT was leaving over the weak CSI WiFi radio instead of Ethernet** — on a flat LAN the WiFi STA outranks Ethernet on lwIP `route_prio` and silently takes the default route, so alarm delivery shared the fate of the sensor radio; the new `EthDefaultNetifPolicy` re-asserts Ethernet periodically and forces an MQTT reconnect only on a genuine routing change, never on a link flap (`/api/health` → `ethernet.route{}`). Plus self-reported outage alerts after a dirty boot, a selectable P95/P99 adaptive CSI percentile, an Ethernet flap-rate counter, CSI starvation gating and runtime webhook provisioning (`/api/notifications/config`). Validated on a seven-day field soak (177 h, zero reboots); 376/376 native tests, all five shipped builds green. See [CHANGELOG](CHANGELOG.md#570---2026-08-31).

> [!TIP]
> **v5.6.0** — placement-awareness, fusion explainability and a concurrency/persistence hardening pass. CSI health surfaces **sensor-placement warnings** (`rssi_too_strong` when the node is near-field enough to saturate detection, `rssi_too_weak` when the link is too faint). A **live fusion explainability panel** in the dashboard shows per-modality radar/CSI/ML bars, a confidence gauge and a plain-language reason. Fixes a cluster of race/atomicity issues: the CSI **model-import** and **continuous-EMA** writes are now serialized on the `csi_proc` worker (no torn `_active` / spurious `STORE_FAILED`), and **`/api/config/import` is now all-or-nothing** (rolls back on a mid-sequence NVS failure instead of leaving a half-written auth/network state). Validated across a multi-day dual-node soak (32 h+ armed on production, zero triggers/crashes); 240/240 native tests, all five shipped builds green. See [CHANGELOG](CHANGELOG.md#560---2026-08-01).

> [!TIP]
> **v5.5.0** — fusion liveness and HA explainability: passive cross-modal radar↔CSI desync health reporting, an opt-in low-confidence corroboration window before the unchanged alarm FSM, retained per-alarm reason/contributor JSON for Home Assistant, and tested `Empty`/`Home`/`Paranoid` security presets over API, MQTT and HA select. 228/228 native tests; all five shipped firmware environments verified. See [CHANGELOG](CHANGELOG.md#550---2026-07-28).

> [!TIP]
> **v5.4.1** — reliability-first release. A **core-dump read-out API** (`GET /api/coredump` + `/download` + `POST /api/coredump/erase`) turned three previously undiagnosable field crashes into same-day fixes; adds **system-log persistence across panic/reset** and an **ML-saturation guard** (`ml_saturated`). Lands the full reliability roadmap: model-lifecycle correctness (atomic `clear_model`/rollback, BSSID-gated candidate apply) and disarm-PIN hardening (Release A); a **single runtime operation coordinator** with unified status (`GET /api/operation/status`, retained `security/<device>/system/operation`, HA sensor) that serializes OTA / WiFi scan / calibration / site-learning and fails closed on conflict (Release B); and security hardening — **central log/export secret redaction** and **per-service TLS trust management** (write-only CA PEM in NVS via `/api/{ota,mqtt,telegram,discord,webhook}/trust`, every HTTPS client fail-closed) (Release C). Plus a **nearby-WiFi scan** in the CSI dashboard (`POST /api/csi/wifi/scan`). Validated across a multi-day lab soak; 213/213 native tests. See [CHANGELOG](CHANGELOG.md#541-poe-wifi---2026-07-27).

> [!TIP]
> **v5.4.0** — link-relative CSI threshold floor: the old fixed 0.005 floor sat above real walking peaks on strong WiFi links, masking motion by design. The threshold now floors at 3× the link's own learned quiet baseline instead, and the adaptive P95 estimate can lower the effective threshold instead of only raising it. Also fixes ML motion votes saturating on packet-starved links, corrects the alarm forensic `var_ratio` to divide by the effective (not the legacy static) threshold, and switches the CSI traffic generator's default target from UDP:7 to ICMP (some ISP routers throttle UDP:7 as a DDoS heuristic). Adds a runtime NBVI toggle (`POST /api/csi?nbvi=0|1`) and a planned-maintenance MQTT signal so HA can tell a planned reboot/OTA from a real offline/tamper event. See [CHANGELOG](CHANGELOG.md#540-poe-wifi---2026-07-15).
>
> **v5.3.1** — first-night fixes for the v5.3.0 diagnostic event ring: `HEALTH_CHANGE` events are now debounced (a boundary-oscillating `packet_rate_unstable` flag no longer floods the 256-slot event ring and evicts real motion edges), and health is now evaluated even when the CSI window is empty, so a starved link is reported instead of logging nothing. See [CHANGELOG](CHANGELOG.md).
>
> **v5.3.0** — CSI diagnostics (P1): five read-only forensics features that answer *"why didn't the alarm fire?"* without external second-by-second logging. **Decision trace** (`/api/csi/decision`) explains the last motion verdict; **health reasons** (`/api/csi/health`) tell a quiet room from a starved link (motion=false ≠ healthy); a **RAM event ring** (`/api/csi/events`) keeps the last 256 edges/spikes/disagreements; **shadow evaluation** (`/api/csi/shadow`) runs a candidate model in parallel with **no alarm effect** so it can be watched 24–72 h before apply; and **model export/import** (`/api/csi/site_model/export|import`) moves a validated model between nodes (import lands as candidate only). See [CHANGELOG](CHANGELOG.md).
>
> **v5.2.0** — CSI site-model lifecycle: long-term site learning now finalizes to a **candidate** instead of auto-activating — review it, then `apply` (keeps the old model for one-click `rollback`). New `/api/csi/site_model/*` API + dashboard panel + quality report (p50–p99, clamp reason). Plus three hardening features: a **pre-arm health self-test** (warns if you arm into a blind state — radar/CSI/model/clock/MQTT), **CSI-side tamper detection** (packet collapse / frozen capture, not just radar), and a **confidence fingerprint** on every logged event (which sensors fired it, how confident). See [CHANGELOG](CHANGELOG.md).
>
> **v5.1.0** — ESP-IDF 5.5 / Arduino 3.x migration: the firmware now builds on the community pioarduino platform (Arduino-ESP32 3.3.9 / ESP-IDF 5.5.4) via the new `esp32_poe_csi_idf5` env **alongside** the legacy espressif32@6.9.0 stack, with platform code guarded by `ESP_ARDUINO_VERSION_MAJOR`. Ships a batch of fusion/MQTT/radar-recovery fixes hardened on a live CSI-only node (stale-CSI fusion gate, radar un-veto & recovery give-up latch, MQTT fail-fast on half-open sockets, change-gated CSI telemetry, SSE queue cap) plus a stdlib-only `tools/smoke_test.py`. See [CHANGELOG](CHANGELOG.md).
>
> **v5.0.17** — dashboard organization: the Basic tab now opens as a short overview on radar units too (expert radar fields — gate min/max, hold time, diagnostics, BT warning, calibration — collapsed into a new "Advanced radar configuration" section), input placeholders are localized (cs/en), and CSI metric labels lead with a human description ("Overall motion score (composite)", "Signal variance", "Motion exit threshold"). See [CHANGELOG](CHANGELOG.md).
>
> **v5.0.7** — quick wins: new [`/metrics` Prometheus endpoint](#prometheus-metrics) for Grafana dashboards, per-IP brute-force lockout on web auth (`429` + exponential backoff), first automated unit tests (`pio test -e native`) and cppcheck static analysis in CI. See [CHANGELOG](CHANGELOG.md).
>
> **v5.0.6** — OTA field-service hardening: guarded Pull OTA with **enforced** MD5 integrity (fixes a call-order bug where the hash was never actually verified), redirects no longer followed (SSRF/token-leak guard), shared OTA runtime owner/watchdog cleanup, espota maintenance window status, and a safe deploy helper with target identity checks. See [docs/OTA_OPERATIONS.md](docs/OTA_OPERATIONS.md) before flashing unattended devices.

---

## Table of Contents

- [In 3 Points](#in-3-points)
- [What You Need](#what-you-need)
- [Quick Start](#quick-start) (~10 min)
- [First Boot & Sensor Verification](docs/FIRST_BOOT.md)
- [Why Dual Sensor?](#why-dual-sensor)
- [Who Is This For](#who-is-this-for)
- [How It Works](#how-it-works)
- [Features](#features)
- [System Architecture](#system-architecture)
- [Web Dashboard](#web-dashboard)
- [Telegram Bot](#telegram-bot)
- [API Reference](#api-reference)
- [Prometheus Metrics](#prometheus-metrics)
- [Differences from WiFi / POE Variants](#differences-from-wifi--poe-variants)
- [Sensor Firmware Quirks](#sensor-firmware-quirks)
- [Known Issues & Limitations](#known-issues--limitations)
- [Troubleshooting](#troubleshooting)
- [OTA Operations](docs/OTA_OPERATIONS.md)
- [Roadmap](#roadmap)
- [FAQ](#faq)
- [Development History](#development-history)
- [Acknowledgments](#acknowledgments)
- [Development & Testing](#development--testing)
- [Contributing](#contributing)
- [License](#license)

---

## In 3 Points

1. **It's a security system with dual-sensor fusion, not a smart home gadget.** mmWave radar for active detection, WiFi CSI for passive environmental sensing. Two independent physics principles — harder to defeat than either alone.
2. **It runs over Ethernet.** WiFi is used purely as a CSI sensor (passive signal analysis). Network connectivity, MQTT, OTA — all wired via PoE. The dashboard/API is technically reachable over the CSI WiFi radio too (it's not a separate physically-isolated network), but since v5.7.2 anything that changes state (arm/disarm, config, OTA) is refused over it — an attacker in WiFi range can observe telemetry, never control the device.
3. **It's battle-tested.** Forked from the WiFi variant (50+ versions, 13 security bugs found and fixed through formal audit). CSI algorithms ported from ESPectre with production-grade filtering.

---

## What You Need

### Hardware

| Part | Description | ~Cost |
|------|-------------|-------|
| Prokyber ESP32-STICK-PoE-P | ESP32 + LAN8720A RMII Ethernet, active PoE | ~$15--25 |
| HLK-LD2412 | 24 GHz FMCW mmWave radar (UART) | $4--6 |
| PoE switch or injector | 802.3af/at compliant | $15--30 (or existing) |
| Ethernet cable | Cat5e or better | $1--5 |
| WiFi access point | 2.4 GHz **802.11n** AP in range (for CSI capture — **see [AP requirements](#wifi-access-point-requirements-for-csi) below**) | Existing |
| **Total** | | **~$35--65** |

> Any ESP32 board with LAN8720A RMII Ethernet should work with pin adjustments in `platformio.ini`. The Prokyber ESP32-STICK-PoE-P is the tested reference board. **Note:** some units have been seen with 8 MB flash instead of the listed 16 MB — verify before flashing (see [Build and flash](#-quick-start) / the `esp32_poe_csi_8mb` build variant).

#### Board variant: Olimex ESP32-PoE-EA

The [Olimex ESP32-PoE-EA](https://www.olimex.com/Products/IoT/ESP32/ESP32-PoE/) is a second supported board (`[env:esp32_poe_csi_4mb]`), useful if you want the external-antenna WiFi ("-EA" = External Antenna, ESP32-WROOM-32UE + U.FL connector) for a stronger CSI signal. Differences from the Prokyber reference board:

- **4 MB flash only** — a tight partition layout (`partitions_4mb.csv`). Little headroom for future growth on this variant specifically.
- **PHY power-gate on GPIO12** — Olimex's LAN8720A needs its power/reset pin driven (unlike Prokyber's board, which has no such pin). Without it, every MDIO read fails with a misleading `wrong chip ID` error that looks like a wiring problem but isn't — the chip is just unpowered. Already handled by `ETH_PHY_POWER=12` + `ETH_PHY_ADDR=0` in this env; if you're porting to yet another LAN8720A board that hits the same error, check for a power-gate pin before assuming a pinout mismatch.
- **microSD**: this board has a slot (SD_MMC on GPIO 14/15/2), but it's **not wired up in firmware** — tried and reverted 2026-09-22 (pushed flash past budget; GPIO2 also collides with Prokyber's status-LED pin).
- **Ethernet link flapping is a known, still-unresolved issue on at least one test unit** (`[ETH] Link DOWN`/`Link UP` in the serial log, `/api/health`'s `ethernet.flap.count`/`down_permille` climbing — the RJ45's own link LED stays lit throughout, so a visual check won't catch it). Tried and ruled out on that unit: five different power sources (PC USB, powered hub, power bank, 67W USB-PD adapter, real PoE — all still flapped) and one cable swap (looked clean for ~30s, but a full 1h soak afterward still showed 136 flaps, ~20% downtime). The firmware itself stayed rock solid through all of it (zero reboots, no coredump) — this is a link-layer/hardware issue, not a firmware crash. Still unexplored: a second cable, a different switch/injector port, the board's own RJ45 jack. Don't declare this fixed from a short observation window (anything under a few minutes is not enough).
- **No galvanic isolation between PoE and USB** ([per Olimex's own docs](https://www.olimex.com/Products/IoT/ESP32/ESP32-PoE/open-source-hardware)) — disconnect the Ethernet cable before USB-programming this board if it's currently PoE-powered.

### Software (All Free)

- [PlatformIO](https://platformio.org/) (VS Code extension or CLI)
- [Home Assistant](https://www.home-assistant.io/) (optional, for MQTT integration)
- [Telegram](https://telegram.org/) (optional, for mobile alerts)

### Required Skills

- Basic soldering (4 wires: VCC, GND, TX, RX from ESP32 to radar)
- Editing a config file (MQTT server, WiFi credentials for CSI)
- Flashing an ESP32 via USB (first time only — OTA after that)

### WiFi Access Point Requirements for CSI

The ESP32 WiFi radio is 802.11b/g/n only. The CSI driver extracts channel state from **802.11n HT LTF** training symbols — the ESP32 cannot decode pure HE (802.11ax) LTF. In practice this is not a limitation: WiFi 6 APs in 2.4 GHz mixed mode still transmit HT LTF preambles for backward compatibility with legacy clients, and the CSI pipeline picks those up regardless of whether the AP also emits HE traffic.

**What this means in practice**

- Most commodity 2.4 GHz APs work out of the box, including WiFi 5 / WiFi 6 consumer routers in default mixed-mode config — no dedicated legacy AP needed.
- The only APs that fail outright are those that emit *no* 802.11n traffic at all on 2.4 GHz (HE-only, greenfield WiFi 6, or exotic proprietary modes). These are extremely rare on consumer hardware.

**Built-in compatibility probe**

The `/api/csi` endpoint exposes a boolean field `ht_ltf_seen`. It flips to `true` on the first valid HT20 frame received after associating to the AP. The web UI surfaces this in the CSI tab as an **AP compatibility** row (OK / waiting / incompatible).

- `ht_ltf_seen = true` → AP is compatible, CSI pipeline is receiving frames.
- `ht_ltf_seen = false` for more than ~30 s with healthy RSSI → AP is not emitting parseable HT LTF; try another AP or a legacy-compat mode.

**CSI coverage gate (`coverage_pct`, `ready`)**

`GET /api/csi` also reports `coverage_pct` (0-100) and `ready`. The last 5 s are split into fifty 100 ms slots; `coverage_pct` is the share of slots that received at least one CSI packet. `ready` turns `true` at >= 70 % coverage and back to `false` below 50 % (hysteresis), and is always `false` for the first 5 s after boot, WiFi reconnect or baseline reset. While `ready = false` the motion detector does not evaluate the window: its state is frozen (it never drops to IDLE because data is missing, and starts no alarm), and the tick is counted as starved. A burst of packets followed by silence can show a high `pps` yet low `coverage_pct`; a flow below roughly 10 packets/s cannot reach 70 % and stays not ready.

**If `ht_ltf_seen = true` but `packets_received` / `pps` stays near zero**, the AP is parseable but data-frame traffic is not reaching the ESP. Most common causes, all AP-side:

- **AP Isolation / Client Isolation enabled** — blocks WiFi-to-WiFi traffic; the ESP only sees beacons, not peer data frames. Typical default on TP-Link Archer, ASUS RT, and similar consumer routers. Disable in the AP's wireless security settings.
- **Smart Connect / band steering** — pushes all other clients to 5 GHz, leaving the ESP alone on 2.4 GHz with no traffic to observe. Disable band steering or expose a dedicated 2.4 GHz-only SSID.
- **No other clients on 2.4 GHz** — bench-test scenario. Enable the built-in traffic generator (`/api/config traffic_gen=true traffic_pps=100`) or join a second client.

**Diagnosing `packets=0` — quick recipe**

1. Check `ht_ltf_seen` in `/api/csi`. True = carry on to step 3; false = AP problem, try another.
2. If stuck at false, try a 5-minute test against a known-good pre-WiFi 6 router (any TP-Link / ASUS / Netgear n-class) to confirm the ESP hardware is fine.
3. If true but `pps ≈ 0`, check AP Isolation and Smart Connect settings; enable the traffic generator as a cross-check.

### WiFi 6 APs — validated working

The CSI HW filter in this firmware is restricted to HT-LTF only (matching the reference config used by the ESPectre sister project). Earlier experimental builds enabled `lltf_en`, `stbc_htltf2_en`, and `ltf_merge_en` simultaneously, which caused the hardware callback to fire on legacy (L-LTF) preambles emitted by WiFi 6 APs in backward-compat mode — those L-LTF entries arrived at a non-HT20 length and were silently dropped by the length guard, so `packets` stayed at zero even with a perfectly valid HT-LTF stream on air.

Validated on MikroTik hAP ax lite (`wifi-qcom` package, WiFi 6 silicon) at 40-60 pps and RSSI −70 dBm — an AP previously believed to be "chipset-incompatible" and now fully functional without any AP-side changes.

---

## Quick Start

**~10 minutes from clone to working alarm.**

```bash
# 1. Clone
git clone https://github.com/PeterkoCZ91/HLK-LD2412-POE-WiFi-CSI-security.git
cd HLK-LD2412-POE-WiFi-CSI-security

# 2. Create your config files (BOTH are required — build fails without them)
cp include/secrets.h.example include/secrets.h
cp include/known_devices.h.example include/known_devices.h

# 3. Edit secrets.h — set MQTT broker and WiFi credentials for CSI
#    (see "What goes in secrets.h" table below)

# 4. Wire the radar (see pin table below) and connect ESP32 via USB

# 5. Build and flash
pio run -e esp32_poe_csi --target upload    # With WiFi CSI (16 MB flash — default)
# or
pio run -e esp32_poe_csi_8mb --target upload # With WiFi CSI on an 8 MB flash board
# or
pio run -e esp32_poe --target upload        # Radar only (no CSI)
```

> **ESP-IDF 5.5 / Arduino 3.x builds (v5.1.0).** The same source also builds on the
> community pioarduino platform (Arduino-ESP32 3.3.9 / ESP-IDF 5.5.4) via the
> `esp32_poe_csi_idf5` env (`esp32_poe_csi_idf5_8mb` for 8 MB boards), sitting **alongside**
> the default espressif32@6.9.0 stack — platform-specific code is guarded by
> `ESP_ARDUINO_VERSION_MAJOR`, so both build side by side:
> ```bash
> pio run -e esp32_poe_csi_idf5 --target upload   # WiFi CSI on the IDF 5.5 / Arduino 3.x stack
> ```

> **⚠️ Check your flash size first.** The default build targets **16 MB** flash (the
> reference board's spec). We have observed ESP32-STICK-PoE units that actually ship
> with only **8 MB** flash (and even from different flash vendors within the same
> order), despite a 16 MB listing. A 16 MB build **bootloops** on an 8 MB chip — the
> bootloader aborts with `Detected size(8192k) smaller than the size in the binary
> image header(16384k). Probe failed.` before the app ever runs.
>
> Verify the **physical** chip before flashing (the on-device `flash_size` API field
> reflects the *build header*, not the real chip, so it can't be trusted for this):
> ```bash
> esptool --port /dev/ttyUSB0 flash_id
> #   Device: 4018  → 16 MB → use  esp32_poe_csi
> #   Device: 4017  →  8 MB → use  esp32_poe_csi_8mb
> ```

### What Goes in `secrets.h`

These are compile-time defaults baked into the firmware on the **first** flash. Most of them can be changed later from the web GUI (Network & Cloud tab) without rebuilding — `secrets.h` only sets the *initial* values used until you save something through the GUI.

| Field                       | Required?         | What it does                                                                 | Editable later via GUI? |
|-----------------------------|-------------------|------------------------------------------------------------------------------|-------------------------|
| `CSI_WIFI_SSID`             | **Yes** (CSI build) | 2.4 GHz AP the ESP joins for CSI capture                                    | Yes (CSI tab → "WiFi") |
| `CSI_WIFI_PASS`             | **Yes** (CSI build) | WPA2 password for the AP above                                              | Yes (CSI tab → "WiFi") |
| `MQTT_SERVER_DEFAULT`       | Optional          | Broker IP/hostname; empty disables MQTT                                     | Yes |
| `MQTT_PORT_DEFAULT`         | Optional          | Default 1883 (8883 for TLS)                                                 | Yes |
| `MQTT_USER_DEFAULT`         | Optional          | Broker username                                                              | Yes |
| `MQTT_PASS_DEFAULT`         | Optional          | Broker password                                                              | Yes |
| `MQTTS_ENABLED`             | Optional          | `1` enables TLS to broker (also set `MQTTS_PORT`; the CA PEM is installed at runtime via `/api/mqtt/trust`)      | No — compile-time |
| `MQTTS_PORT`                | Optional          | Default 8883 — only used when `MQTTS_ENABLED=1`                             | No — compile-time |
| `TELEGRAM_TOKEN_DEFAULT`    | Optional          | BotFather token; empty disables Telegram                                    | Yes |
| `TELEGRAM_CHAT_ID_DEFAULT`  | Optional          | Numeric chat ID where the bot responds                                      | Yes |

> **Web admin credentials.** `secrets.h` does not set them: a fresh or factory-reset device always starts with the built-in `admin` / `admin` (4–19 characters when changed) — change them in the GUI (`POST /api/auth/config`) before exposing the device. (Older `secrets.h` files may still define `WEB_ADMIN_*_DEFAULT` / `mqtt_server_ca`; the firmware never read them and they are no longer in `secrets.h.example`.)
>
> **Forgot the admin password?** Hold `GPIO 0` (BOOT button) for ≥ 5 s — factory-reset clears the whole `radar_config` NVS namespace (all settings, not just credentials), so the device returns to `admin` / `admin`.

### Radar Wiring (HLK-LD2412 ↔ ESP32)

| LD2412 pin | ESP32 GPIO       | Direction               | Notes                                     |
|------------|------------------|-------------------------|-------------------------------------------|
| `VCC`      | `5V` (or `3V3`)  | Power                   | Module accepts 4.5–6 V; 3.3 V also works  |
| `GND`      | `GND`            | Ground                  | Common ground required                    |
| `TX`       | `GPIO33` (RX)    | LD2412 → ESP32 (UART)   | `RADAR_RX_PIN` in `platformio.ini`        |
| `RX`       | `GPIO32` (TX)    | ESP32 → LD2412 (UART)   | `RADAR_TX_PIN` in `platformio.ini`        |
| `OUT`      | `GPIO4` (opt.)   | LD2412 → ESP32 (digital)| Optional presence pin; `RADAR_OUT_PIN`    |

> Crossover: radar `TX` goes to ESP `RX`, radar `RX` goes to ESP `TX`. UART runs at 256 000 bps. `OUT` is optional — used as a faster presence-edge fallback when set, harmless if left unconnected. Pins can be remapped via `-D RADAR_*_PIN=` build flags in `platformio.ini`.

### First Boot

After flashing, the device connects via Ethernet (DHCP) and starts radar + CSI capture. Open the web dashboard at the device's IP address (check your router's DHCP table or serial console).

Default credentials: `admin` / `admin` — **change immediately** in the Network & Cloud tab.

Then confirm each sensor is actually producing data (radar UART, CSI link/packets, MQTT) with the [First-Boot & Sensor Verification guide](docs/FIRST_BOOT.md) — it also explains how to apply the prebuilt OTA release binary vs. a fresh USB build.

---

## Why Dual Sensor?

| | Radar Only | CSI Only | **Radar + CSI (this project)** |
|---|---|---|---|
| **Moving person** | Excellent | Good | Excellent (confirmed by both) |
| **Stationary person** | Weak (static energy decays) | Moderate (breathing detection) | **Strong (CSI compensates radar blind spot)** |
| **Through-wall** | Yes (24 GHz penetrates thin walls) | Yes (WiFi penetrates walls) | Yes |
| **Tamper resistance** | Radar can be shielded | WiFi can be jammed | **Harder — need to defeat both** |
| **False positives** | HVAC, curtains, reflections | AGC fluctuations, traffic | **Lower — cross-validation** |
| **Power** | ~80 mA | ~20 mA (WiFi STA) | ~100 mA total (PoE powered) |

---

## Who Is This For

- **DIY security enthusiasts** who want dual-sensor detection without cloud subscriptions
- **Home Assistant users** looking for a hardwired radar + CSI node with proper alarm state management
- **Vacation home / garage / warehouse owners** who need unattended PoE-powered monitoring
- **CSI researchers** who want a production-ready WiFi CSI implementation on ESP32 with real-world filtering
- **PoE infrastructure users** who already have a PoE switch and want to add security nodes with zero extra wiring

---

## How It Works

```
┌─────────────────────────────────────────────────────────┐
│                    ESP32 (PoE Board)                     │
│                                                         │
│  ┌──────────────┐     ┌──────────────┐                  │
│  │  HLK-LD2412  │     │  WiFi STA    │                  │
│  │  24GHz Radar │     │  CSI Sensor  │                  │
│  │  (UART)      │     │  (passive)   │                  │
│  └──────┬───────┘     └──────┬───────┘                  │
│         │                    │                          │
│         ▼                    ▼                          │
│  ┌──────────────┐     ┌──────────────┐                  │
│  │ LD2412Service│     │  CSIService  │                  │
│  │ parse frames │     │ turbulence,  │                  │
│  │ distance,    │     │ phase, ratio │                  │
│  │ energy       │     │ breathing    │                  │
│  └──────┬───────┘     └──────┬───────┘                  │
│         │                    │                          │
│         └────────┬───────────┘                          │
│                  ▼                                      │
│         ┌────────────────┐                              │
│         │SecurityMonitor │                              │
│         │ zones, alarm   │                              │
│         │ state machine  │                              │
│         └───────┬────────┘                              │
│                 │                                       │
│    ┌────────────┼────────────┐                          │
│    ▼            ▼            ▼                          │
│ ┌──────┐  ┌──────────┐  ┌──────────┐                   │
│ │ MQTT │  │ Telegram │  │   Web    │                   │
│ │ + HA │  │   Bot    │  │Dashboard │                   │
│ └──┬───┘  └──────────┘  └──────────┘                   │
│    │                                                    │
│    ▼ Ethernet (PoE) ────────────────────── LAN          │
└─────────────────────────────────────────────────────────┘
```

### Alarm State Machine

```
                    arm (with delay)
    DISARMED ──────────────────────► ARMING
        ▲                              │
        │ disarm                       │ exit delay expires
        │                              ▼
        │◄──────────── disarm ──── ARMED ◄─── ARM_HOME (stay mode)
        │                              │
        │                              │ detection (debounced)
        │                              ▼
        │◄──────────── disarm ──── PENDING
        │                              │
        │                              │ entry delay expires
        │                              ▼
        └◄──────────── disarm ──── TRIGGERED ──► siren/alert
                                       │
                                       │ timeout (auto-rearm
                                       ▼  or auto-disarm)
                                   ARMED/DISARMED
```

**ARM_HOME mode** — arm while staying inside. Uses the same ARMED state but with a separate zone profile that excludes interior motion zones (e.g., living room) while keeping perimeter zones active. Activated via MQTT command `ARM_HOME` (the HTTP `/api/alarm/arm` endpoint has no `home` parameter).

**Entry/exit path validation:** Zones can require a specific previous zone (e.g., "hallway" must precede "living room"). Invalid path → immediate trigger (no entry delay).

---

## Features

### Radar (HLK-LD2412)

| Feature | Description |
|---------|-------------|
| Presence detection | Real-time distance, moving energy, static energy |
| Zone management | Up to 8 configurable zones with per-zone alarm behavior |
| Entry/exit path | Zone sequencing — invalid path forces immediate trigger |
| Alarm debounce | Configurable N consecutive frames before state change |
| Static reflector learning | 3-minute auto-calibration with zone suggestion |
| 14-gate sensitivity | Per-gate moving + static energy thresholds |
| Engineering mode | Raw gate-level data for diagnostics |
| Pet immunity | Configurable energy threshold for small objects |

### WiFi CSI

| Feature | Description |
|---------|-------------|
| Spatial turbulence | Std of subcarrier amplitudes (CV normalized, gain-invariant) |
| Phase turbulence | Std of inter-subcarrier phase differences |
| Ratio turbulence | SA-WiSense adjacent amplitude ratios |
| Breathing detection | Bandpass 0.08--0.6 Hz IIR on amplitude sum |
| Composite score | Weighted blend (0.35 turb + 0.25 phase + 0.20 ratio + 0.20 breath) |
| Hampel filter | MAD-based outlier removal (window=7, threshold=5.0) |
| Low-pass filter | 1st-order Butterworth IIR at 11 Hz cutoff |
| Traffic generator | UDP or ICMP ping to gateway, configurable port and PPS (10-500) |
| Breathing hold | Overrides IDLE when breathing/phase suggest stationary person |
| HT20/11n forcing | Consistent 64 subcarriers, guard-band-aware selection |
| STBC handling | Collapsed doubled packets (256→128 bytes) |
| Auto-calibration | Variance sampling → threshold = mean × 1.5 |
| Site learning | Long-term quiet-room baseline (30 min – 168 h), NVS-persisted, continuous EMA refresh |
| MLP classifier | 17-feature shallow neural net (DSER, PLCR, variance, phase-turb, breathing, …), F1=0.852 |
| 3-way fusion | Radar + CSI variance + ML probability → single `fusion_source`, ML serves as tiebreaker |
| NBVI | Per-500-packet subcarrier rank by CV, keep K=8 most stable (drops noisy SCs) |
| Adaptive P95 | 300-sample rolling buffer raises threshold by 1.1× under noise spikes (only raises) |
| Stuck-motion | If continuous motion > 24 h, threshold × 1.5 (max 3 raises per boot) |
| BSSID-change reset | AP roam invalidates the learned model so the next quiet period rebuilds it |
| AP compat probe | `ht_ltf_seen` flag in `/api/csi` lets HA verify the AP emits HT_LTF frames CSI needs |

### How the Fusion Alarm Decides

Three independent signals feed the alarm engine. The MQTT topic `security/<device>/fusion/source` and the GUI's *Fusion source* field show which combination fired:

| `fusion_source` | What fired                              | Alarm behavior in armed mode                           |
|-----------------|------------------------------------------|--------------------------------------------------------|
| `radar`         | Radar only — kinetic detection           | Standard alarm path (entry delay applies)              |
| `csi`           | CSI variance only — passive RF motion    | CSI-only path (zone `csi_only`, entry delay applies)   |
| `ml`            | MLP probability only                     | Tiebreaker hint — does **not** trigger by itself in `refl_auto` zones (radar kinetic floor still required) |
| `radar+csi`     | Both physical signals agree              | Highest-confidence trigger — short debounce            |
| `csi+ml`        | CSI + ML agree without radar             | Triggers (with entry delay)                            |
| `all`           | Radar + CSI + ML all agree               | Treated as `radar+csi` for state-machine purposes; logged as `all` for diagnostics |

**Key rule:** ML is a **tiebreaker**, not a primary trigger. If radar and CSI disagree, ML breaks the tie. If only ML fires alone, the alarm does not advance to PENDING in radar-protected zones — this prevents a noisy classifier from creating false alarms. The 3-way fusion **lowers** false positives compared to either sensor alone, while still letting CSI catch the radar's stationary-person blind spot.

A short fusion-source buffer prevents the field from flapping on boundary frames (between radar-only and ML-only branches) — this is what makes the published source stable enough for HA automations.

### Planned-Maintenance MQTT Signal

`security/<device>/maintenance` (retained, `"1"`/`"0"`) is published `"1"` right
before a planned OTA update or manual `/api/restart`, and `"0"` once the update
finishes or the device reconnects afterward. Use it in HA automations to
suppress "device offline while armed" alerts during an update you triggered
yourself — without it, a planned OTA reboot looks identical to a crash, power
loss, or sensor tamper on the shared `security/<device>/availability` topic.

**Firmware does not bound how long `"1"` can stay retained.** If a flash fails
catastrophically and the device never reconnects, nothing clears the flag.
Any HA automation consuming this topic **must** implement its own timeout
(e.g. a `timer` helper started on `"1"`, auto-expiring after 5-10 minutes)
rather than trusting the retained value indefinitely — otherwise a failed
update silently disables your offline/tamper alerting.

### WiFi-Scan and CSI-Capture MQTT State

CSI builds publish one retained diagnostic snapshot on
`security/<device>/csi/wifi_scan`:

```json
{"state":"complete","capture_active":true,"duration_ms":7342,"result_count":8,"reason":""}
```

`state` is `idle`, `running`, `complete` or `failed`. During a scan,
`capture_active` is `false` and the duration is refreshed once per second;
completion and typed failures are published immediately. Device availability
stays online because MQTT continues over Ethernet. HA auto-discovery exposes
this as the diagnostic entities **CSI WiFi Scan** and **CSI Capture Active**.

The MQTT payload deliberately contains no SSIDs, BSSIDs or credentials. Nearby
network details are available only through the authenticated HTTP API and GUI.

### CSI Passage-Edge Event (non-retained)

CSI motion is exposed two ways. The retained state topic `<csi_prefix>/motion`
(`ON`/`OFF`, e.g. `poe2412_device/csi/motion`) always reflects the *current*
variance-based motion state — but because it is retained it pins `ON`, is
replayed to every new subscriber, and re-fires after a Home Assistant restart,
so it can't tell a live passage from a stale replay. For passage detection,
subscribe instead to the **non-retained** edge topic `<csi_prefix>/event`
(e.g. `poe2412_device/csi/event`), published once on every motion transition:

```json
{"v":1,"boot_id":"a3f19c04","seq":42,"event":"motion_started","uptime_ms":918230,"source":"csi_variance","variance":0.004212,"threshold":0.003152}
```

| Field | Meaning |
|-------|---------|
| `v` | Payload schema version (currently `1`) |
| `boot_id` | Random hex, stable for one boot — lets a consumer reject a retained / offline-buffer replay of a *previous* boot |
| `seq` | Monotonic counter per boot (dedup + ordering; resets only on reboot) |
| `event` | `motion_started` or `motion_ended` |
| `uptime_ms` | Milliseconds since boot — reject an event older than the last known state to defeat offline-buffer replay of a stale edge |
| `source` | `csi_variance` for a real transition, `selftest` for a synthetic edge (see below) |
| `variance` / `threshold` | Running variance and effective threshold at the edge |

The edge is **best-effort**: if the broker is down at the moment of the
transition the event is dropped rather than retried, so a stale replayed edge
can never fake a passage — a missed one still leaves the retained
`<csi_prefix>/motion` state for HA to read.

To validate the wire and an HA passage automation without walking in front of
the node, POST a synthetic edge: `POST /api/csi/selftest/edge?state=1`
(`motion_started`, the default) or `?state=0` (`motion_ended`). It publishes an
edge marked `source:"selftest"` so it can never be mistaken for a real passage.

### Site Learning Workflow (CSI)

**Site learning** builds a long-term quiet-room baseline that the CSI detector uses to set its motion threshold. It is the single most important step for low false-positive operation in your specific environment.

**When to run it**

- After the device has been on Ethernet + associated to your CSI AP for **at least 30 minutes** (gives the auto-calibration and NBVI subcarrier ranking a chance to settle first)
- During a period when the **room will genuinely be empty** — no people, no pets, ideally no oscillating fans or curtain drafts. The detector tags rejected windows as "motion" and skips them, but a continuously moving environment will leave the run with too few accepted samples and an inflated threshold
- Repeat after major room changes (new furniture, new appliance running 24/7) or after a BSSID change (firmware auto-resets the baseline on roam)

**How long to run it**

| Duration  | Use case                                                                |
|-----------|-------------------------------------------------------------------------|
| **30 min** | Quick smoke test — confirms the pipeline works, threshold may be loose |
| **2–4 h**  | Acceptable for a clean room with stable WiFi                           |
| **24 h**  | **Recommended.** Captures the daily AGC cycle and slow drift            |
| **48 h**  | High-confidence baseline for production deployments                     |
| **up to 168 h (7 days)** | Maximum — useful for noisy / shared-AP environments       |

After the timed run completes, the firmware **continues to refresh the baseline via EMA** during quiet periods, so a 24 h run is not a one-shot — it just provides the strong initial fit the EMA then maintains.

**How to start / stop**

- **Web GUI:** *CSI* tab → *Site learning* card → pick a duration and click **Start**. Progress, elapsed time, accepted samples, and rejected-motion counter update live.
- **REST:** `POST /api/csi/site_learning?duration_s=86400` (24 h) or `?duration_h=24`. Stop with `?stop=1`, discard the learned model with `?clear_model=1`. Progress/status is read from `GET /api/csi` (`learning_active`, `learning_progress`, `learning_samples`, `model_ready`, …). `action=start` / `action=stop` are accepted as aliases; any other `action` value returns `400` (v5.1.1+ — older firmware silently *started* learning on unrecognized parameters, so double-check `learning_active` after scripted calls on ≤v5.1.0).

**Site learning vs. Calibrate** — Both exist and are *not* the same thing.

| | **Calibrate** (`/api/csi/calibrate`) | **Site Learning** (`/api/csi/site_learning`) |
|---|---|---|
| Duration | ~30 s | 5 min – 7 days |
| What it does | Samples variance in a quiet room and sets `threshold = mean × 1.5` | Builds NBVI baseline + p95 threshold + MLP feature stats; persists to NVS; EMA refresh continues afterwards |
| When to use | Initial setup, or after moving the device | After a stable Calibrate, for production-grade baseline |
| Persists across reboot | Threshold yes (NVS) | Yes — full model state (NVS) |

> **Don't run site learning if the room is occupied.** The "rejected motion" counter will rise; if it dominates the run, stop and retry when truly quiet.

### Security & Notifications

| Feature | Description |
|---------|-------------|
| MQTT | Home Assistant auto-discovery, per-topic telemetry |
| Telegram | Arm/disarm, status, alerts, mute, learn, engineering mode |
| Scheduled arm/disarm | Time-based with timezone support |
| Auto-arm | After configurable idle period (no presence) |
| Anti-masking | Detects sensor covering (configurable timeout) |
| Loitering alerts | Sustained close-range presence notification |
| Heartbeat | Periodic "I'm alive" report |
| Event log | LittleFS-backed, paginated API, CSV export |
| Supervision | Heartbeat + mesh peer verification (60s alive, 3min timeout) |
| Mesh verification | Cross-node alarm confirmation via MQTT (5s window) |
| Fusion alarm | CSI-only can trigger alarm; radar FP suppressed by CSI |
| MQTT alarm PIN | `security/{id}/alarm/set` requires `CMD:pin` format when PIN is configured in NVS |
| Brute-force lockout | Per-IP HTTP auth lockout — 5 failed attempts/60 s → `429` with exponential backoff (30 s → 15 min) |
| Offline buffer | MQTT alarm events queued to LittleFS during a network outage (32 × 1 KB slots) |
| CSRF protection | State-changing requests with a foreign `Origin` are refused (`403`) |
| Authenticated SSE | Live `/events` stream requires Basic auth (`sse_auth`, on by default) |

### System

| Feature | Description |
|---------|-------------|
| OTA | Pull OTA with enforced MD5 integrity, redirects rejected (SSRF guard), target-safe deploy helper, espota maintenance window, runtime cleanup watchdog |
| OTA rollback | New image confirmed only after 60 s of health (network + web, MQTT not required); unhealthy after 10 min → back to the previous slot |
| Boot-loop protection | 3 quick restarts in a row → safe mode (Ethernet/web/OTA only), 6 → rollback of a pending OTA image |
| Build traceability | Git build id in `/api/health` (`fw_git`) and `/api/version` (`X-FW-Git`, `?format=json`) |
| Config snapshot | NVS backup before OTA flash |
| Web dashboard | Dark-mode GUI with SSE real-time telemetry, CZ/EN toggle |
| Prometheus metrics | `/metrics` endpoint for Grafana / Prometheus scraping (Basic auth) |
| LittleFS assets | Hot-swap web UI without reflash |
| Static IP | Optional fixed IP configuration |
| Chip temperature | MQTT + Telegram alerts on thermal events |
| Heap monitoring | Telegram alerts on low RAM (warn/critical/recover) |
| Factory reset | GPIO 0 long press (5 seconds) |

### Self-Protection Under Heap Pressure (dev7)

A collapsing heap used to end in a panic inside the web stack — the async
web server allocates with a throwing `new`, so once memory ran out, the next
incoming HTTP request rebooted the node through `std::terminate` (observed in
the field as `Exception/Panic` reset loops). Three layers now contain this:

- **Low-heap accept gate.** New HTTP connections are refused with an
  allocation-free TCP RST while free heap is under 28 kB (or the largest
  allocatable block under 12 kB), reopening with hysteresis above
  40 kB / 16 kB. Existing connections, MQTT and the alarm core are untouched.
  NVS: `web_gate_en`, `web_gate_close`, `web_gate_open` (kB). State:
  `/api/health` → `web_gate{...}`; close/reopen transitions are logged with a
  heap snapshot.
- **SSE client cap.** At most 4 concurrent event streams; new streams are also
  refused while the gate is closed (reconnect storms after a link flap were a
  main heap-spike source).
- **`oom_gate` controlled restart.** If a throwing allocation still fails
  anywhere, an allocation-free `std::set_new_handler` records the incident in
  RTC RAM and restarts cleanly instead of panicking; the next boot logs it in
  `reset_history` as `oom_gate heap=<free>/<largest>`. Set NVS
  `oom_restart_en=0` to get the old panic + coredump for debugging; an OOM
  during an OTA write, or a repeat OOM within 60 s of an `oom_gate` boot,
  still aborts so a restart loop stays visible.

The CSI threshold path is starvation-gated too: a decision tick with no fresh
CSI packets freezes the motion state machine (frozen variance is not evidence
— see `data_starved` in `/api/csi/decision` and `csi.starved_ticks` in
`/api/health`), so a packet outage on an armed node can no longer walk the
smoothing window into a false `motion_enter`.

And the node reports its own outages (dev8): after a dirty boot (panic,
watchdog, brownout, `oom_gate` restart) it sends a Telegram notice with the
reset reason, uptime before the crash, the pre-crash heap snapshot and the
coredump flag — no more silent panic streaks discovered days later in
`reset_history`. A survived heap-pressure episode (gate closed → reopened)
is reported the same way. Clean boots (OTA, user restart, power-cycle) stay
quiet.

---

## System Architecture

```
HLK-LD2412-POE-WiFi-CSI-security/
├── include/
│   ├── secrets.h.example          # MQTT, WiFi CSI credentials (copy to secrets.h)
│   ├── known_devices.h.example    # Device MAC→name mapping
│   ├── constants.h                # Timing, deadbands, thresholds
│   ├── ConfigManager.h            # NVS config with static IP + CSI fields
│   ├── web_interface.h            # Embedded HTML/CSS/JS dashboard
│   ├── WebRoutes.h                # REST API route declarations
│   ├── debug.h                    # Conditional debug macros
│   └── services/
│       ├── LD2412Service.h        # Radar UART protocol parser
│       ├── CSIService.h           # WiFi CSI capture + analysis
│       ├── SecurityMonitor.h      # Alarm state machine + zones
│       ├── MQTTService.h          # MQTT with HA auto-discovery
│       ├── MQTTOfflineBuffer.h    # LittleFS-backed offline queue
│       ├── TelegramService.h      # Telegram bot handler
│       ├── NotificationService.h  # Alert routing + cooldowns
│       ├── EventLog.h             # Disk-backed event ring buffer
│       ├── ConfigSnapshot.h       # NVS backup/restore
│       ├── LogService.h           # Structured logging
│       └── BluetoothService.h     # BLE config (optional)
├── src/                           # Implementation files
├── test/                          # Native unit tests (pio test -e native)
├── lib/LD2412_Extended/           # Radar protocol library
├── platformio.ini                 # Build environments
├── partitions_16mb.csv            # 16 MB flash partition table
├── tools/
│   ├── upload_www.sh              # LittleFS web asset uploader
│   ├── run_cppcheck.sh            # Static analysis (same invocation as CI)
│   └── pull_ota_deploy.sh        # Guarded Pull OTA deploy helper (identity + MD5)
├── docs/OTA_OPERATIONS.md         # OTA field-service guide
├── LICENSE                        # GPL-3.0
└── CHANGELOG.md                   # Version history
```

---

## Web Dashboard

The embedded web dashboard provides real-time telemetry, alarm control, zone management, gate sensitivity tuning, and WiFi CSI configuration — all in a dark-mode responsive UI.

**Tabs:** Basic | Security | Gates | Network & Cloud | Zones | Events | WiFi CSI

| | |
|---|---|
| ![Dashboard](docs/screenshots/dashboard.png) | ![Security](docs/screenshots/security.png) |
| ![Gates](docs/screenshots/gates.png) | ![Network](docs/screenshots/network.png) |
| ![Zones](docs/screenshots/zones.png) | ![Events](docs/screenshots/events.png) |
| ![CSI Fusion](docs/screenshots/csi-fusion.png) | |

**CSI-only unit (English UI, v5.1.0):**

| | |
|---|---|
| ![Dashboard — CSI-only](docs/screenshots/01-dashboard-csi-en.png) | ![WiFi CSI](docs/screenshots/02-wifi-csi-en.png) |
| ![Security](docs/screenshots/03-security-en.png) | ![Network & Cloud](docs/screenshots/04-network-en.png) |

Since v5.0.16 the dashboard adapts to the sensors actually present: on a CSI-only unit (no radar wired) it hides all microwave-radar chrome — the distance gauge, radar health rows, the Restart/Reset buttons, and the Gate sensitivity and Zones tabs — promotes WiFi CSI to the main readout, and offers a reveal link for the hidden controls; dual-sensor units are unaffected and radar chrome returns automatically once the radar is reattached. Cards pack vertically with a masonry layout (no large empty gaps), expert CSI detail is collapsed behind collapsible sections by default, and the UI renders fully in the selected language on load (English by default).

The CSI tab shows live turbulence / composite score / packet rate / RSSI, runtime SSID/password switching, site-learning controls (start/stop/progress/elapsed), MLP probability, NBVI mask + best/worst subcarrier, and adaptive-threshold diagnostics. The Network tab covers static IP / DHCP / DNS, MQTT broker config, Telegram bot, schedule (auto-arm/disarm + idle-timeout arm), timezone picker, and full config export/import as JSON. The Security tab adds the cold-reboot-before-OTA checkbox (default on) for the upload flow. The Events tab features a 24h activity heatmap with type filtering and CSV export. CZ/EN language toggle in header.

---

## Telegram Bot

| Command | Description |
|---------|-------------|
| `/status` | Detailed status (FW, UART, gates, alarm state) |
| `/arm` | Arm alarm (with exit delay) |
| `/arm_now` | Immediate arm (no delay) |
| `/disarm` | Disarm alarm |
| `/learn` | Start static reflector learning (3 min) |
| `/light` | Read light sensor level |
| `/mute` | Mute notifications for 10 min |
| `/unmute` | Cancel mute |
| `/eng_on` | Enable engineering mode |
| `/eng_off` | Disable engineering mode |
| `/restart` | Restart device |
| `/help` | Show all commands |

---

## API Reference

All endpoints require HTTP auth (Digest or Basic, depending on the route) except `GET /healthz` and `GET /api/version`. The SSE stream `GET /events` (live telemetry: armed state, alarm state, presence) requires **Basic** auth by default (`sse_auth`, on when absent from NVS; failed attempts feed the same per-IP lockout as the API). Disable it only on a trusted network: `POST /api/config?sse_auth=0`; re-enable with `sse_auth=1`. `sse_auth` is also part of `/api/config/export` and `/api/config/import`. Test: `curl -N -u USER:PASS -H "Accept: text/event-stream" http://NODE/events`.

**Brute-force protection (v5.0.7+):** after 5 failed login attempts carrying credentials from one IP within 60 s, that IP gets `429 Too Many Requests` with a `Retry-After` header. The lockout backs off exponentially (30 s → 15 min) and clears immediately on a successful login. Other IPs are unaffected; the browser's initial credential-less request does not count.

**CSRF protection:** every state-changing request (anything but `GET`) that carries an `Origin` header is rejected with `403` unless the `Origin` host[:port] equals the request's `Host` header (case-insensitive, scheme ignored, `null` rejected). Requests without `Origin` (curl, Home Assistant, scripts, `tools/`) are unaffected — browsers always add `Origin` to cross-site writes and page JavaScript cannot forge it, so a malicious web page cannot make an operator's browser arm/disarm or reconfigure the device. The dashboard uses same-origin relative URLs and keeps working. If you reach the device through a reverse proxy, it must pass the original `Host` header through (or strip `Origin`).

### Status & Telemetry

| Method | Endpoint | Description |
|--------|----------|-------------|
| GET | `/api/health` | Uptime, `fw_git` (build commit, `-dirty` if built from modified tracked files), Ethernet info, MQTT, heap (`heap{}` reports byte-addressable and internal capabilities separately since v5.7.0-dev12), CSI status, `crossmodal_desync`, reset history, `boot_loop{count, safe_mode, last_reason}` (boot-loop protection: quick restarts in a row, `safe_mode` = only Ethernet/web/OTA/MQTT status run, without CSI, radar, detection and Telegram, and the last reset reason) |
| GET | `/api/operation/status` | Runtime operation coordinator snapshot: current operation (idle / OTA / WiFi scan / calibration / site-learning), owner and typed failure reason. Mirrored to a retained MQTT `security/<device>/system/operation` topic + an HA "Runtime Operation" sensor |
| GET | `/metrics` | Prometheus text exposition — heap, chip temp, radar health, ETH/MQTT state, alarm state, fusion confidence, CSI stats. **Basic auth**. See [Prometheus Metrics](#prometheus-metrics) |
| GET | `/healthz` | Unauthenticated liveness probe — heap + uptime. Use for external monitoring when auth may be degraded. |
| GET | `/api/telemetry` | Radar state, distance, energy, UART stats |
| GET | `/api/version` | Firmware version string (no auth — used by GUI before login) |
| GET/DELETE | `/api/debug` | Last 4 KB of DBG() ring buffer; DELETE clears it |

### Alarm & Security

| Method | Endpoint | Description |
|--------|----------|-------------|
| GET | `/api/alarm/status` | Alarm state, current zone, debounce, last event |
| POST | `/api/alarm/arm` | Arm system (`?immediate=1` for no delay; ARM_HOME is available over MQTT only) |
| POST | `/api/alarm/disarm` | Disarm system |
| POST | `/api/alarm/config` | Entry/exit delay, debounce frames, disarm reminder |
| GET/POST | `/api/security/config` | Anti-masking, loitering, heartbeat, pet immunity, `crossmodal_enabled`, `corroboration_enabled`, `corroboration_window_ms` |
| GET/POST | `/api/security_preset` | Security sensitivity preset: `Empty`, `Home`, or `Paranoid` (also exposed as a Home Assistant select) |
| POST | `/api/security/mqtt-pin` | Set or clear the MQTT alarm PIN (POST body `pin=1234`; empty value to clear — sent in the request body, not the query string, so the PIN never lands in logs). **Mutually exclusive with Home Assistant alarm control:** HA's `alarm_control_panel` sends bare `ARM`/`DISARM` (no code), which the PIN guard rejects — use a PIN *or* HA control, not both |
| GET/POST | `/api/schedule` | Scheduled arm/disarm times |
| GET/POST | `/api/timezone` | Timezone and DST offset |

### Events & Logs

| Method | Endpoint | Description |
|--------|----------|-------------|
| GET | `/api/events` | Paginated event log (`?offset=&limit=&type=`) |
| GET | `/api/events/csv` | Download events as CSV |
| POST | `/api/events/clear` | Clear event history |
| GET/DELETE | `/api/logs` | Structured log query / clear (entries restored from before a crash carry `"prev": true`) |
| GET | `/api/coredump` | Core dump summary (present, size, crashed task, PC) |
| GET | `/api/heap/watermarks` | Every recorded drop of the heap low-water mark, with the context live at that moment (`from`/`to`, `largest`, `free`, `mqtt_conn`/`mqtt_rec`, `discovery` index, `runtime_op`, `rssi`). Kept in a dedicated RTC ring, so `previous_boot` survives a panic. Separate from `/api/health` on purpose — that payload is large enough that polling it is itself a memory event |
| GET | `/api/coredump/download` | Download raw core dump (`espcoredump.py info_corefile -t raw`) |
| POST | `/api/coredump/erase` | Erase stored core dump |

### Radar

| Method | Endpoint | Description |
|--------|----------|-------------|
| POST | `/api/radar/restart` | Restart radar (UART reset) |
| GET/POST | `/api/radar/bluetooth` | Read radar module BT state + MAC / enable-disable it (`enable=1|0`, restarts radar) |
| POST | `/api/radar/factory_reset` | Restore radar to factory defaults |
| POST | `/api/radar/calibrate` | Start radar calibration |
| POST | `/api/engineering` | Toggle engineering mode (raw gate data) |
| POST | `/api/radar/gate` | Set per-gate threshold (moving/static) |
| POST | `/api/radar/gates` | Bulk gate-threshold update (JSON body) |
| GET | `/api/radar/resolution` | Query resolution mode (0.75m / 0.50m / 0.20m) |
| GET/POST | `/api/radar/light` | Light function and threshold |
| GET/POST | `/api/radar/timeout` | Presence hold time |
| GET/POST | `/api/radar/learn-static` | Start/check static reflector learning |
| POST | `/api/radar/apply-learn` | Auto-create ignore zone from reflector learn results |
| GET/POST | `/api/zones` | Zone definitions (JSON array) |

### WiFi CSI (CSI build only)

| Method | Endpoint | Description |
|--------|----------|-------------|
| GET/POST | `/api/csi` | CSI metrics, config, diagnostics (incl. site learning, MLP, NBVI, adaptive threshold, `ht_ltf_seen`); `POST ?nbvi=0\|1` toggles NBVI subcarrier auto-selection at runtime (diagnostic/A-B use, not persisted across reboot); `POST ?adaptive_pct=95\|99` selects the adaptive-threshold percentile (fraction `0.95`–`0.999` or whole percent; persisted in NVS + config export/import; invalid/out-of-band input rejected). Current value is reported as `adaptive_percentile` in the `/api/health` csi block |
| POST | `/api/csi/calibrate` | Auto-calibrate CSI threshold |
| POST | `/api/csi/site_learning` | Start long-term site-learning baseline (`?duration_s=...` or `?duration_h=...`, default 48 h); stop with `?stop=1`; discard model with `?clear_model=1`; `action=start\|stop` aliases accepted, other `action` values → 400 |
| GET | `/api/csi/site_model` | Active/candidate/previous model slots + runtime generation + `apply_required` + per-slot `ap_compat` (`compatible`/`incompatible`/`unknown` vs the current AP BSSID) |
| POST | `/api/csi/site_model/apply` | Activate the candidate (keeps the old active as `previous` for rollback). A candidate learned on a different AP is rejected with `409`; pass `?force=1` to override consciously |
| POST | `/api/csi/site_model/rollback` | Swap active ↔ previous |
| DELETE | `/api/csi/site_model/candidate` | Discard the candidate; active/previous untouched |
| GET | `/api/csi/model/quality` | Last candidate's quality report (p50–p99, mean/std/max, clamp reason) |
| GET | `/api/csi/site_model/export` | **P1.5** Export a slot (`?slot=active\|candidate\|previous`) as portable, validated JSON — schema/algo-compat, model fields, generation, anonymized BSSID fingerprint, CRC. No raw MAC or credentials |
| POST | `/api/csi/site_model/import` | **P1.5** Import a model (`?slot=candidate` only) — lands as a validated **candidate**, requires explicit apply; never writes active |
| GET | `/api/csi/decision` | **P1.2** Decision trace: why the last motion verdict was reached (reason, thresholds, smoothing votes, breathing hold, ML/radar) |
| GET | `/api/csi/health` | **P1.4** Sensor health reasons + 0–100 score (`no_ht_ltf`, `packet_rate_low/unstable`, `wifi_roamed`, `model_missing/stale`, `learning_contaminated`, `radar_unavailable`, `mqtt_disconnected`, `clock_invalid`, `ml_saturated`) — motion=false ≠ healthy |
| GET/DELETE | `/api/csi/events` | **P1.3** RAM diagnostic event ring (`?limit=100&after_seq=N`) — motion edges, variance spikes, model disagreements; DELETE clears it |
| GET | `/api/csi/shadow` | **P1.1** Shadow-evaluation status (candidate verdict computed in parallel) — **diagnostic only, no alarm effect** |
| POST | `/api/csi/feedback` | **T9** Label the most recent ML inference (`?label=motion\|no_motion`) for false-alarm correction. Rejects `400` if no inference has run yet, `409` if the snapshot is older than 5 s, `503` if the store is busy/unavailable |
| GET | `/api/csi/feedback/export` | **T9** Paginated export of labeled samples for offline retrain (`?limit=8&after_seq=N`, capped at 8/page) — Basic auth. Returns schema/feature-count metadata and `available`/`read_error` flags; a corrupted store is never silently skipped |
| POST | `/api/csi/selftest/edge` | Emit a **synthetic** passage edge (`source:"selftest"`) on the non-retained `<csi_prefix>/event` topic to validate the event wire + HA automation without physical motion. `?state=1` → `motion_started` (default), `?state=0` → `motion_ended`. Returns `202` |
| POST | `/api/csi/reset_baseline` | Reset CSI idle baselines |
| POST | `/api/csi/reconnect` | Force WiFi reconnect for CSI |
| GET/POST | `/api/csi/wifi` | Read configured SSID, `bssid` and `channel` pin / set runtime SSID + password and optional AP pin (`bssid=XX:XX:XX:XX:XX:XX`, empty clears; `channel=0..13`, 0 = auto; may be sent without `ssid`; 400 on invalid values). NVS-persisted, applied at boot so a reboot is required; omitted/empty password preserves the current one, `clear_pass=1` clears it. Rejected with 403 over Wi-Fi like other mutations |
| GET/POST | `/api/csi/wifi/scan` | Start an asynchronous 2.4 GHz AP scan / poll up to 20 unique SSIDs sorted by RSSI, including channel and security. CSI capture pauses briefly; blocked during OTA, calibration and site learning. BSSIDs are not exposed |

The P1 diagnostics are also surfaced read-only in the dashboard's **CSI tab → "CSI DIAGNOSTIKA (P1)"** panel (health score + reasons, last decision, shadow agree/disagree, event-ring fill).

#### Shadow model in Home Assistant (optional, manual)

Shadow evaluation publishes a **retained, diagnostic-only** JSON to `<csi_prefix>/model/shadow` (e.g. `poe2412_device/csi/model/shadow`), explicitly marked `SHADOW - NO ALARM EFFECT`. It is deliberately **not** part of the auto-discovery entity set — it must never drive an automation. To watch a candidate before applying it, add a manual MQTT sensor:

```yaml
mqtt:
  sensor:
    - name: "CSI shadow disagreements"
      state_topic: "poe2412_device/csi/model/shadow"
      value_template: "{{ value_json.disagree }}"
      json_attributes_topic: "poe2412_device/csi/model/shadow"
      icon: mdi:ab-testing
```

The `note`, `active`, `shadow`, `agree`, `disagree`, `active_thr`, `shadow_thr` and `candidate_gen` fields are exposed as attributes. **Do not** wire this sensor to the alarm — it reflects an unapplied model.

### Configuration & OTA

| Method | Endpoint | Description |
|--------|----------|-------------|
| GET/POST | `/api/config` | Full system configuration; POST `hostname` must be a valid RFC 1123 label, 1-32 chars (else 400, nothing saved) |
| POST | `/api/mqtt/config` | MQTT server/port/user/pass/id |
| GET/POST | `/api/telegram/config` | Telegram bot token and chat id |
| POST | `/api/telegram/test` | Enqueue a test Telegram message (async — returns `202`, then poll `/api/telegram/test/status`) |
| GET | `/api/telegram/test/status` | Poll the result of the last enqueued Telegram test (`pending` / `ok` / `failed`) |
| GET/POST | `/api/notifications/config` | Discord / generic **webhook provisioning** — no compile-time defaults. `GET` returns `{enabled, dc_webhook, gen_webhook}` with a stored URL reported as `***` (never the URL itself); `POST` takes `dc_webhook`, `gen_webhook`, `enabled=0\|1` (form body or query) — `***` leaves a value unchanged, an empty value clears it, URLs must be `https://` and ≤255 B (`400` otherwise). A change applied while notifications are enabled reboots the node (the webhook queue and task are built at boot) |
| POST | `/api/auth/config` | Change web admin user/password |
| GET/POST | `/api/network/config` | Static IP and DNS |
| GET | `/api/config/export` | Download settings JSON; credentials and Telegram chat ID are `***`-redacted |
| POST | `/api/config/import` | Upload JSON to restore settings (reboots) |
| GET | `/api/config/snapshots` | List NVS config snapshots |
| GET | `/api/config/snapshots/:slot` | Inspect one snapshot with credential values redacted |
| POST | `/api/config/restore` | Restore a named snapshot |
| POST | `/api/preset` | Apply a named preset |
| POST | `/api/update` | Multipart OTA firmware upload; fallback only, prefer Pull OTA for field devices |
| POST | `/api/update/pull` | Pull-based OTA — fetch firmware from LAN URL (JSON body: `{"url":"...","md5":"32hex","auth":"Bearer ..."}`); MD5 required |
| GET | `/api/update/pull/status` | Last pull-OTA phase + error + runtime owner info (NVS-backed, survives reboot) |
| GET | `/api/ota/status` | OTA runtime owner, espota maintenance window, timeout/progress diagnostics |
| POST | `/api/ota/espota/prepare` | Open bounded espota maintenance window (`?seconds=120`) |
| GET/POST | `/api/ota/trust` · `/api/mqtt/trust` · `/api/telegram/trust` · `/api/discord/trust` · `/api/webhook/trust` | Per-service TLS trust management: `GET` reports whether a CA PEM is stored (never returns it); `POST` installs/rotates a write-only CA PEM in NVS (≤3072 B). All HTTPS clients fail **closed** without a valid CA |
| POST | `/api/restart` | Soft reboot |
| GET/POST | `/api/reboot_inhibit` | Stability-test reboot inhibit — GET reports state, POST `{"enabled":bool}` toggles (NVS-persisted, default OFF; OTA always bypasses) |
| POST | `/api/bluetooth/start` | Enable BLE config mode |
| GET | `/api/www/info` | Current LittleFS web asset metadata (override active, size, version) |
| POST | `/api/www/upload` | Upload `index.html.gz` web asset override to LittleFS |
| DELETE | `/api/www` | Remove the LittleFS web asset override (back to the built-in UI) |

#### Firmware variants — match your flash size (8 MB vs 16 MB)

Each release ships **three** firmware binaries, one per board / flash size:

| Asset | Flash | Partition layout | For |
|-------|-------|------------------|-----|
| `firmware-vX.Y.Z-poe-wifi-csi.bin` | **16 MB** | `partitions_16mb.csv` (app0/app1 4 MB, spiffs ~8 MB) | boards with 16 MB flash (the spec build) |
| `firmware-vX.Y.Z-poe-wifi-csi-8mb.bin` | **8 MB** | `partitions_8mb.csv` (app0/app1 3 MB, spiffs ~2 MB) | boards with 8 MB flash |
| `firmware-vX.Y.Z-poe-wifi-csi-4mb.bin` | **4 MB** | `partitions_4mb.csv` (app0/app1 1856 KB, spiffs 256 KB) | Olimex ESP32-PoE-EA — see [board variant notes](#board-variant-olimex-esp32-poe-ea) above |

> **⚠️ Flash the build that matches your chip.** The two builds differ only in the
> partition table and flash-size config — the application code is identical. Flashing
> the **16 MB** build to an **8 MB** board **boot-loops** (the partition table places
> `app1`/`spiffs` beyond 8 MB). ESP32-POE boards are not all the same: nominally 16 MB
> parts sometimes ship with an 8 MB flash chip, so **check before flashing** rather
> than assuming.

Check your flash size over USB with esptool:

```bash
esptool.py --port /dev/ttyUSB0 flash_id | grep "Detected flash size"
# "Detected flash size: 8MB"  -> use the -8mb.bin
# "Detected flash size: 16MB" -> use firmware-...-poe-wifi-csi.bin
```

Both variants OTA-update in place via espota (see the espota window endpoint above);
the learned CSI site model and config survive the flash (stored in NVS).

---

## Prometheus Metrics

Since v5.0.7 the firmware exposes `/metrics` in Prometheus text exposition format, so you can build Grafana dashboards and alerting outside Home Assistant. The endpoint uses **Basic auth** (same credentials as the dashboard) because Prometheus `scrape_config` does not support Digest.

Exported metric families (`poe2412_` prefix):

| Group | Metrics |
|-------|---------|
| System | `uptime_seconds`, `heap_free_bytes`, `heap_min_free_bytes`, `heap_largest_block_bytes`, `chip_temp_celsius`, `info{fw=...}` |
| Radar | `radar_connected`, `radar_monitoring_disabled` (latched CSI-only until reboot), `radar_frame_rate`, `radar_errors_total`, `radar_health_score` |
| Network | `eth_link_up`, `eth_speed_mbps`, `mqtt_connected`, `mqtt_publish_fails_total`, `mqtt_reconnects_total` |
| Security | `alarm_state` (0=DISARMED … 4=TRIGGERED), `alarm_armed`, `http_auth_ok_total`, `http_auth_fail_total` |
| Fusion / CSI | `fusion_enabled`, `fusion_presence`, `fusion_confidence`, `csi_active`, `csi_data_ok` (0 = associated but no CSI frames), `csi_packets_total`, `csi_packet_rate`, `csi_wifi_rssi_dbm`, `csi_effective_threshold`, `csi_motion`, `csi_ml_probability` |

Since v5.7.0-dev12 every heap figure — here, in `/api/health` and on the
`free_heap` / `max_alloc_heap` MQTT topics — reports the **byte-addressable**
heap (`MALLOC_CAP_8BIT`): the memory `malloc()` and `operator new` can actually
obtain. Earlier builds reported `MALLOC_CAP_INTERNAL`, which on ESP32 also
counts the leftover IRAM-only region (~42 kB on this firmware) that no ordinary
allocation can use, so recorded history from before dev12 reads roughly that
much higher for the same physical state. `/api/health` now carries a `heap`
object with both capabilities side by side (`free_8bit`, `largest_8bit`,
`min_free_8bit`, `free_internal`, `largest_internal`, `unusable_internal`,
`internal_misleading`) for exactly that comparison.

Alongside it, `heap_skips` records what the node gave up when memory ran short:
`mqtt` counts every publish cycle dropped because free heap was under
`HEAP_MIN_FOR_PUBLISH`, `sse` the telemetry ticks dropped for the same reason,
`mqtt_logged` how many of those actually produced a serial line (the warning is
rate-limited to one per 10 s), and `lowest_free` the deepest reading seen —
absent until a skip has happened. A `mqtt` count well above `mqtt_logged` means
the dip repeats faster than the log admits, which is precisely how it stayed
invisible before dev19.

CSI metrics are omitted on radar-only builds. Example `prometheus.yml` scrape config:

```yaml
scrape_configs:
  - job_name: poe2412
    scrape_interval: 30s
    metrics_path: /metrics
    basic_auth:
      username: admin
      password: <your-dashboard-password>
    static_configs:
      - targets: ["<device-ip>:80"]
```

Useful starting points for alerts: `poe2412_heap_free_bytes` trending down (slow leak), `poe2412_csi_data_ok == 0` (CSI associated but starved — weak signal/AP issue), `poe2412_csi_packet_rate` dropping below ~50 (degraded CSI), `poe2412_mqtt_connected == 0`, and `poe2412_alarm_state == 4` (TRIGGERED).

---

## Differences from WiFi / POE Variants

| Feature | [WiFi](https://github.com/PeterkoCZ91/HLK-LD2412-security) | [POE](https://github.com/PeterkoCZ91/POE-2412-security) | **This (POE+CSI)** |
|---------|:---:|:---:|:---:|
| Network | WiFi | Ethernet (PoE) | Ethernet (PoE) |
| WiFi CSI | -- | -- | Yes |
| Traffic generator | -- | -- | DNS 100 pps |
| Breathing detection | -- | -- | Yes |
| Chip temp monitoring | -- | Yes | Yes |
| Heap Telegram alerts | -- | Yes | Yes |
| Config snapshot | -- | Yes | Yes |
| LittleFS web assets | -- | Yes | Yes |
| Static IP config | -- | Yes | Yes |
| MQTT offline buffer | Yes | Yes (rewritten) | Yes (rewritten) |
| OTA rollback | -- | Yes | Yes |

---

## Sensor Firmware Quirks

The HLK-LD2412 sensor has several known firmware issues:

- **Engineering mode broken on V1.24 and V1.26** — ACKs the command but doesn't switch. Use Bluetooth app (HLKRadarTool) for mode changes.
- **`setBaudRate` on V1.26** — ACKs but doesn't actually change baud rate.
- **`setResolution` on V1.26** — Breaks radar communication.
- **`getResolution` on V1.26** — Returns -1.
- **V1.36 is the only version where engineering mode works** (confirmed by Tasmota community) — but not available through standard channels.

---

## Known Issues & Limitations

- WiFi CSI requires a 2.4 GHz **802.11n** AP in range — 5 GHz only networks and WiFi 6 (802.11ax) APs won't work (see [AP requirements](#wifi-access-point-requirements-for-csi))
- ESP32 classic doesn't support AGC lock — CV normalization is used as fallback (less sensitive than locked gain)
- CSI packet rate depends on WiFi channel conditions — the traffic generator (ICMP echo by default since v5.4.0, UDP:7/53 configurable) compensates but may not reach full 100 pps in congested environments. Some ISP-provided routers throttle/filter unsolicited UDP:7 as a DDoS heuristic — switch to ICMP if `packet_rate_low` persists despite good RSSI.
- STBC doubled packets from some APs are handled but may introduce slight amplitude averaging
- **Dual-homing (CSI WiFi on the same subnet as Ethernet) used to make espota OTA flaky** (intermittent `No Answer to our Authentication` / `Error Uploading` on a flat home LAN). **Handled automatically since v5.0.9** — the espota maintenance window single-homes the device for the flash; no VLAN and no manual steps needed. Background, diagnosis, and the manual fallback for older firmware: [docs/OTA_OPERATIONS.md → Dual-Homing](docs/OTA_OPERATIONS.md#espota-fails-when-csi-wifi-shares-the-ethernet-subnet-dual-homing)

---

## Troubleshooting

| Symptom | Cause | Fix |
|---------|-------|-----|
| No CSI packets (pps = 0) | WiFi not connected to AP | Check `CSI_WIFI_SSID`/`CSI_WIFI_PASS` in secrets.h |
| No CSI packets but WiFi connected with good RSSI | AP is WiFi 6 or emits HE PHY in n-mode | Test against a known-good pre-WiFi 6 router — see [AP requirements](#wifi-access-point-requirements-for-csi) |
| CSI false positives | AGC fluctuations | Run auto-calibration in quiet room |
| Build fails | Missing config files | `cp include/secrets.h.example include/secrets.h` |
| OTA fails | Unstable network | Restart device, retry. Or flash via USB |
| ETH link not up | Wrong PHY config | Check `ETH_PHY_ADDR` in platformio.ini |
| Radar disconnected | Wrong UART pins | Check GPIO32 (RX) / GPIO33 (TX) wiring |
| Web dashboard 401 | Wrong credentials | Default: admin/admin. Factory reset via GPIO 0 |

---

## Roadmap

- [x] i18n (CZ/EN toggle in web GUI) — **v4.5.1**
- [x] Fusion-driven alarm (CSI-only triggers, radar FP suppression) — **v4.5.0**
- [x] Auto-zones from reflector learning — **v4.5.0**
- [x] Event timeline with 24h heatmap — **v4.5.0**
- [x] Multi-sensor mesh verification — **v4.5.0**
- [x] NBVI subcarrier auto-selection — **v5.0.0**
- [x] MLP neural network detector (17-feature, F1=0.852) — **v5.0.0**
- [x] Adaptive P95 threshold (300-sample rolling) — **v5.0.0** (raised only; **v5.4.0** lets it lower the effective threshold too, see [CHANGELOG](CHANGELOG.md#540-poe-wifi---2026-07-15))
- [x] Auto-recalibration after quiet period — **v5.0.0**
- [x] Stuck-in-motion detection (auto threshold raise after 24h) — **v5.0.0**
- [x] Site learning (long-term quiet baseline + EMA refresh) — **v5.0.0**
- [x] Pull-based OTA from URL (HTTPS, enforced MD5, NVS phase tracking; redirects rejected since v5.0.6) — **v5.0.0**
- [x] Platform/library bump to ESP-IDF 5.5 / Arduino 3.x (pioarduino, side-by-side with 6.9.0) — **v5.1.0**
- [x] CSI site-model lifecycle (candidate / apply / rollback), pre-arm self-test, CSI tamper detection — **v5.2.0**
- [x] CSI diagnostics: decision trace, health reasons, event ring, shadow evaluation, model export/import — **v5.3.0**
- [x] Link-relative CSI threshold floor — **v5.4.0**
- [x] Core-dump read-out API, runtime operation coordinator, central secret redaction, per-service TLS trust — **v5.4.1**
- [x] Sensor-placement health warnings and fusion panel — **v5.6.0**
- [x] AsyncTCP use-after-free fix (v3.5.0 pin), ML feedback loop, heap diagnostics — **v5.7.1**
- [x] Senior audit pass, Olimex ESP32-PoE-EA board variant, state-changing requests refused over the CSI WiFi interface — **v5.7.2**
- [x] Wrap-safe MQTT publish age in Dead Man's Switch / soft-recovery — **v5.7.4**

- [x] CSRF protection, authenticated SSE, working OTA rollback, boot-loop safe mode, strongest-AP CSI Wi-Fi selection — **v5.8.4**

### Shipped in v5.8.4 (from the 5.8.0–5.8.3 soak builds)

- [x] CSRF protection for mutations, Basic auth on `/events`, stricter API input validation
- [x] OTA rollback that really rolls back, boot-loop protection with safe mode
- [x] Pull OTA read loop with idle timeout (no Task WDT on a stalled download)
- [x] AsyncTCP 3.6.1 + ESPAsyncWebServer 3.12.1
- [x] Unique default MQTT client id and hostname for fresh devices
- [x] Traceable, path-independent builds: git id in `/api/health` and `/api/version`, ELF archive per build
- [x] Wi-Fi AP selection for CSI (scan all channels, strongest AP, optional BSSID/channel pin with automatic fallback)
- [x] Wrap-safe timer audit (`millis()` arithmetic), two real bugs fixed
- [x] Local pre-push script mirroring CI (`tools/prepush.sh`) and API/docs parity check
- [x] Read-only bench check and soak log tools (`tools/bench/`)

### Near term

- [ ] Reliability: dependency update train (one step at a time, each with a soak on at least two nodes)
- [ ] Provisioning without Ethernet (configuration while only the CSI Wi-Fi is available)
- [ ] Hardware-in-the-loop harness beyond the read-only bench/soak tools (`tools/bench/`)
- [ ] Sonoff/door corroboration window for low-confidence alarms

### Later

- [ ] Modularization of the largest source files (after the bench harness exists)
- [ ] Stationary-presence detection (seated person), once the upstream ESPectre work for it is released
- [ ] Multi-node cooperation beyond the existing mesh verification
- [ ] Signed OTA images and trust store

This list is a plan, not a commitment; order and scope can change.

---

## FAQ

**Q: Do I need two WiFi networks?**
A: No. WiFi CSI uses your existing 2.4 GHz AP. The ESP32 connects to it purely for CSI capture — it doesn't use WiFi for internet. All network traffic goes through Ethernet.

**Q: Can I run without WiFi CSI?**
A: Yes. Build with `esp32_poe` environment instead of `esp32_poe_csi`. Radar detection works independently.

**Q: Does WiFi CSI work through walls?**
A: Yes, WiFi signals penetrate thin walls. CSI sensitivity decreases with distance/obstacles but can detect motion in adjacent rooms.

**Q: Why GPL-3.0 and not MIT like the other variants?**
A: WiFi CSI algorithms are based on ESPectre (GPLv3). GPL requires derivative works to maintain the same license. The radar-only variant remains MIT.

**Q: What's the detection range?**
A: Radar: up to 6m (configurable). CSI: depends on AP distance and environment — typically 3--8m with clear line of sight.

**Q: How much power does it draw — is one PoE port enough?**
A: ~100 mA at 3.3 V on the ESP side, plus the LAN8720A PHY and Si3404 PD controller. Total budget at the PoE port is ~1.5 W typical, < 3 W peak during WiFi TX. Any 802.3af (Class 0–2) port is enough; Class 3+ injectors are overkill but harmless.

**Q: Is anything sent to the cloud? Does it record audio or video?**
A: No. There is no microphone, no camera, and no cloud endpoint. CSI is processed locally on the ESP — only the *result* (presence boolean, fusion source, debug counters) ever leaves the device, and only via MQTT to *your* broker and/or Telegram to *your* bot. The firmware does not phone home, does not collect telemetry, and works fully air-gapped if you skip MQTT/Telegram.

**Q: What entities show up in Home Assistant once MQTT is configured?**
A: HA auto-discovery publishes a device with the following entities (names prefixed by your `device_id`):
- `binary_sensor.<id>_presence` — radar presence (on/off)
- `binary_sensor.<id>_csi_motion` — CSI motion detected
- `binary_sensor.<id>_csi_capture_active` — CSI capture running (diagnostic)
- `sensor.<id>_distance` — radar distance in cm
- `sensor.<id>_moving_energy` / `_static_energy` — radar energy levels
- `sensor.<id>_alarm_state` — DISARMED / ARMING / ARMED / PENDING / TRIGGERED
- `sensor.<id>_fusion_source` — `radar`, `csi`, `ml`, `radar+csi`, `csi+ml`, `all`
- `sensor.<id>_fusion_confidence` — 0.0 – 1.0
- `sensor.<id>_csi_wifi_scan` — WiFi scan state and diagnostic attributes
- `binary_sensor.<id>_eth_link` — Ethernet PHY link state (no RSSI is published over MQTT)
- `sensor.<id>_chip_temperature`, `_uptime`, `_free_memory`, `_max_alloc_heap`
- `switch.<id>_arm`, `switch.<id>_engineering_mode`
- `button.<id>_calibrate`, `button.<id>_restart`

**Q: I forgot the web admin password — can I get back in without reflashing?**
A: Yes. Hold the **GPIO 0 / BOOT** button for ≥ 5 seconds — the whole `radar_config` NVS namespace is cleared (credentials, zones, MQTT, schedule, learned model) and the device reverts to `admin` / `admin`.

**Q: How do I update the firmware over the network?**
A: Prefer **Pull OTA with MD5 and target identity checks**. Read [docs/OTA_OPERATIONS.md](docs/OTA_OPERATIONS.md) first. The safe flow is:

```bash
tools/pull_ota_deploy.sh \
  --host DEVICE_IP \
  --firmware firmware-vX.Y.Z-poe-wifi-csi.bin \
  --expect-mac EXPECTED_MAC \
  --expect-id EXPECTED_MQTT_ID
```

That is a dry-run. Add `--flash` only after the target identity and artifact hash are correct. The script serves the firmware over LAN, sends `POST /api/update/pull` with required MD5, polls status, and verifies the device comes back.

Other paths:
1. **espota maintenance window** — use `POST /api/ota/espota/prepare?seconds=120`, then run `espota.py` from the same LAN. This is mainly a recovery/test path.
2. **Multipart `/api/update`** — fallback only. It has historically been the most fragile path on ESP32 + LAN8720A under runtime load, so do not use it for sealed field devices unless the operator accepts the risk.

**If the unit has been running a long time, reboot it first** — add `--cold-reboot` to the helper (it reboots and waits for the device before pulling), or do it by hand via `POST /api/restart` / the GUI "Reboot before OTA" toggle and wait until `/api/version` answers again. Long uptime fragments the heap and loads AsyncTCP, which is the usual reason an OTA that works fresh fails on an in-service device — see [docs/OTA_OPERATIONS.md](docs/OTA_OPERATIONS.md) → "Why OTA Gets Harder the Longer a Device Has Been Running".

Rollback helps with a bad new image, but it is not enough if multiple consecutive releases contain the same OTA bug. Keep at least one independent recovery path working.

**Q: What's the difference between Auto-arm and Schedule?**
A: **Auto-arm** triggers after a configurable idle period of no presence (e.g., "arm 15 min after the last detection"). **Schedule** is wall-clock-based ("arm at 22:00, disarm at 07:00"). They can coexist — schedule sets the global window, auto-arm fills the gaps within disarmed time.

**Q: Where should I mount the radar and how far can the AP be?**
A: **Radar:** 1.8–2.4 m height, pointed slightly downward, away from large reflective surfaces (windows, mirrors, big metal). Keep ≥ 30 cm from HVAC vents and ceiling fans — moving air confuses the static-energy estimator. Use the *3-min static reflector learning* on first install. **AP for CSI:** anywhere with RSSI ≥ −75 dBm at the device. Closer is fine, but right next to the AP can cause AGC saturation — 2–10 m is the sweet spot. Through one drywall is fine, two walls reduces sensitivity, three is the practical limit.

**Q: Can I run multiple devices in the same house?**
A: Yes. Each device gets a unique `device_id` (auto-derived from MAC) so HA discovery topics don't collide. For *cross-node alarm verification* (one zone covers a hallway, another covers a room — alarms only count if both agree within 5 s), enable **Mesh verification** in the Network tab and point all nodes at the same MQTT broker. Heartbeat + 60 s alive / 3 min timeout is included by default.

---

## Development History

| Version | Highlights |
|---------|-----------|
| v3.9.5-poe-wifi | Initial fork with WiFi CSI basic implementation |
| v4.0.x-poe-wifi | Ethernet hardening, OTA rollback, chip temp monitoring |
| v4.1.0-poe-wifi | Static IP, scheduled arm/disarm, CSV export |
| v4.1.1-poe-wifi | ESPHome 2026.3 audit hardening |
| v4.1.3-poe-wifi | ESP32Async HTTP library swap for stability |
| v4.1.4-poe-wifi | CSI runtime config, GUI tab, diagnostics |
| v4.2.0-poe-wifi | ESPectre port: Hampel, low-pass, CV normalization, DNS traffic gen, breathing hold, HT20/11n, entry/exit path validation, event timeline, 50ms radar tick |
| v4.5.0-poe-wifi | Fusion alarm (CSI-only trigger, radar FP suppression), auto-zones from learning, event timeline UI with 24h heatmap, OTA delay fix, traffic gen tuning (port/ICMP/PPS), mesh verification, supervision heartbeat |
| v4.5.1-poe-wifi | CZ/EN language toggle (i18n), DMS millis() overflow fix (49-day crash), GUI traffic generator controls |
| v4.5.3-poe-wifi | OTA hardening: static auth flag (fixes 64KB Digest re-auth stall), `Update.end` guarded by `hasError()`, `Update.abort()` on error path; bound-checked HTTP body uploads |
| v4.5.4-poe-wifi | DSER + PLCR per-packet CSI features (Uni-Fi arXiv 2601.10980); RSSI health warnings (>-40/<-70 dBm) |
| v4.5.5-poe-wifi | Fix Engineering Mode initial state publish (HA showed Unknown until toggled) |
| v4.5.6-poe-wifi | MQTT recovery hardening — publish fail-streak disconnect, 2-min soft-recovery reconnect, failed-while-connected buffering, `lastPub.*` cache gated on publish success, publish-health diagnostics in `/api/health` |
| v5.0.0-poe-wifi | **Major release.** Site learning + EMA refresh, MLP classifier (F1=0.852), 3-way radar+CSI+ML fusion, NBVI subcarrier auto-selection, adaptive P95 threshold, stuck-motion auto-raise, BSSID-change baseline reset, AP compatibility probe (`ht_ltf_seen`). Pull-based OTA endpoint, cold-reboot-before-OTA GUI flow, Network/Schedule/Timezone tabs, config export/import, MQTT heartbeat topic, Telegram test endpoint, radar Bluetooth disable-on-boot. All JSON HTTP responses streamed via `AsyncResponseStream` to fix endpoint failure under sustained polling on weak-RSSI deployments. Static-zone false-alarm sticky filter. |
| v5.0.1-poe-wifi | Pull-OTA hardening (URL whitelist, MD5 verification, timeout fix), alarm and runtime stability (mutex timeouts, frame clamping, baud fallback, event flush fix), MQTT offline buffer raised to 200 slots. |
| v5.0.2-poe-wifi | **OTA reliability:** MQTT heap fragmentation during upload fixed; pull-OTA endpoint shadow bug fixed (`AsyncURIMatcher::exact`); write-buffer crash on large JSON responses fixed (Basic auth for heavy endpoints). **New:** ARM_HOME mode, pre-trigger event ring buffer, RTC crash-uptime tracker, `/healthz` unauthenticated liveness probe, `xTaskCreatePinnedToCore` failure handler. |
| v5.0.3-poe-wifi | i18n fix: `gate_legend` Czech translation; gate tab corrupted HTML repaired. |
| v5.0.4-poe-wifi | **Security hardening:** MQTT alarm PIN guard (`CMD:pin` format, `/api/security/mqtt-pin` endpoint); ARM blocked in dashboard on default credentials; HTTP security headers (`X-Frame-Options`, `X-Content-Type-Options`, `Referrer-Policy`). Default dashboard language changed to English. OTA password moved out of committed `platformio.ini`. |
| v5.0.6-poe-wifi | **OTA field-service hardening:** enforced Pull OTA MD5 integrity (fixed a `setMD5`/`begin` call-order bug that silently skipped hash verification — any binary used to flash); redirects no longer followed (SSRF / auth-token-leak guard); unified OTA runtime owner + main-loop watchdog cleanup; `/api/ota/status` and espota maintenance window; guarded `tools/pull_ota_deploy.sh` deploy helper with target identity checks and `--cold-reboot` for long-uptime units. See [docs/OTA_OPERATIONS.md](docs/OTA_OPERATIONS.md). |
| v5.0.7-poe-wifi | **Quick wins:** new `/metrics` Prometheus endpoint (heap, chip temp, radar health, ETH/MQTT/alarm state, fusion confidence, CSI stats) for Grafana dashboards; per-IP brute-force lockout on web auth (`429` + `Retry-After`, exponential backoff 30 s → 15 min); first automated native unit tests (`pio test -e native`, Unity) and cppcheck static analysis in CI. |
| v5.0.8-poe-wifi | **OTA & config reliability:** fixed the "empty reply" / 180 s hang on authenticated OTA and config-import (the AsyncWebServer fork authenticated *after* buffering the body — now stateless preemptive Basic + close-on-auth-fail); config-import now actually applies string fields (ArduinoJson `is<String>()` returned false for JSON strings → switched to `is<const char*>()`); out-of-coverage WiFi diagnostics always exposed over `/api/csi` (link state, reconnects, disconnect reason — pullable over Ethernet, no serial); 8 MB flash board variant (`esp32_poe_csi_8mb` + `partitions_8mb.csv`). Pull OTA validated end-to-end on a remote node. |
| v5.0.15-poe-wifi | **Sensor visibility:** main dashboard splits the status card into MW radar and WiFi CSI sections with explicit `CSI offline` / `No data` / `idle` / `motion` states; CSI data-starvation detection (logs `CSI data lost`/`restored`, exposed as `csi_data_ok` + Prometheus metric); radar CSI-only latch (`radar_monitoring_disabled`) stops log spam on radar-less units; radar readout shows `Radar disconnected` / `—` instead of stale zeros / `NaN`; full CZ/EN localization parity. |
| v5.0.16-poe-wifi | **Dashboard polish:** radar-aware UI hides all microwave-radar chrome on CSI-only units (distance gauge, radar health rows, Restart/Reset buttons, Gate sensitivity / Zones tabs, radar-only fields) and promotes WiFi CSI to the main readout, with a reveal link for the hidden controls; masonry card layout packs cards vertically (no large empty areas); collapsible expert sections so the CSI tab opens as a short overview; fixed language not applied on load (`window.onload = init` overrode `<body onload>`, so `applyLang()` never ran — English by default); telemetry-flicker fix on partial frames. |
| v5.0.17-poe-wifi | **Dashboard organization:** Basic tab reorganized — expert radar fields (gate Min/Max with cm readout, hold time, diagnostics, BT warning, calibration) moved into a collapsed radar-only "Advanced radar configuration" section, leaving device name, sensitivity and LED on top; placeholder localization via new `data-i18n-ph` mechanism (12 cs/en keys); CSI metric labels humanized — human description first, technical term in parentheses (composite, variance, exit multiplier, DSER/PLCR expansions in ML help). |
| v5.1.0-poe-wifi | **ESP-IDF 5.5 / Arduino 3.x migration:** firmware now builds on the community pioarduino platform (Arduino-ESP32 3.3.9 / ESP-IDF 5.5.4) via new `esp32_poe_csi_idf5` / `esp32_poe_csi_idf5_8mb` envs **alongside** the legacy espressif32@6.9.0 stack, with `ETH.begin()` / `esp_task_wdt_init()` ported behind `ESP_ARDUINO_VERSION_MAJOR` guards. **Fusion/MQTT/radar fixes** hardened on a live CSI-only node: stale-CSI fusion gate (radar-only fallback on CSI starvation), radar un-veto on the armed path, radar recovery give-up latch, MQTT fail-fast on half-open sockets (IDF 5 watchdog fix), IDF 5 watchdog hygiene (`wdtResetSafe()`), and FUSION DBG rate-limit. **Telemetry diet:** change-gated CSI MQTT metrics (~720 → ~50 msg/min), SSE queue cap 32 → 8, default entry delay 30 s → 0. New stdlib-only `tools/smoke_test.py` (8 ordered live-device checks). |
| v5.1.1-poe-wifi | **Site-learning API fix:** `POST /api/csi/site_learning` rejected-unknown-action guard — the handler never read the `action` parameter documented since v5.0.0, so calls like `?action=stop` or `?action=status` fell through to the default branch and silently **started** a 48 h learning run; `action=start|stop` are now accepted as aliases and any other `action` value returns `400 Bad Request`. README/FIRST_BOOT API docs corrected to the real parameters (`duration_s`/`duration_h`, `stop=1`, `clear_model=1`, status via `GET /api/csi`). `tools/smoke_test.py` gained a `site_learning` contract check (3 sub-checks, `--skip-learning` flag). |
| v5.2.0-poe-wifi | **CSI site-model lifecycle:** long-term site learning now finalizes to a **candidate**, not the active model — an operator reviews and `apply`s it (keeps the old model as `previous` for one-click `rollback`). New three-slot model manager (`CsiModelManager`, checksummed + atomic), `/api/csi/site_model/*` API + dashboard panel, quality report (p50–p99, clamp reason). **Hardening:** pre-arm health self-test (radar/CSI/model/clock/MQTT warnings, never a veto), CSI-side tamper detection (packet collapse / frozen capture), and an event confidence fingerprint (`fusion_src`/`confidence`/`var_ratio`/`ml_prob` on every logged alarm). |
| v5.3.0-poe-wifi | **CSI diagnostics (P1):** five read-only forensics features answering *"why didn't the alarm fire?"* — decision trace (`/api/csi/decision`), health reasons + 0–100 score (`/api/csi/health`, motion=false ≠ healthy), a 256-slot RAM event ring (`/api/csi/events`), shadow evaluation of a candidate model with **no alarm effect** (`/api/csi/shadow`), and model export/import between nodes (`/api/csi/site_model/export\|import`, import lands as candidate only). Detection, alarm and MQTT control behavior unchanged. |
| v5.3.1-poe-wifi | **Event-ring first-night fixes:** `HEALTH_CHANGE` events debounced (`CsiHealthDebounce`, ~10-tick hold) so a boundary-oscillating `packet_rate_unstable` flag no longer floods the 256-slot ring and evicts real motion edges; health transitions now evaluated even when the CSI window is empty, so a starved link is reported instead of logging nothing. Detection/alarm/API behavior unchanged. |
| v5.4.0-poe-wifi | **Detection-sensitivity release.** Link-relative variance floor replaces the fixed `0.005` that masked real walking peaks on strong WiFi links (`csiModelRelativeFloor()`, `max(1e-4, 3× the link's own learned quiet-mean variance)`); adaptive P95 may now *lower* the effective threshold, not only raise it; hysteresis default 0.7 → 0.5. **Fixes:** ML motion vote gated by the packet-rate floor (`csiMlVoteTrusted()` — no more `ml_probability` saturation on a starved link) and alarm forensic `var_ratio` divided by the effective (not the legacy static) threshold. **Traffic gen** defaults to ICMP (ISP routers throttle UDP:7 as a DDoS heuristic). **Added:** runtime NBVI toggle (`POST /api/csi?nbvi=0\|1`) and a retained planned-maintenance MQTT topic (`security/<device>/maintenance`) so HA can distinguish a planned reboot/OTA from a real offline/tamper event. |
| v5.4.1-poe-wifi | **Crash-forensics + reliability-first release.** Core-dump read-out API (`GET /api/coredump`), system-log persistence across panic/reset, ML-saturation guard (`ml_saturated`). Full reliability roadmap: model-lifecycle correctness + disarm-PIN hardening (Release A); a single `RuntimeOperationCoordinator` serializing OTA / WiFi scan / calibration / site-learning with unified status (`GET /api/operation/status`, retained `security/<device>/system/operation`, HA sensor, fail-closed `409` on conflict) (Release B); central log/export secret redaction + per-service TLS trust management (write-only CA PEM in NVS via `/api/{ota,mqtt,telegram,discord,webhook}/trust`, all HTTPS fail-closed) (Release C). Nearby-WiFi scan in the CSI dashboard (`POST /api/csi/wifi/scan`). 213/213 native tests, all five shipped builds green. |
| v5.5.0 | **Fusion liveness + HA explainability.** Passive radar↔CSI cross-modal desync health warning; opt-in 8 s low-confidence corroboration gate before the unchanged AlarmFSM; retained alarm reason with radar/CSI/ML attributes; `Empty`/`Home`/`Paranoid` security preset over API, MQTT and HA select. 228/228 native tests, all five shipped builds green. |
| v5.6.0 | **Placement-awareness + fusion explainability + concurrency/persistence hardening.** CSI sensor-placement health warnings (`rssi_too_strong` near-field saturation, `rssi_too_weak` faint link); a live fusion explainability dashboard panel (per-modality radar/CSI/ML bars + confidence gauge + plain-language reason). Race/atomicity fixes: CSI model-import and continuous-EMA slot writes serialized on the `csi_proc` worker (no torn `_active` / spurious `STORE_FAILED`), and all-or-nothing `/api/config/import` (rollback journal instead of a half-written auth/network state). Multi-day dual-node soak (32 h+ armed on production, zero triggers/crashes); 240/240 native tests, all five shipped builds green. |
| v5.7.0 | **Reliability release, driven by a multi-day field soak.** Heap decisions read the inflated `MALLOC_CAP_INTERNAL` capability instead of the byte-addressable `MALLOC_CAP_8BIT`, so the web low-heap gate never closed (`close_count: 0` across nine field OOM deaths) — both capabilities now reported side by side in `/api/health` → `heap{}`. A sleeping dashboard tab could hold ~48 kB in its SSE queue (a dead `SSE_MAX_QUEUED_MESSAGES` override, since PlatformIO `build_flags` replace rather than extend an inherited list) — now bounded, with a backlog gate and `sse{}` counters. MQTT could silently leave over the weak CSI WiFi radio instead of Ethernet on a flat LAN; `EthDefaultNetifPolicy` re-asserts Ethernet and reconnects MQTT only on a genuine routing change. Plus dirty-boot outage alerts, a selectable P95/P99 adaptive CSI percentile, an Ethernet flap-rate counter, CSI starvation gating, and runtime webhook provisioning. Seven-day field soak (177 h, zero reboots); 376/376 native tests, all five shipped builds green. |
| v5.7.1 | **AsyncTCP use-after-free fix.** Rejecting a connection under concurrent HTTP/SSE load could free an `AsyncClient` object while a queued async-TCP event still referenced it, crashing the node — traced to a bug already fixed upstream (`ESP32Async/AsyncTCP#118`) months after this project's pinned version; bumped v3.4.10 → v3.5.0. Also trims temporary allocations out of `/api/health`, recalibrates the web admission heap floor against the node's real steady-state free heap, and adds an on-device CSI/ML feedback loop (`POST /api/csi/feedback`, paginated `GET /api/csi/feedback/export`) for false-alarm labeling and offline retrain. Hardware MQTT alarm-router test, bounded HTTP/SSE load across five concurrency/SSE combinations, and a clean 24-hour quiet soak (1434 samples, zero reboots); 412/412 native tests, all five shipped builds green. |
| v5.7.2 | **15-issue senior audit pass.** Four critical crash paths fixed: uninitialized `RadarData` could trigger a false sabotage alarm off garbage stack memory, a heap use-after-free in `CSIService::setWindowSize()`, a FreeRTOS task-handle use-after-free in the CSI traffic generator, and `LD2412Service` holding its mutex 2.5 s during radar recovery starving every reader. Plus SSE/web-admission starvation, an unmutexed concurrent MQTT publish path, a live-read zone-vector data race, a permanent radar latch-off on transient dropouts, wasted SSE broadcast allocations at zero clients, an `/api/events/csv` OOM risk and missing CSV-injection sanitization, excess `EventLog` file reopens, a Dead Man's Switch `millis()` overflow (~30 days uptime), hidden struct padding corrupting a model's CRC32, truncated peer IDs, and missing atomics on a couple of cross-task flags. Adds a second supported board (Olimex ESP32-PoE-EA, `esp32_poe_csi_4mb`) and blocks state-changing requests (arm/disarm, config, OTA) over the CSI WiFi interface — only read-only `GET` still works there, as a fallback when Ethernet is down. A same-day self-audit then caught `/api/update`'s own raw auth check bypassing that gate and the brute-force lockout; fixed and verified live. A second independent audit found and fixed 8 more issues: stale radar data reported as fresh, auto-arm ignoring CSI-only presence, a recovery/command UART race, a CSI command slot that could wedge permanently, two snapshot NVS type mismatches, restore ignoring write failures, a concurrent-upload race on the live UI file, and a Pull-OTA URL check bypassable via a crafted DNS name — see CHANGELOG. 417/417 native tests, all six shipped builds green. |
| v5.7.4 | **MQTT publish-age fix.** The Dead Man's Switch and MQTT soft-recovery computed the publish age with an unsigned subtraction that wrapped when the publisher task stamped a few ms after `loop()` sampled the time, causing a forced reconnect on every pass. Now computed by a wrap-safe helper at every call site, with the long-outage case kept stale; native tests extended (v5.7.3 was never released). |
| v5.8.0–5.8.3 | Internal soak builds (untagged), shipped as part of v5.8.4. |
| v5.8.4 | **Security + reliability release.** CSRF protection (`Origin` must match `Host`), Basic auth on the `/events` SSE stream, stricter validation on auth/network/security/zones/`mqtt_id`. OTA rollback fixed (the Arduino core marked every image valid before `setup()`), boot-loop protection with safe mode and rollback, Pull OTA idle timeout instead of a Task WDT, MQTT offline buffer that fits alarm events, EU/US/AU DST rules for time-zone presets, `reboot_inhibit` default OFF. Cooperative radar-task pause, `PubSubClient` mutex, web server started after services. CSI Wi-Fi joins the strongest AP with optional BSSID/channel pin and fallback; unique default hostname/MQTT id; git build id; gzip-embedded dashboard; AsyncTCP 3.6.1 / ESPAsyncWebServer 3.12.1. Soaked 25–62 h on three nodes with zero restarts. |
---

## Related Projects

- **[multi-sensor-fusion](https://github.com/PeterkoCZ91/multi-sensor-fusion)** — Python service that fuses this node's MQTT output with additional LD2412 / LD2450 nodes, standalone WiFi CSI (ESPectre), and Home Assistant sensors into a single weighted-average presence confidence per room. Ships with data-driven weight tuning tools.
- **[HLK-LD2412-security](https://github.com/PeterkoCZ91/HLK-LD2412-security)** — The WiFi variant of the LD2412 node.
- **[HLK-LD2412-POE-security](https://github.com/PeterkoCZ91/HLK-LD2412-POE-security)** — The PoE variant without CSI.
- **[HLK-LD2450-security](https://github.com/PeterkoCZ91/HLK-LD2450-security)** — Sister project using the 2D LD2450 radar.
- **[espectre](https://github.com/francescopace/espectre)** — The upstream standalone WiFi CSI motion detection project this firmware's CSI pipeline is based on.

---

## Acknowledgments

- **[Trent Tobias (tobiastl)](https://github.com/tobiastl)** — [LD2412 Arduino library](https://github.com/tobiastl/LD2412) (MIT). Upstream of `lib/LD2412_Extended/`, which adds ring buffer, UART state machine, statistics, checksum validation, non-blocking getAck, and millis() overflow handling on top of the original serial protocol implementation.
- **[Francesco Pace](https://github.com/francescopace)** — [ESPectre](https://github.com/francescopace/espectre) WiFi CSI motion detection (GPLv3). CSI algorithms, filtering pipeline, and traffic generation concepts ported to this project.
- **[ESP32Async](https://github.com/ESP32Async)** — Community fork of AsyncTCP and ESPAsyncWebServer.
- **[HLK-LD2412](https://www.hlktech.net/)** — Hi-Link 24 GHz FMCW mmWave radar module.
- **[Tasmota/Staars](https://github.com/Staars)** — LD2412 community protocol research.

---

## Development & Testing

Since v5.0.7 the project has native unit tests and static analysis — both run locally and in CI on every push/PR.

```bash
# Native unit tests (no hardware needed — pure-logic headers tested on the host)
pio test -e native

# Static analysis (same invocation as CI)
bash tools/run_cppcheck.sh
```

| Check | What it covers |
|-------|----------------|
| `test/test_auth_lockout` | Per-IP lockout state machine — thresholds, exponential backoff, window reset, `millis()` wraparound, LRU eviction |
| `test/test_metrics_text` | Prometheus text builder — format, type annotations, conditional CSI block, truncation safety |
| `tools/run_cppcheck.sh` | cppcheck (`warning,performance,portability`) over `src/` and `include/services/`; false positives are suppressed inline with a documented reason |

New pure logic should go into Arduino-free headers under `include/services/` (see `AuthLockout.h`, `metrics_text.h`) so it can be unit-tested in `[env:native]`. CI builds all six firmware environments listed in `.github/workflows/build.yml` (`esp32_poe`, `esp32_poe_csi`, `esp32_poe_csi_8mb`, `esp32_poe_csi_4mb`, `esp32_poe_csi_idf5`, `esp32_poe_csi_idf5_8mb`) plus the checks above; `tools/prepush.sh` reproduces them locally. The suite currently has 531 native test cases (`pio test -e native`).

---

## Contributing

Contributions are welcome! Please:

1. Fork the repository
2. Create a feature branch (`git checkout -b feature/my-feature`)
3. Commit your changes
4. Push to the branch (`git push origin feature/my-feature`)
5. Open a Pull Request

For bug reports, please include: firmware version, serial log output, and steps to reproduce.

### Community

Have a question, an idea, or want to show off your deployment? Join the conversation in [**GitHub Discussions**](https://github.com/PeterkoCZ91/HLK-LD2412-POE-WiFi-CSI-security/discussions) — use **Q&A** for help with builds and configuration, **Ideas** for feature requests, and **Show and tell** to share your setup. Please keep [Issues](https://github.com/PeterkoCZ91/HLK-LD2412-POE-WiFi-CSI-security/issues) for confirmed bugs.

---

## License

This project is licensed under the **GNU General Public License v3.0** — see [LICENSE](LICENSE) for details.

WiFi CSI detection algorithms are based on [ESPectre](https://github.com/francescopace/espectre) by Francesco Pace, licensed under GPLv3.

The radar-only variants ([HLK-LD2412-security](https://github.com/PeterkoCZ91/HLK-LD2412-security), [POE-2412-security](https://github.com/PeterkoCZ91/POE-2412-security)) remain MIT-licensed.
