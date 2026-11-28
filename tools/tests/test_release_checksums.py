import hashlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import release_checksums as rc  # noqa: E402
import verify_reproducible as vr  # noqa: E402


class SumsFormat(unittest.TestCase):
    def test_format_sorted_two_spaces(self):
        a, b = "a" * 64, "b" * 64
        text = rc.format_sums([(b, "firmware-v1.0.0-x.bin"), (a, "firmware-v0.9.0-x.bin")])
        self.assertEqual(text, f"{a}  firmware-v0.9.0-x.bin\n{b}  firmware-v1.0.0-x.bin\n")
        self.assertEqual(rc.parse_sums(text)[0], (a, "firmware-v0.9.0-x.bin"))

    def test_rejects_bad(self):
        with self.assertRaises(ValueError):
            rc.format_sums([("zz", "x.bin")])
        with self.assertRaises(ValueError):
            rc.format_sums([("a" * 64, "x\ny.bin")])
        with self.assertRaises(ValueError):
            rc.parse_sums("garbage")

    def test_version_and_manifest(self):
        self.assertEqual(rc.version_from_name("firmware-v5.7.4-poe-wifi-csi.bin"), "5.7.4")
        self.assertEqual(rc.version_from_name("foo.bin"), "unknown")
        m = rc.build_manifest([("firmware-v5.7.4-a.bin", "c" * 64, 10)], "abc", True, {"c" * 64: "envX"})
        self.assertEqual(m["files"][0]["env"], "envX")
        self.assertEqual(m["files"][0]["size"], 10)
        self.assertTrue(m["dirty"])

    def test_write_and_sha256sum_check(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            (d / "firmware-v1.2.3-a.bin").write_bytes(b"hello")
            (d / "firmware-v1.2.4-b.bin").write_bytes(b"world")
            sums, man = rc.write_release_files(d, root=d)
            self.assertIn(hashlib.sha256(b"hello").hexdigest(), sums.read_text())
            r = subprocess.run(["sha256sum", "-c", "SHA256SUMS"], cwd=d, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue(man.is_file())

    def test_no_bins(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(FileNotFoundError):
                rc.write_release_files(d, root=d)


class Reproducibility(unittest.TestCase):
    def test_identical(self):
        out = []
        self.assertEqual(vr.verify("e", lambda e: (b"abc", b"elf"), out.append), 0)
        self.assertIn("REPRODUKOVATELNÉ", out[-1])

    def test_different_reports_cause(self):
        runs = iter([(b"\x00Nov 24 2026\x00xx", b"/root/proj/a.c\x00 Nov 24 2026"),
                     (b"\x00Nov 25 2026\x00xx", b"/root/proj/a.c\x00 Nov 25 2026")])
        out = []
        self.assertEqual(vr.verify("e", lambda e: next(runs), out.append), 1)
        text = "\n".join(out)
        self.assertIn("NEREPRODUKOVATELNÉ", text)
        self.assertIn("__DATE__", text)
        self.assertIn("absolutní cesty", text)

    def test_diff_bytes(self):
        self.assertEqual(vr.diff_bytes(b"abcd", b"abXd"), (1, [2], 0))
        self.assertEqual(vr.diff_bytes(b"abc", b"abcde")[2], -2)


if __name__ == "__main__":
    unittest.main()
