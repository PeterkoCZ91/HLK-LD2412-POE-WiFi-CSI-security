#!/usr/bin/env python3
"""Build shipped variants with separate framework packages and a project lock.

pioarduino removes Arduino 2 package variants while preparing Arduino 3.
A shared package directory can therefore lose a framework mid-build.
This wrapper isolates packages by stack and pre-installs them before SCons.
Outputs remain in .pio/build/<env>, so upload and artifact tools keep working.
"""
import argparse
import fcntl
import hashlib
import json
import os
import re
import shutil
from pathlib import Path
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
ROOT = Path(__file__).resolve().parents[1]
ENVS = ("esp32_poe", "esp32_poe_csi", "esp32_poe_csi_8mb", "esp32_poe_csi_4mb",
        "esp32_poe_csi_idf5", "esp32_poe_csi_idf5_8mb")


def _git(*args):
    try:
        return subprocess.check_output(["git", *args], cwd=ROOT, stderr=subprocess.DEVNULL,
                                       text=True).strip()
    except Exception:
        return ""


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def archive_build(name):
    """Copy ELF + bin and write manifest.json to diag/elf-<ver>-<sha>-<env>/."""
    build = ROOT / ".pio" / "build" / name
    elf, binf = build / "firmware.elf", build / "firmware.bin"
    ini = (ROOT / "platformio.ini").read_text()
    m = re.search(r'FW_VERSION=\\"([^"\\]+)\\"', ini)
    version = m.group(1) if m else "unknown"
    sha = _git("rev-parse", "--short=8", "HEAD") or "unknown"
    dirty = bool(_git("status", "--porcelain", "--untracked-files=no"))
    for f in (elf, binf):
        if not f.is_file():
            print(f"archive: missing {f.relative_to(ROOT)}, nothing archived", flush=True)
            return
    # '-dirty' in the name so a dirty and a clean build of the same commit
    # never overwrite each other's archive.
    final = ROOT / "diag" / f"elf-{version}-{sha}{'-dirty' if dirty else ''}-{name}"
    out = final.with_name(final.name + ".tmp")
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    shutil.copy2(elf, out / "firmware.elf")
    shutil.copy2(binf, out / "firmware.bin")
    # esp_app_desc_t (magic 0xABCD5432): magic/secure_version/reserv = 16 B,
    # version 32, project_name 32, time 16, date 16, idf_ver 32 -> the
    # app_elf_sha256 field (filled in by esptool elf2image) is at +0x90.
    data = (out / "firmware.bin").read_bytes()
    desc_sha = ""
    pos = data.find(bytes.fromhex("3254cdab"), 0, 4096)
    if pos >= 0:
        desc_sha = data[pos + 0x90:pos + 0xB0].hex()
    manifest = {
        "env": name, "version": version, "git_sha": sha, "dirty": dirty,
        "bin_sha256": _sha256(out / "firmware.bin"),
        "elf_sha256": _sha256(out / "firmware.elf"),
        "app_descriptor_sha256": desc_sha,
    }
    (out / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
    if final.exists():
        shutil.rmtree(final)
    out.rename(final)
    print(f"Archived {name} -> {final.relative_to(ROOT)}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-e", "--environment", action="append", choices=ENVS)
    parser.add_argument("--checksums", metavar="DIR", nargs="?", const=str(ROOT),
                        help="po buildu zapsat SHA256SUMS + manifest.json pro firmware-*.bin v DIR (default kořen)")
    args = parser.parse_args()
    (ROOT / ".pio").mkdir(exist_ok=True)
    with (ROOT / ".pio" / "firmware-build.lock").open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        for name in args.environment or ENVS:
            stack = "idf5" if "idf5" in name else "idf4"
            env = dict(os.environ)
            env["PLATFORMIO_PACKAGES_DIR"] = str(ROOT / ".pio" / "packages" / stack)
            print(f"Building {name} with isolated {stack} packages", flush=True)
            subprocess.run(["pio", "pkg", "install", "-e", name], cwd=ROOT, env=env, check=True)
            log_path = ROOT / ".pio" / f"build-{name}.log"
            with log_path.open("w") as log:
                process = subprocess.Popen(["pio", "run", "-e", name], cwd=ROOT, env=env,
                                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
                for line in process.stdout:
                    print(line, end="", flush=True)
                    log.write(line)
                if process.wait():
                    raise subprocess.CalledProcessError(process.returncode, process.args)
            subprocess.run(["bash", "tools/check_size_budget.sh", name, str(log_path)],
                           cwd=ROOT, env=env, check=True)
            archive_build(name)
    if args.checksums:
        import release_checksums
        sums, man = release_checksums.write_release_files(args.checksums, ROOT)
        print(f"Checksums: {sums}, {man}", flush=True)


if __name__ == "__main__":
    main()

