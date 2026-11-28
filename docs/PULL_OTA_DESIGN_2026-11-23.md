# Design: pull OTA with a manifest, SHA256 and post-boot health validation (E4)

Status: design only, no endpoints implemented. Date 2026-11-23.

## 1. Goal

The node downloads an image from a URL over TLS, verifies the SHA256 from a
manifest before it switches the boot partition, starts only on an explicit
PIN-protected trigger, never from the WiFi interface (unless the existing
interface gate allows it), and after the restart confirms itself (mark_valid)
only after N seconds of healthy MQTT/web. Otherwise the bootloader falls back
to the previous slot.

## 2. Inventory of the existing OTA paths (checked in code)

| Path | Where | Note |
|---|---|---|
| ArduinoOTA / espota (UDP 3232) | `src/main.cpp` onStart, `begin()`, `handle()` in loop | password = `auth_pass`, runs through the runtime operation coordinator |
| HTTP upload `POST /api/update` | `src/WebRoutes.cpp` (Update.begin/write/end) | unreliable in the field (stalls at 64 KB), fallback only |
| Pull `POST /api/update/pull` | `WebRoutes.cpp` | JSON `{url,auth,md5}`, MD5 mandatory (`Update.setMD5` after `begin()`), no redirects, 16 KB task, state in NVS (`ota_phase/ota_msg/ota_err/ota_url/ota_ts`), `GET /api/update/pull/status` |
| Trust CA `GET/POST /api/ota/trust` | `WebRoutes.cpp` | one PEM in NVS `ota_tls_ca`, write-only; `OtaTlsTrustPolicy.h` + `test/test_ota_tls_trust_policy` |
| URL whitelist `isPrivateLanUrl` | `WebRoutes.cpp`, `PrivateLanUrlPolicy.h` | RFC1918 + .local/.lan (resolved) only; residual DNS-rebinding risk is noted in a comment |
| Interface gate | `WebRoutes.cpp` `interfaceGate()`, called by `checkAuth`/`checkAuthBasic` | non-GET requests received on the local WiFi IP get 403 |
| Slot state | `/api/diag` field `ota_state` | read-only |

Documentation drift: `docs/OTA_OPERATIONS.md` claimed HTTPS uses
`setInsecure()`; the code uses `setCACert()` and returns 409 without a CA.

Gaps: pull verifies only MD5 (collision-prone, unsigned); there is no OTA PIN
(`sec_mqtt_pin` covers the MQTT alarm only); the pull task does not choose the
outgoing interface (on a dual-homed node it may leave over WiFi); `ota_url` in
NVS is redacted.

## 3. Rollback (audit)

See section 7 (audit results). Summary: a new image was marked valid
unconditionally in `initArduino()`; fixed by deferring validation (in this
release, `OtaRollbackPolicy.h`).

## 4. Pull OTA v2 design

### Flow
1. `POST /api/ota/pull2` (Basic auth + `interfaceGate` + PIN) with body `{manifest_url, pin}`.
2. Download the manifest over TLS (CA from `ota_tls_ca`), 2 KB limit. Manifest JSON:
   `{ "version":"5.7.5", "env":"esp32_poe_csi", "flash":"16MB", "size":N,
   "sha256":"<64 hex>", "url":"<relative or same host>", "min_version":"5.7.0" }`.
3. Checks: `env`/`flash` match the running build (prevents flashing a 4 MB image
   onto a 16 MB node), `size` <= slot size (`esp_ota_get_next_update_partition`),
   `version` != running, image URL on the same host as the manifest (no
   redirects, existing rule).
4. Stream into flash while computing SHA256 with `mbedtls_sha256` (already
   linked for MQTTS). Arduino `Update.end()` switches the boot partition
   itself, so use `esp_ota_begin/write/end` directly and call
   `esp_ota_set_boot_partition()` only after the SHA256 matches. `Update` MD5 is
   then no longer needed.
5. On success `esp_ota_set_boot_partition`, store `ota_pending_ver` in NVS,
   reboot (reuse the existing `g_otaRebootForce`).
6. After boot the image is PENDING_VERIFY; the loop confirms it only after N s
   of healthy state (`OtaRollbackPolicy.h`). Any reset before that = rollback.

### PIN
A separate NVS key `ota_pin` (min. 6 characters), settable only over
Ethernet + auth, constant-time comparison, its own lockout via the existing
`AuthLockout`, never in logs/URLs (POST body only, same pattern as
`sec_mqtt_pin`). Without a PIN the endpoint is disabled (403), not open.

### Interface
The trigger passes `interfaceGate` (WiFi => 403). Outgoing download: before
starting, check `ETH.hasIP()` and that the target is reachable via the ETH
netif (`ETH.localIP()` in the same subnet / default netif = ETH; see
`test_eth_default_netif`). Otherwise reject with 409. Also handle DNS
rebinding: resolve once, connect to the pinned IP with SNI/hostname for
certificate verification.

### Reuse
`OtaTlsTrustPolicy.h`, `ota_tls_ca`, `/api/ota/trust`, `isPrivateLanUrl`,
runtime operation coordinator (`otaRuntimeTryBegin`, owner PULL), NVS status
keys and `/api/update/pull/status`, `g_otaRebootForce`,
`configSnapshot->saveSnapshot`, heap gate (`HeapGatePolicy`, `TlsMemoryPolicy`
to check free memory before TLS).

### New
Endpoint `/api/ota/pull2` (status extended with `sha256_ok`, `phase`), PIN
logic, manifest parser (pure header `OtaManifestPolicy.h`: field validation,
env/flash/size, hex length), streaming SHA256, manual `esp_ota_*`.

## 5. Failure handling

| Situation | Behaviour |
|---|---|
| TLS/CA error, certificate mismatch | fail before download, boot partition untouched |
| invalid manifest / env or flash mismatch | 400, nothing written |
| interrupted download, short stream | `esp_ota_abort`, slot not switched |
| SHA256 mismatch | `esp_ota_end` without `set_boot_partition`, state `failed` |
| not enough heap for TLS | rejected (409) before start |
| power loss during write | running slot intact, otadata unchanged until the end |
| new image fails to start / crashes before mark_valid | bootloader switches back to the old slot after reset |
| new image runs but MQTT never comes up | stays PENDING; a DMS reset => rollback (see decisions) |
| manual restart within N s after OTA | rollback to the old image (warn in UI/docs) |
| both slots bad | USB flash needed; rollback is not a guarantee (see `OTA_OPERATIONS.md`) |

## 6. Test plan

Native: `test_ota_rollback_policy` (done), new `test_ota_manifest_policy`
(parser, boundary values, wrong hex length, env/flash mismatch, size > slot),
`test_ota_pin_policy` (lockout, constant time, empty PIN = disabled).
Hardware-in-the-loop: OTA of a good image => `ota_state=valid` after N s; image
with `abort()` in setup => back on the old slot after reset with the old slot
`valid`; image with a bad SHA256 => not switched; pull over WiFi => 403; reset
within the window => rollback.

## 7. Rollback audit results (verified)

- `CONFIG_APP_ROLLBACK_ENABLE=y` and `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` in
  the framework's `tools/sdk/esp32/sdkconfig` for Arduino 2.0.17 / IDF 4.4
  (platform 6.9.0). The same `=y` in the pioarduino 3.3.9 sdkconfig
  (`framework-arduinoespressif32-libs/esp32/sdkconfig`).
- Arduino core `cores/esp32/esp32-hal-misc.c`: on PENDING_VERIFY,
  `initArduino()` calls `esp_ota_mark_app_valid_cancel_rollback()` right away
  unless the weak `verifyRollbackLater()` returns true. Nothing in `src/`
  overrode it, so the image was valid before `setup()`. The old 60 s block in
  `main.cpp` was dead code: the state was no longer PENDING_VERIFY.
- Consequence: a crash after application start (after `initArduino`) did not
  trigger a rollback.
- Not verified: that the precompiled bootloader on devices in the field is a
  rollback-enabled build (only sdkconfig was checked, not the binary on the
  chip); the bootloader's PENDING_VERIFY -> ABORTED -> other slot behaviour is
  taken from the ESP-IDF documentation, not from local source.
- Partition tables `partitions_{4,8,16}mb.csv`: otadata + app0/ota_0 +
  app1/ota_1, i.e. two OTA slots, so rollback has somewhere to go.

## 8. Size estimate

Manifest parser + PIN + `esp_ota_*` + SHA256 glue: ~6-10 KB flash (ArduinoJson,
mbedtls SHA256, HTTPClient and WiFiClientSecure are already in the image for
the existing pull). Heap: manifest 2 KB + TLS buffers (~40-50 KB peak, as
today). Run `tools/check_size_budget.sh` for the 4 MB variant before
implementing (tight, ~11 % headroom).

## 9. Open decisions

1. Active rollback after a deadline when MQTT stays unhealthy (today only
   passively through a reset).
2. Window length N (currently 60 s = `TIMEOUT_OTA_VALIDATION_MS`) and whether a
   manual restart inside the window should cause a rollback.
3. A signed manifest (Ed25519) instead of a SHA256 delivered over the TLS
   channel alone.
4. Whether to keep the old `/api/update/pull` with MD5 next to v2 or replace it.
