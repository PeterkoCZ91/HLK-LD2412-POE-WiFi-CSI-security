# Audit millis() / timestamp wrap (49.7 days), 2026-11-23

Scope: every millis()/micros()/esp_timer use and stored uint32/unsigned long
timestamp in src/ and include/ (about 150 call sites). On ESP32 `unsigned long`
is 32 bit. The v5.7.4 DMS bug (dmsPublishAgeMs) is known and not re-audited.

Method: grep of all time sources, then reading each consumer for (a) subtraction
order, (b) `now < / > deadline` comparisons, (c) `+ interval` stored as deadline,
(d) stamp written by another task after `now` was sampled (the DMS class),
(e) timestamps held in int / narrowed, (f) stale stamp aliasing after 2^32 ms.

## Result: 2 real bugs fixed, rest safe or theoretical

| file:line | pattern | risk | verdict |
|---|---|---|---|
| src/services/CSIService.cpp:2026 (+1947, 2040) | `now < _wifiScanNextStartAttemptMs`, deadline = millis()+350 | deadline wraps to small value near rollover, wait skipped, scan start retried up to 350 ms early (busy-driver retry budget burnt) | REAL, fixed: deadlineReached() |
| src/services/TelegramService.cpp:230, 384 | `_muteDuration` never cleared after expiry, `(millis()-start) < duration` | after 49.7 days the old /mute re-arms and silently drops Telegram alerts for 10 min | REAL, fixed: expired mute cleared in task loop, timerRunning() |
| include/services/DmsPolicy.h | stamp after `now` | known | fixed in v5.7.4, not touched |
| src/main.cpp:206-250 supervisionPeerSeen/Check | `now - peers[i].lastSeen` | stamp written in MQTT callback, same main-loop task, `now` sampled inside supervisionCheck | safe (same task) |
| src/main.cpp loop() ~1498-2600 (`now - x`) | `now` sampled once at top, stamps by loop itself | stamps from MQTT callback run later in same pass, but only DMS reads such a stamp | safe (DMS covered) |
| src/main.cpp:1486 espota window | `(long)(now - until) >= 0` | signed compare, correct | safe |
| src/main.cpp:556,585 ETH watchdog | `millis() - ethDownSince`, 0 sentinel | sentinel hits only at millis()==0 | safe |
| src/main.cpp:642-645, 917 | `millis() - start < N` | correct | safe |
| src/WebRoutes.cpp:612, 2059 | age = millis() - stamp, stamp read before millis() | stamp from other task can only be older | safe |
| src/WebRoutes.cpp:2089-2090 /healthz, 2624-2637 /api/ota/status | `now` sampled before stamp read; OTA progress stamped by loop task | one-off absurd age field in diagnostics (race of microseconds); no control flow | theoretical, cosmetic, not fixed |
| src/WebRoutes.cpp:3576 | `millis() - _uploadStartMs > 30000` | correct | safe |
| src/WebRoutes.cpp:4182 | `(uint32_t)(millis() - inf.uptimeMs) > MAX_AGE` | inference copied first | safe |
| src/services/CSIService.cpp:1196-1209, 1394-1402, 1488, 1602-1619, 1780, 1996, 2175, 2290, 2612, 2635 | `now - last >= N` unsigned | correct | safe |
| src/services/CSIService.cpp:1602-1609 `_lastPublishMs` stamped at :1980 | stamp from HTTP task on scan failure paths could land after `now` | one packet-rate sample ~0 into EMA, window microseconds | theoretical, not fixed |
| include/services/CSIService.h:147,189,289 | `millis() - stamp` with fresh millis() | correct | safe |
| src/services/CSIService.cpp:530-586 esp_timer | int64 microseconds | no wrap in 292k years | safe |
| src/services/CSIService.cpp:2210, 2161, 2221 | durations up to 7 d + 60 s | below 2^31, signed compare in RuntimeOperationCoordinator OK | safe |
| include/services/RuntimeOperationCoordinator.h:112 | `(int32_t)(now - last) <= (int32_t)timeout` | negative age (late stamp) = not timed out | safe |
| include/services/AuthLockout.h:32,40,52,75,88 | signed deltas, `now + lockMs` deadline compared via int32 | correct | safe |
| include/services/AlarmFSM.h:97-108 | `(uint32_t)(now - start) >= delay` | correct | safe |
| include/services/{CorroborationWindow,CrossModalLiveness,CsiMlSaturation,EthDefaultNetifPolicy,EthLinkFlapTracker,HeapSkipTracker,WebAdmissionPolicy,NotificationCooldownPolicy}.h | unsigned subtraction | correct | safe |
| src/services/SecurityMonitor.cpp:46-1014 (`now - _lastX > N`) | unsigned subtraction; 0 sentinels (`_zeroEnergyStart`, `_loiterStart`, `_lastHeartbeat`) | sentinel collides only at millis()==0 | safe |
| src/services/SecurityMonitor.cpp:51, 71-78 | lo16 stamps, 5 s window | wraps every 65 s, subtraction in uint16 | safe |
| src/services/LD2412Service.cpp:196-580 | explicit `(unsigned long)(now - x)` | correct | safe |
| src/services/LD2412Service.cpp:954-955 | `elapsed * 100` in unsigned long | overflows after 11.9 h elapsed, but only reached while `_learnActive` (<= 180 s) | theoretical |
| src/services/MQTTService.cpp:217, EventLog.cpp:68, TelegramService.cpp:119, BluetoothService.cpp:78 | `now - last > N` | correct | safe |
| src/services/{LogService,EventLog,NotificationService,MlFeedbackStore,ConfigSnapshot,MQTTOfflineBuffer}.cpp | `millis()/1000` as pseudo-timestamp when no NTP | resets at reboot, wraps at 136 d of seconds; display only | safe |
| src/main.cpp:414, 1503, WebRoutes.cpp:2408 | uptime seconds persisted in NVS/RTC (uint32) | 136 years | safe |

Accepted limitation (aliasing, not fixed): every `now - lastStamp < window`
cooldown (NotificationCooldownPolicy, SecurityMonitor cooldowns, HeapSkipTracker)
reads a stamp older than 49.7 days as fresh. It needs the same event type to
fire exactly 49.7 days apart (window 5 min to 2 h), so impact is a rare
suppressed or duplicate notification. Fixing needs per-slot "valid" epochs.

## Fix

include/services/TimePolicy.h: elapsedMs(), deadlineReached(), timerRunning().
test/test_time_policy: wrap at 0xFFFFFFFF, boundary values (deadline - 1,
deadline, deadline + 1), the exact CSI scan deadline wrap, mute alias.

## Heap trend for a 14-day soak (no new endpoints needed)

Already exposed: /api/health `min_heap`, `heap{}`; /healthz `heap_free`,
`heap_largest`, `heap_min_ever`, `heap_unusable_internal`, `uptime_s`;
/api/heap/watermarks (ring of minimum-free movements); /metrics heap_free,
heap_min, heap_largest.

Watch:
- poll /healthz every 5 min, log heap_free, heap_largest, heap_min_ever.
- heap_largest falling while heap_free flat = fragmentation, the early sign.
- heap_min_ever should step down only during known events (OTA, TLS, scan).
- uptime_s must pass 4294967 s (49.7 d) only on a longer run; for 14 days check
  that no counter in /api/health jumps to about 4294967 (stale-age signature).
- count of `publish stale` and dms reconnects in the log: must stay 0 while the
  broker is up.
- after day 14 compare day-1 and day-14 heap_largest; a drop over about 10 %
  warrants /api/heap/watermarks review.
- wrap itself cannot be reached in a 14 day soak. Reproduce by building with a
  millis() offset shim (not done here).
