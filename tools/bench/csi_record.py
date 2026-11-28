#!/usr/bin/env python3
"""Sber OZNACENYCH CSI dat z uzlu bez zmeny firmwaru (jen HTTP GET). Stdlib + curl.

Zdroje (viz src/WebRoutes.cpp, src/main.cpp):
  GET /api/csi        motion, composite, turbulence, phase/ratio_turb, breathing,
                      dser, plcr, variance, pps, packets, thresholds, model_ready, ...
  GET /api/telemetry  radar LD2412: state, motion_type, distance_mm,
                      moving_energy, static_energy, gate_move/gate_still (eng. mode)
  GET /events (SSE)   event "telemetry" kazdych 250 ms (radar + csi.motion/composite/
                      variance/dser/plcr/pps/rssi/ml_probability). Volitelne --sse.
Stitek (label) se meni klavesami: 0 prazdna mistnost, 1 sedi/nehybna osoba, 2 lezi,
3 pohyb, 4 ventilator/zvire, q konec; nebo --label X --duration N (automaticky scenar).
Vystup: JSONL do diag/csi-labeled/ (gitignorovano).
"""
import argparse
import json
import os
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bench_check as bc  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
OUT_DIR = os.path.join(REPO, "diag", "csi-labeled")

KEY_LABELS = {"0": "empty", "1": "still", "2": "lying", "3": "motion", "4": "fan_pet"}

CSI_FIELDS = ("motion", "composite", "turbulence", "phase_turb", "ratio_turb", "breathing",
              "dser", "plcr", "variance", "pps", "packets", "threshold", "hysteresis",
              "idle_ready", "model_ready", "learned_threshold", "learned_mean_variance",
              "learned_std_variance", "wifi_rssi", "calibrating")
RADAR_FIELDS = ("state", "motion_type", "motion_dir", "distance_mm", "moving_energy",
                "static_energy", "moving_gate", "static_gate", "gate_move", "gate_still",
                "connected", "frame_rate")


# ---------------------------------------------------------------- cista logika
def parse_csi(d):
    """/api/csi -> ploche pole; None kdyz CSI neni aktivni / neni dict."""
    if not isinstance(d, dict) or not d.get("active"):
        return None
    return {k: d[k] for k in CSI_FIELDS if k in d}


def parse_radar(d):
    """/api/telemetry -> radar pole + 'present' (state detected/hold)."""
    if not isinstance(d, dict) or "error" in d:
        return None
    r = {k: d[k] for k in RADAR_FIELDS if k in d}
    if "state" in r:
        r["present"] = r["state"] in ("detected", "hold")
    return r


def parse_sse_line(line):
    """Jeden radek SSE ('data: {...}') -> dict nebo None. 'hello!' a ostatni se ignoruji."""
    if not line.startswith("data:"):
        return None
    try:
        d = json.loads(line[5:].strip())
    except ValueError:
        return None
    return d if isinstance(d, dict) else None


def build_row(t, label, csi, radar, sse=None, sse_age=None):
    row = {"t": round(t, 3), "label": label, "csi": csi, "radar": radar}
    if sse is not None:
        c = sse.get("csi") or {}
        row["sse"] = {k: c[k] for k in ("motion", "composite", "variance", "dser", "plcr",
                                         "pps", "rssi", "ml_motion", "ml_probability") if k in c}
        row["sse_age_s"] = None if sse_age is None else round(sse_age, 3)
    return row


class LabelState:
    """Vlaknove bezpecny aktualni stitek + priznak konce."""
    def __init__(self, label="unlabeled"):
        self._lock = threading.Lock()
        self._label = label
        self.stop = threading.Event()

    def get(self):
        with self._lock:
            return self._label

    def set(self, label):
        with self._lock:
            self._label = label

    def handle_key(self, ch):
        ch = ch.strip().lower()
        if ch == "q":
            self.stop.set()
        elif ch in KEY_LABELS:
            self.set(KEY_LABELS[ch])
            return KEY_LABELS[ch]
        return None


def stdin_reader(state):
    """Cte radky ze stdinu (klavesa + Enter); EOF stdin nekonci nahravani."""
    for line in sys.stdin:
        ch = line.strip()[:1]
        new = state.handle_key(ch) if ch else None
        if new:
            print("\n[stitek -> %s]" % new, file=sys.stderr)
        if state.stop.is_set():
            return


# ---------------------------------------------------------------- sber
def fetch(node, path, timeout):
    pw = os.environ.get(node["password_env"], "")
    if not pw:
        raise RuntimeError("env %s neni nastaveno" % node["password_env"])
    return json.loads(bc.http_get(node["base_url"], path, node["user"], pw,
                                  node.get("auth", "digest"), timeout))


class SseTail(threading.Thread):
    """Drzi posledni 'telemetry' udalost z /events (curl -N)."""
    def __init__(self, node):
        super().__init__(daemon=True)
        self.node, self.latest, self.latest_t, self.proc = node, None, None, None
        self._stop_evt = threading.Event()

    def run(self):
        pw = os.environ.get(self.node["password_env"], "")
        cfg = 'user = "%s:%s"\n' % (self.node["user"].replace('"', '\\"'), pw.replace('"', '\\"'))
        while not self._stop_evt.is_set():
            cmd = ["curl", "-sS", "-N", "--%s" % self.node.get("auth", "digest"), "-K", "-",
                   self.node["base_url"].rstrip("/") + "/events"]
            try:
                self.proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                             stderr=subprocess.DEVNULL, text=True)
                self.proc.stdin.write(cfg)
                self.proc.stdin.close()
                for line in self.proc.stdout:
                    d = parse_sse_line(line)
                    if d is not None:
                        self.latest, self.latest_t = d, time.time()
            except OSError:
                pass
            self._stop_evt.wait(2.0)  # reconnect (firmware drzi max 4 klienty)

    def close(self):
        self._stop_evt.set()
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()


def record(node, out_path, interval, state, duration=None, sse=False, timeout=5, log=sys.stderr):
    tail = None
    if sse:
        tail = SseTail(node)
        tail.start()
    t0 = time.time()
    n = errs = 0
    with open(out_path, "a", encoding="utf-8") as f:
        try:
            while not state.stop.is_set():
                now = time.time()
                if duration is not None and now - t0 >= duration:
                    break
                try:
                    csi = parse_csi(fetch(node, "/api/csi", timeout))
                    radar = parse_radar(fetch(node, "/api/telemetry", timeout))
                except (RuntimeError, ValueError, subprocess.SubprocessError) as e:
                    errs += 1
                    print("chyba vzorku: %s" % e, file=log)
                    state.stop.wait(interval)
                    continue
                s_msg, s_age = (tail.latest, now - tail.latest_t) if tail and tail.latest_t else (None, None)
                row = build_row(now, state.get(), csi, radar, s_msg, s_age)
                f.write(json.dumps(row, separators=(",", ":")) + "\n")
                f.flush()
                n += 1
                print("\r%5d vzorku  stitek=%-8s motion=%s" % (
                    n, row["label"], (csi or {}).get("motion")), end="", file=log)
                state.stop.wait(max(0.0, interval - (time.time() - now)))
        finally:
            if tail:
                tail.close()
    print("\nhotovo: %d vzorku, %d chyb -> %s" % (n, errs, out_path), file=log)
    return n, errs


def main(argv=None):
    ap = argparse.ArgumentParser(description="Sber oznacenych CSI dat (read-only GET).")
    ap.add_argument("--node", required=True, help="nazev uzlu z nodes.local.json")
    ap.add_argument("--nodes-file", default=bc.DEFAULT_CONFIG)
    ap.add_argument("--interval", type=float, default=1.0, help="perioda vzorku [s], default 1")
    ap.add_argument("--label", help="pevny stitek (automaticky scenar; vyzaduje --duration)")
    ap.add_argument("--duration", type=float, help="delka nahravani [s]")
    ap.add_argument("--sse", action="store_true", help="pridat nejnovejsi SSE telemetry (250 ms)")
    ap.add_argument("--out", help="vystupni JSONL (default diag/csi-labeled/<uzel>-<cas>.jsonl)")
    a = ap.parse_args(argv)
    if a.interval < 0.2:
        ap.error("--interval musi byt >= 0.2 s")
    if a.label and a.duration is None:
        ap.error("--label vyzaduje --duration")
    node = bc.load_nodes(a.nodes_file, [a.node])[0]
    os.makedirs(OUT_DIR, exist_ok=True)
    out = a.out or os.path.join(OUT_DIR, "%s-%s.jsonl" % (
        a.node, time.strftime("%Y%m%d-%H%M%S")))
    state = LabelState(a.label or "unlabeled")
    if not a.label:
        print("Klavesy + Enter: 0=empty 1=still 2=lying 3=motion 4=fan_pet q=konec", file=sys.stderr)
        threading.Thread(target=stdin_reader, args=(state,), daemon=True).start()
    try:
        record(node, out, a.interval, state, a.duration, a.sse)
    except KeyboardInterrupt:
        print("\npreruseno", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
