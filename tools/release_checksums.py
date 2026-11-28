#!/usr/bin/env python3
"""SHA256SUMS + manifest.json pro release binárky firmware-*.bin.

SHA256SUMS je kompatibilní s `sha256sum -c` (`<hex>  <jméno>`, dva mezery,
binární i textový mód shodně, řazeno podle jména). manifest.json nese verzi,
git sha, dirty příznak, env (z archivu diag/elf-*/manifest.json podle SHA) a velikost.

Použití:  python3 tools/release_checksums.py [adresář]   (default kořen repa)
"""
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
VERSION_RE = re.compile(r"firmware-v(\d+\.\d+\.\d+[^-]*)")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def format_sums(entries):
    """entries: iterable (sha256_hex, filename) -> text pro `sha256sum -c`."""
    lines = []
    for digest, name in sorted(entries, key=lambda e: e[1]):
        if "\n" in name or "\\" in name:
            raise ValueError(f"nepodporované jméno souboru: {name!r}")
        if not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise ValueError(f"neplatný SHA256: {digest!r}")
        lines.append(f"{digest}  {name}")
    return "\n".join(lines) + ("\n" if lines else "")


def parse_sums(text):
    out = []
    for line in text.splitlines():
        m = re.fullmatch(r"([0-9a-f]{64}) [ *](.+)", line)
        if not m:
            raise ValueError(f"neplatný řádek SHA256SUMS: {line!r}")
        out.append((m.group(1), m.group(2)))
    return out


def version_from_name(name):
    m = VERSION_RE.match(name)
    return m.group(1) if m else "unknown"


def _git(root, *args):
    try:
        return subprocess.check_output(["git", *args], cwd=root, stderr=subprocess.DEVNULL,
                                       text=True).strip()
    except Exception:
        return ""


def _env_by_sha(root):
    """sha256 bin -> env podle archivních manifestů z build_firmware.py."""
    known = {}
    for mf in Path(root).glob("diag/elf-*/manifest.json"):
        try:
            d = json.loads(mf.read_text())
            known[d["bin_sha256"]] = d["env"]
        except (OSError, ValueError, KeyError):
            pass
    return known


def build_manifest(files, git_sha, dirty, env_by_sha=None):
    """files: list (Path|str jméno, sha256, size)."""
    env_by_sha = env_by_sha or {}
    return {
        "git_sha": git_sha, "dirty": dirty,
        "files": [
            {"name": Path(n).name, "version": version_from_name(Path(n).name),
             "env": env_by_sha.get(d), "size": s, "sha256": d}
            for n, d, s in sorted(files, key=lambda f: Path(f[0]).name)
        ],
    }


def write_release_files(directory, root=ROOT):
    directory = Path(directory)
    bins = sorted(directory.glob("firmware-*.bin"))
    if not bins:
        raise FileNotFoundError(f"v {directory} není žádné firmware-*.bin")
    info = [(b.name, sha256_file(b), b.stat().st_size) for b in bins]
    (directory / "SHA256SUMS").write_text(format_sums((d, n) for n, d, _ in info))
    sha = _git(root, "rev-parse", "--short=8", "HEAD") or "unknown"
    dirty = bool(_git(root, "status", "--porcelain", "--untracked-files=no"))
    manifest = build_manifest(info, sha, dirty, _env_by_sha(root))
    (directory / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return directory / "SHA256SUMS", directory / "manifest.json"


def main(argv):
    d = Path(argv[1]) if len(argv) > 1 else ROOT
    sums, man = write_release_files(d)
    print(f"Zapsáno {sums} a {man}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
