#!/usr/bin/env python3
"""Souhrn oznacenych CSI JSONL (z csi_record.py): po stitcich n, prumer/median/p95
CSI metrik, podil casu ve stavu MOTION a TPR/FPR. Jen stdlib."""
import argparse
import json
import statistics
import sys

METRICS = ("turbulence", "variance", "composite", "breathing", "pps")
# stitky, kde je ground truth "pohyb" (pozitivni trida) vs. "bez pohybu"
POSITIVE = {"motion"}
NEGATIVE = {"empty", "still", "lying", "fan_pet"}


def load_rows(paths):
    rows = []
    for p in paths:
        with open(p, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    r = json.loads(line)
                except ValueError:
                    continue  # useknuty posledni radek apod.
                if isinstance(r, dict) and "label" in r:
                    rows.append(r)
    return rows


def percentile(vals, p):
    """Linearni interpolace; vals nesmi byt prazdne."""
    s = sorted(vals)
    if len(s) == 1:
        return s[0]
    k = (len(s) - 1) * p / 100.0
    lo = int(k)
    hi = min(lo + 1, len(s) - 1)
    return s[lo] + (s[hi] - s[lo]) * (k - lo)


def stat(vals):
    if not vals:
        return None
    return {"mean": sum(vals) / len(vals), "median": statistics.median(vals),
            "p95": percentile(vals, 95)}


def summarize(rows):
    """-> {label: {n, n_csi, metrics:{m:{mean,median,p95}}, motion_frac}}"""
    by = {}
    for r in rows:
        by.setdefault(r["label"], []).append(r)
    out = {}
    for label, rs in by.items():
        csis = [r["csi"] for r in rs if isinstance(r.get("csi"), dict)]
        m = {}
        for name in METRICS:
            vals = [c[name] for c in csis if isinstance(c.get(name), (int, float))
                    and not isinstance(c.get(name), bool)]
            m[name] = stat(vals)
        mot = [bool(c["motion"]) for c in csis if "motion" in c]
        out[label] = {"n": len(rs), "n_csi": len(csis), "metrics": m,
                      "motion_frac": (sum(mot) / len(mot)) if mot else None}
    return out


def rates(summary):
    """TPR = podil MOTION vzorku pri stitku motion; FPR = podil MOTION vzorku pres
    vsechny negativni stitky (vazeno poctem vzorku s CSI). None kdyz chybi data."""
    def agg(labels):
        n = k = 0
        for l in labels:
            s = summary.get(l)
            if s and s["motion_frac"] is not None:
                n += s["n_csi"]
                k += s["motion_frac"] * s["n_csi"]
        return (k / n) if n else None
    return {"tpr": agg(POSITIVE), "fpr": agg(NEGATIVE)}


def _f(v, w=9):
    return "%*s" % (w, "-") if v is None else "%*.3f" % (w, v)


def format_table(summary):
    hdr = "%-10s %6s %7s" % ("stitek", "n", "MOTION%")
    for m in METRICS:
        hdr += "  %s" % ("%s mean/med/p95" % m).center(29)
    lines = [hdr]
    for label in sorted(summary):
        s = summary[label]
        mf = "-" if s["motion_frac"] is None else "%.1f" % (100 * s["motion_frac"])
        line = "%-10s %6d %7s" % (label, s["n"], mf)
        for m in METRICS:
            st = s["metrics"][m]
            line += "  " + ("%29s" % "-" if st is None else
                            "%s%s%s" % (_f(st["mean"], 9), _f(st["median"], 10), _f(st["p95"], 10)))
        lines.append(line)
    r = rates(summary)
    fmt = lambda v: "n/a" if v is None else "%.1f %%" % (100 * v)
    lines.append("")
    lines.append("TPR (stitek motion): %s   FPR (empty+still+lying+fan_pet): %s"
                 % (fmt(r["tpr"]), fmt(r["fpr"])))
    return "\n".join(lines)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Souhrn oznacenych CSI JSONL.")
    ap.add_argument("files", nargs="+")
    a = ap.parse_args(argv)
    rows = load_rows(a.files)
    if not rows:
        print("zadne vzorky", file=sys.stderr)
        return 1
    print(format_table(summarize(rows)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
