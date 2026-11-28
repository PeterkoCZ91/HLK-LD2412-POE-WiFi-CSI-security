#!/usr/bin/env python3
"""Souhrn soak logu (JSONL z bench_check.py --soak-log): trend min_heap a delty reconnectu."""
import argparse
import json
import sys


def slope_per_hour(points):
    """Linearni regrese (t_s, y) -> zmena y za hodinu; None pri < 2 bodech."""
    n = len(points)
    if n < 2:
        return None
    mt = sum(p[0] for p in points) / n
    my = sum(p[1] for p in points) / n
    den = sum((p[0] - mt) ** 2 for p in points)
    if den == 0:
        return None
    return sum((p[0] - mt) * (p[1] - my) for p in points) / den * 3600.0


def counter_delta(values):
    """Soucet narustu citace; pokles = reboot (citac se vynuloval) -> pricte se nova hodnota."""
    d, prev = 0, None
    for v in values:
        if not isinstance(v, (int, float)):
            continue
        if prev is not None:
            d += v - prev if v >= prev else v
        prev = v
    return d


def summarize(records):
    by = {}
    for r in records:
        by.setdefault(r.get("node", "?"), []).append(r)
    out = {}
    for node, rs in by.items():
        good = [r for r in rs if "error" not in r]
        rs_s = sorted(good, key=lambda r: r["ts"])
        pts = [(r["ts"], r["min_heap"]) for r in rs_s if isinstance(r.get("min_heap"), (int, float))]
        reboots = sum(1 for a, b in zip(rs_s, rs_s[1:])
                      if isinstance(a.get("uptime"), (int, float))
                      and isinstance(b.get("uptime"), (int, float)) and b["uptime"] < a["uptime"])
        out[node] = {
            "samples": len(rs), "errors": len(rs) - len(good),
            "span_h": round((rs_s[-1]["ts"] - rs_s[0]["ts"]) / 3600, 2) if len(rs_s) > 1 else 0,
            "min_heap_lowest": min((p[1] for p in pts), default=None),
            "min_heap_slope_per_h": (None if slope_per_hour(pts) is None
                                     else round(slope_per_hour(pts), 1)),
            "reboots": reboots,
            "mqtt_reconnect_delta": counter_delta([r.get("mqtt_reconnect_total") for r in rs_s]),
            "publish_fail_delta": counter_delta([r.get("mqtt_publish_fail_total") for r in rs_s]),
            "eth_flap_delta": counter_delta([r.get("eth_flap_count") for r in rs_s]),
        }
    return out


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("logfile")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)
    recs = []
    with open(a.logfile, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                try:
                    recs.append(json.loads(line))
                except ValueError:
                    pass
    s = summarize(recs)
    if a.json:
        print(json.dumps(s, indent=2))
    else:
        for node, v in sorted(s.items()):
            print("%s: %s" % (node, ", ".join("%s=%s" % kv for kv in v.items())))
    return 0


if __name__ == "__main__":
    sys.exit(main())
