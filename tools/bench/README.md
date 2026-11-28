# Bench / HIL node check (step 1)

Read-only tools (HTTP GET only), stdlib + `curl` (Digest/Basic).

## Setup
1. `cp tools/bench/nodes.example.json tools/bench/nodes.local.json` and fill in
   your nodes (the file is in `.gitignore`, never commit it).
2. Put passwords and the expected version into the environment variables named
   in the config (`password_env`, `expected_env`), e.g.
   `export BENCH_A_PASS=... BENCH_EXPECTED_FW=v5.8.4`.
   The password is passed to curl on stdin, not on the command line.

## Usage
    python3 tools/bench/bench_check.py --nodes bench-a bench-b --watch 30
    python3 tools/bench/bench_check.py --nodes bench-a --soak-log tools/bench/reports/soak_a.jsonl --interval 60
    python3 tools/bench/summarize.py tools/bench/reports/soak_a.jsonl

- `--nodes` is mandatory (there is no implicit "all nodes").
- Checks: version match (`/api/version` vs `/api/health.fw_version` vs expected),
  uptime monotonicity between two samples (`--watch N`), `free_heap`/`min_heap`
  (FAIL below 15000/12000, WARN below 30000/25000), health flags, the last
  `reset_history` entry (panic/WDT/brownout/oom_gate = FAIL,
  `--allow-last-reset` lowers it to WARN), `coredump_present`, MQTT
  (`connected`, `last_publish_age_s`, `publish_fail_streak`, `dms_restart_count`).
- Output: a table + `tools/bench/reports/report-*.json` (gitignored); exit code 1 on FAIL.
- `--soak-log` appends one JSON line per sample (uptime, heap, min_heap, rssi,
  reconnect/publish-fail/eth-flap counters); `summarize.py` computes the
  min_heap slope (B/h), counter deltas (handling counter resets on reboot) and
  the number of reboots.
- Tests: `python3 -m unittest discover -s tools/tests`.

## Safety rules
- Never POST/PUT/restart/OTA; the tool only sends GET.
- Nodes in a soak test: query only explicitly selected nodes, at a sane interval (>= 30 s).
- No real hostnames, IPs or passwords in committed files; they belong in
  `nodes.local.json` and environment variables. Do not commit reports or soak logs.

## Collecting labelled CSI data (`csi_record.py`, `csi_summarize.py`)

No firmware change; HTTP GET only (auth via `nodes.local.json` + env, as in `bench_check.py`).
Output: `diag/csi-labeled/<node>-<time>.jsonl` (gitignored).

Sources: `/api/csi` (motion, composite, turbulence, phase/ratio_turb, breathing,
dser, plcr, variance, pps, thresholds, model) + `/api/telemetry` (LD2412 radar:
state, distance, moving/static energy, gate_*). Optionally `--sse` adds the
latest SSE `telemetry` event from `/events` (the firmware sends it every
250 ms, but with only a subset of the CSI fields, without turbulence/breathing;
at most 4 SSE clients, refused while the heap gate is closed).
`/api/csi` is an instantaneous snapshot (its internal update rate is not
verified); polling faster than ~1 s loads the node's async_tcp (`--interval`
min 0.2 s).

### Scenario procedure
1. Interactive: `python3 tools/bench/csi_record.py --node bench-a`, then key +
   Enter in the terminal: `0` empty room, `1` sitting/still person, `2` lying,
   `3` motion, `4` fan/pet, `q` quit. Recommended 5 min per label, a ~10 s
   pause between labels (transition) and label `0` before and after leaving.
2. Automatic: `python3 tools/bench/csi_record.py --node bench-a --label still --duration 300`.
3. Summary: `python3 tools/bench/csi_summarize.py diag/csi-labeled/*.jsonl` -
   per label n, mean/median/p95 (turbulence, variance, composite, breathing,
   pps), MOTION share and TPR (label `motion`) / FPR (empty+still+lying+fan_pet).

> Authentication note: `/api/csi`, `/api/telemetry` and `/events` are Basic-auth
> routes (Digest returns 401 there). For `csi_record.py` set `"auth": "basic"`
> on the node in `nodes.local.json` (for `bench_check.py` and `/api/health`
> `digest` also works) — use a separate node entry for recording, e.g.
> `bench-a-basic`.
