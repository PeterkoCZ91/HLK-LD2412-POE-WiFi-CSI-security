"""Cista logika smoke_test.py; zadna sit."""
import gzip
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import smoke_test as st  # noqa: E402


class RadarVerdictTests(unittest.TestCase):
    def test_latched_radarless_unit_skips(self):
        h = {"radar_monitoring_disabled": True, "uart_state": "DISCONNECTED", "frame_rate": 0, "uptime": 50}
        self.assertEqual(st.radar_verdict(h)[0], "SKIP")

    def test_running_radar_passes(self):
        h = {"uart_state": "RUNNING", "frame_rate": 20, "uptime": 5000}
        self.assertEqual(st.radar_verdict(h)[0], "PASS")

    def test_dead_radar_right_after_boot_warns(self):
        h = {"uart_state": "DISCONNECTED", "frame_rate": 0, "uptime": 54}
        self.assertEqual(st.radar_verdict(h)[0], "WARN")

    def test_dead_radar_after_grace_fails(self):
        h = {"uart_state": "DISCONNECTED", "frame_rate": 0, "uptime": 5000}
        self.assertEqual(st.radar_verdict(h)[0], "FAIL")

    def test_missing_uptime_fails(self):
        self.assertEqual(st.radar_verdict({"uart_state": "", "frame_rate": 0})[0], "FAIL")


class _Resp:
    def __init__(self, body, headers):
        self.status, self._body, self.headers = 200, body, headers

    def read(self):
        return self._body

    def __enter__(self):
        return self

    def __exit__(self, *a):
        return False


class HttpGetTests(unittest.TestCase):
    def test_gzip_body_is_decoded(self):
        raw = b"<html>" + b"x" * 60000
        resp = _Resp(gzip.compress(raw), {"Content-Encoding": "gzip"})
        with mock.patch.object(st.urllib.request, "urlopen", return_value=resp):
            self.assertEqual(st.http_get("192.0.2.1", "/")[1], raw)

    def test_plain_body_untouched(self):
        resp = _Resp(b"v5.8.4", {})
        with mock.patch.object(st.urllib.request, "urlopen", return_value=resp):
            self.assertEqual(st.http_get("192.0.2.1", "/api/version")[1], b"v5.8.4")


if __name__ == "__main__":
    unittest.main()
