#!/usr/bin/env python3
"""Ověří reprodukovatelnost buildu: `pio run -e ENV` dvakrát z čistého stavu
(smaže .pio/build/ENV mezi běhy) a porovná SHA256 firmware.bin.

Při rozdílu vypíše počet/ofsety lišících se bajtů (jako `cmp -l`), výskyty
__DATE__/__TIME__ stylu řetězců, absolutní cesty v .elf strings a rozdíl strings.
Exit 0 = shodné, 1 = liší se, 2 = build selhal.

Použití:  python3 tools/verify_reproducible.py esp32_poe_csi_8mb
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DATE_RE = re.compile(rb"(Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) [ 0-9]\d 20\d\d|\d\d:\d\d:\d\d")
PATH_RE = re.compile(rb"(?:/home|/Users|/root|/tmp|[A-Za-z]:\\\\)[\x21-\x7e]{3,}")


def sha256_bytes(data):
    return hashlib.sha256(data).hexdigest()


def diff_bytes(a, b, max_offsets=20):
    """-> (počet rozdílných bajtů, prvních max_offsets ofsetů, rozdíl délky)."""
    n = min(len(a), len(b))
    offs, count = [], 0
    for i in range(n):
        if a[i] != b[i]:
            count += 1
            if len(offs) < max_offsets:
                offs.append(i)
    return count, offs, len(a) - len(b)


def ascii_strings(data, minlen=6):
    return set(re.findall(rb"[\x20-\x7e]{%d,}" % minlen, data))


def analyze(bin_a, bin_b, elf_a=b"", elf_b=b""):
    """Vrátí seznam řádků hlášení o příčinách rozdílu."""
    lines = []
    count, offs, dlen = diff_bytes(bin_a, bin_b)
    lines.append(f"firmware.bin: {count} bajtů se liší, rozdíl délky {dlen}")
    if offs:
        lines.append("  první ofsety: " + ", ".join(f"0x{o:x}" for o in offs))
        for o in offs[:5]:
            lines.append(f"  cmp -l: {o + 1} {bin_a[o]:o} {bin_b[o]:o}")
    for label, a, b in (("bin", bin_a, bin_b), ("elf", elf_a, elf_b)):
        if not a or not b:
            continue
        sa, sb = ascii_strings(a), ascii_strings(b)
        only_a, only_b = sorted(sa - sb), sorted(sb - sa)
        if only_a or only_b:
            lines.append(f"{label}: strings jen v běhu 1: {len(only_a)}, jen v běhu 2: {len(only_b)}")
            for s in (only_a[:5] + only_b[:5]):
                lines.append(f"  rozdílný řetězec: {s[:100].decode('ascii', 'replace')}")
            dated = [s for s in only_a + only_b if DATE_RE.search(s)]
            if dated:
                lines.append(f"  PODEZŘENÍ __DATE__/__TIME__ ({label}): {len(dated)} řetězců s datem/časem")
        paths = sorted({m.group(0) for m in PATH_RE.finditer(a)} | {m.group(0) for m in PATH_RE.finditer(b)})
        if paths and label == "elf":
            lines.append(f"  absolutní cesty v elf strings: {len(paths)} (např. {paths[0][:80].decode('ascii', 'replace')})")
    return lines


def compare(sha_a, sha_b):
    return sha_a == sha_b


def run_pio_build(env_name):
    """Čistý build jednoho env; vrací (bin bytes, elf bytes)."""
    build = ROOT / ".pio" / "build" / env_name
    if build.exists():
        shutil.rmtree(build)
    stack = "idf5" if "idf5" in env_name else "idf4"
    env = dict(os.environ, PLATFORMIO_PACKAGES_DIR=str(ROOT / ".pio" / "packages" / stack))
    subprocess.run(["pio", "pkg", "install", "-e", env_name], cwd=ROOT, env=env, check=True)
    subprocess.run(["pio", "run", "-e", env_name], cwd=ROOT, env=env, check=True)
    elf = build / "firmware.elf"
    return (build / "firmware.bin").read_bytes(), elf.read_bytes() if elf.is_file() else b""


def verify(env_name, build_fn=run_pio_build, out=print):
    """Vrací exit kód: 0 shodné, 1 liší se."""
    bin1, elf1 = build_fn(env_name)
    bin2, elf2 = build_fn(env_name)
    s1, s2 = sha256_bytes(bin1), sha256_bytes(bin2)
    out(f"běh 1: {s1}  ({len(bin1)} B)")
    out(f"běh 2: {s2}  ({len(bin2)} B)")
    if compare(s1, s2):
        out(f"REPRODUKOVATELNÉ: {env_name} firmware.bin shodný")
        return 0
    out(f"NEREPRODUKOVATELNÉ: {env_name} firmware.bin se liší")
    for line in analyze(bin1, bin2, elf1, elf2):
        out(line)
    return 1


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("env")
    a = p.parse_args()
    try:
        return verify(a.env)
    except subprocess.CalledProcessError as e:
        print(f"build selhal: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
