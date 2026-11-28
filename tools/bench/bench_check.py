#!/usr/bin/env python3
"""Bench/HIL kontrola uzlu - pouze cteni (HTTP GET). Jen stdlib + curl.

Pole /api/health jsou prevzata z handleru v src/WebRoutes.cpp
(uptime, fw_version, free_heap, min_heap, coredump_present, reset_history,
mqtt.*, eth.*, csi.wifi_rssi ...). /api/version vraci text/plain.
"""
import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_CONFIG = os.path.join(HERE, "nodes.local.json")
REPORT_DIR = os.path.join(HERE, "reports")

OK, WARN, FAIL, SKIP = "OK", "WARN", "FAIL", "SKIP"
BAD_RESET_MARKERS = ("panic", "exception", "wdt", "brownout")

DEFAULT_THRESHOLDS = {
    "free_heap_fail": 15000,
    "free_heap_warn": 30000,
    "min_heap_fail": 12000,   # = HEAP_MIN_FOR_PUBLISH v include/constants.h
    "min_heap_warn": 25000,
    "mqtt_publish_age_warn_s": 120,
    "allow_last_reset": False,
}


# ---------------------------------------------------------------- HTTP (read-only)
def http_get(base_url, path, user, password, auth="digest", timeout=10):
    """GET pres curl. Heslo jde pres stdin (-K -), nikdy v argv."""
    cmd = ["curl", "-sS", "--max-time", str(timeout), "--%s" % auth,
           "-K", "-", "-X", "GET", "-w", "\n%{http_code}",
           base_url.rstrip("/") + path]
    cfg = 'user = "%s:%s"\n' % (user.replace('"', '\\"'), password.replace('"', '\\"'))
    p = subprocess.run(cmd, input=cfg, capture_output=True, text=True, timeout=timeout + 5)
    if p.returncode != 0:
        raise RuntimeError("curl rc=%d: %s" % (p.returncode, p.stderr.strip()))
    body, _, code = p.stdout.rpartition("\n")
    if code != "200":
        raise RuntimeError("HTTP %s pro %s" % (code, path))
    return body


def sample_node(node, timeout=10):
    pw = os.environ.get(node["password_env"], "")
    if not pw:
        raise RuntimeError("env %s neni nastaveno" % node["password_env"])
    auth = node.get("auth", "digest")
    args = (node["base_url"],)
    ver = http_get(args[0], "/api/version", node["user"], pw, auth, timeout).strip()
    health = json.loads(http_get(args[0], "/api/health", node["user"], pw, auth, timeout))
    return {"t": time.time(), "version": ver, "health": health}


# ---------------------------------------------------------------- evaluace (ciste)
def _c(name, status, detail=""):
    return {"check": name, "status": status, "detail": detail}


def evaluate(expected_fw, samples, thresholds=None):
    """samples: seznam {'t', 'version', 'health'}. Vraci seznam kontrol."""
    th = dict(DEFAULT_THRESHOLDS)
    th.update(thresholds or {})
    res = []
    s = samples[-1]
    h = s["health"]

    # firmware
    fw = h.get("fw_version")
    ver = s.get("version")
    if fw is None:
        res.append(_c("fw_version", FAIL, "chybi fw_version v /api/health"))
    elif ver and ver != fw:
        res.append(_c("fw_version", FAIL, "version=%s != health=%s" % (ver, fw)))
    elif expected_fw and fw != expected_fw:
        res.append(_c("fw_version", FAIL, "ma %s, ocekavano %s" % (fw, expected_fw)))
    elif not expected_fw:
        res.append(_c("fw_version", WARN, "%s (expected neni zadano)" % fw))
    else:
        res.append(_c("fw_version", OK, fw))

    # uptime monotonie
    ups = [x["health"].get("uptime") for x in samples]
    if any(u is None for u in ups):
        res.append(_c("uptime", FAIL, "chybi uptime"))
    elif len(ups) < 2:
        res.append(_c("uptime", SKIP, "jeden vzorek (pouzij --watch)"))
    else:
        bad = [(a, b) for a, b in zip(ups, ups[1:]) if b < a]
        if bad:
            res.append(_c("uptime", FAIL, "uptime klesl (reboot?): %s" % (bad,)))
        elif ups[-1] == ups[0] and samples[-1]["t"] - samples[0]["t"] >= 2:
            res.append(_c("uptime", FAIL, "uptime stoji (%s s)" % ups[0]))
        else:
            res.append(_c("uptime", OK, "%s -> %s s" % (ups[0], ups[-1])))

    # heap
    for key, fk, wk in (("free_heap", "free_heap_fail", "free_heap_warn"),
                        ("min_heap", "min_heap_fail", "min_heap_warn")):
        v = h.get(key)
        if not isinstance(v, (int, float)):
            res.append(_c(key, FAIL, "chybi"))
        elif v < th[fk]:
            res.append(_c(key, FAIL, "%d < %d" % (v, th[fk])))
        elif v < th[wk]:
            res.append(_c(key, WARN, "%d < %d" % (v, th[wk])))
        else:
            res.append(_c(key, OK, str(int(v))))
    gate = (h.get("web_gate") or {})
    if gate.get("closed"):
        res.append(_c("web_gate", WARN, "low-heap accept gate zavrena"))

    # zdravi
    probs = []
    if h.get("csi_data_ok") is False:
        probs.append("csi_data_ok=false")
    if h.get("crossmodal_desync"):
        probs.append("crossmodal_desync")
    if h.get("radar_monitoring_disabled"):
        probs.append("radar_monitoring_disabled")
    if h.get("is_default_pass"):
        probs.append("is_default_pass")
    ota = h.get("ota_state")
    if ota in ("pending_verify", "invalid", "aborted"):
        probs.append("ota_state=%s" % ota)
    res.append(_c("health_flags", WARN if probs else OK, ", ".join(probs)))

    # posledni reset
    rh = h.get("reset_history")
    if not isinstance(rh, list) or not rh:
        res.append(_c("last_reset", SKIP, "reset_history prazdna/chybi"))
    else:
        last = rh[-1] if isinstance(rh[-1], dict) else {}
        reason = str(last.get("reason", ""))
        cause = str(last.get("cause", ""))
        txt = "%s / %s" % (reason, cause)
        if any(m in reason.lower() for m in BAD_RESET_MARKERS):
            res.append(_c("last_reset", WARN if th["allow_last_reset"] else FAIL, txt))
        elif cause.startswith("oom_gate"):
            res.append(_c("last_reset", WARN if th["allow_last_reset"] else FAIL, txt))
        else:
            res.append(_c("last_reset", OK, txt))

    # coredump
    if h.get("coredump_present"):
        res.append(_c("coredump", FAIL, "coredump_present=true"))
    else:
        res.append(_c("coredump", OK if "coredump_present" in h else SKIP, ""))

    # MQTT
    m = h.get("mqtt")
    if not isinstance(m, dict):
        res.append(_c("mqtt", SKIP, "bez mqtt objektu"))
    elif not m.get("enabled"):
        res.append(_c("mqtt", SKIP, "vypnuto"))
    else:
        bad, warn = [], []
        if not m.get("connected"):
            bad.append("connected=false")
        age = m.get("last_publish_age_s")
        if isinstance(age, (int, float)) and age > th["mqtt_publish_age_warn_s"]:
            warn.append("last_publish_age_s=%s" % age)
        if m.get("publish_fail_streak"):
            warn.append("publish_fail_streak=%s" % m["publish_fail_streak"])
        if m.get("dms_restart_count"):
            warn.append("dms_restart_count=%s" % m["dms_restart_count"])
        if bad:
            res.append(_c("mqtt", FAIL, ", ".join(bad + warn)))
        elif warn:
            res.append(_c("mqtt", WARN, ", ".join(warn)))
        else:
            res.append(_c("mqtt", OK, "reconnects=%s" % m.get("reconnect_total")))
    return res


def overall(checks):
    st = [c["status"] for c in checks]
    return FAIL if FAIL in st else WARN if WARN in st else OK


def soak_record(name, sample):
    h = sample["health"]
    m = h.get("mqtt") or {}
    eth = h.get("ethernet") or {}
    return {
        "ts": round(sample["t"], 1), "node": name,
        "fw": h.get("fw_version"), "uptime": h.get("uptime"),
        "free_heap": h.get("free_heap"), "min_heap": h.get("min_heap"),
        "rssi": (h.get("csi") or {}).get("wifi_rssi"),
        "mqtt_connected": m.get("connected"),
        "mqtt_reconnect_total": m.get("reconnect_total"),
        "mqtt_publish_fail_total": m.get("publish_fail_total"),
        "dms_restart_count": m.get("dms_restart_count"),
        "eth_flap_count": (eth.get("flap") or {}).get("count"),
    }


# ---------------------------------------------------------------- CLI
def load_nodes(path, wanted):
    with open(path, encoding="utf-8") as f:
        nodes = json.load(f)
    if isinstance(nodes, dict):
        nodes = nodes.get("nodes", [])
    wanted = set(wanted or [])
    if wanted:
        nodes = [n for n in nodes if n["name"] in wanted]
        missing = wanted - {n["name"] for n in nodes}
        if missing:
            raise SystemExit("neznamy uzel: %s" % ", ".join(sorted(missing)))
    return nodes


def print_table(rows):
    w = max([len(r[0]) for r in rows] + [4])
    cw = max([len(r[1]) for r in rows] + [5])
    print("%-*s  %-*s  %-5s  %s" % (w, "uzel", cw, "check", "stav", "detail"))
    for r in rows:
        print("%-*s  %-*s  %-5s  %s" % (w, r[0], cw, r[1], r[2], r[3]))


def main(argv=None):
    ap = argparse.ArgumentParser(description="Bench kontrola uzlu (read-only GET).")
    ap.add_argument("--config", default=DEFAULT_CONFIG)
    ap.add_argument("--nodes", nargs="+", required=True,
                    help="POVINNE explicitni seznam uzlu (podle name v konfiguraci)")
    ap.add_argument("--watch", type=int, default=0,
                    help="druhy vzorek po N sekundach (kontrola monotonie uptime)")
    ap.add_argument("--soak-log", help="soubor, do ktereho se pripisuje 1 JSON radek/vzorek")
    ap.add_argument("--interval", type=int, default=60, help="perioda soak logu (s)")
    ap.add_argument("--count", type=int, default=0, help="soak: pocet vzorku (0 = do Ctrl-C)")
    ap.add_argument("--timeout", type=int, default=10)
    ap.add_argument("--allow-last-reset", action="store_true",
                    help="panic/WDT v reset_history jen WARN (znamy predchozi reset)")
    ap.add_argument("--no-report", action="store_true")
    a = ap.parse_args(argv)
    th = {"allow_last_reset": a.allow_last_reset}
    nodes = load_nodes(a.config, a.nodes)

    if a.soak_log:
        n = 0
        try:
            while True:
                with open(a.soak_log, "a", encoding="utf-8") as f:
                    for node in nodes:
                        try:
                            rec = soak_record(node["name"], sample_node(node, a.timeout))
                        except Exception as e:  # noqa: BLE001
                            rec = {"ts": round(time.time(), 1), "node": node["name"],
                                   "error": str(e)[:200]}
                        f.write(json.dumps(rec) + "\n")
                n += 1
                if a.count and n >= a.count:
                    return 0
                time.sleep(a.interval)
        except KeyboardInterrupt:
            return 0

    rows, report = [], {"ts": time.strftime("%Y-%m-%dT%H:%M:%S"), "nodes": []}
    worst = OK
    first = {}
    for node in nodes:
        try:
            first[node["name"]] = [sample_node(node, a.timeout)]
        except Exception as e:  # noqa: BLE001
            first[node["name"]] = e
    if a.watch:
        time.sleep(a.watch)
        for node in nodes:
            if isinstance(first[node["name"]], list):
                try:
                    first[node["name"]].append(sample_node(node, a.timeout))
                except Exception as e:  # noqa: BLE001
                    first[node["name"]] = e
    for node in nodes:
        name, smp = node["name"], first[node["name"]]
        if isinstance(smp, Exception):
            checks = [_c("reachable", FAIL, str(smp)[:160])]
        else:
            checks = evaluate(os.environ.get(node.get("expected_env", ""), ""), smp, th)
        st = overall(checks)
        worst = FAIL if FAIL in (worst, st) else WARN if WARN in (worst, st) else OK
        for c in checks:
            rows.append((name, c["check"], c["status"], c["detail"]))
        report["nodes"].append({"name": name, "status": st, "checks": checks})
    print_table(rows)
    print("\nVYSLEDEK: %s" % worst)
    report["overall"] = worst
    if not a.no_report:
        os.makedirs(REPORT_DIR, exist_ok=True)
        path = os.path.join(REPORT_DIR, "report-%s.json" % time.strftime("%Y%m%d-%H%M%S"))
        with open(path, "w", encoding="utf-8") as f:
            json.dump(report, f, indent=2)
        print("report: %s" % os.path.relpath(path))
    return 1 if worst == FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
