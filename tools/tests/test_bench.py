"""Cista logika bench nastroju; zadna sit."""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bench"))
import bench_check as bc  # noqa: E402
import summarize as sm  # noqa: E402


def health(**kw):
    h = {"uptime": 1000, "fw_version": "v5.7.4", "free_heap": 60000, "min_heap": 50000,
         "coredump_present": False, "csi_data_ok": True,
         "reset_history": [{"reason": "Power-on", "cause": "none"}],
         "mqtt": {"enabled": True, "connected": True, "last_publish_age_s": 3,
                  "publish_fail_streak": 0, "reconnect_total": 1, "dms_restart_count": 0}}
    h.update(kw)
    return h


def smp(t=0, ver="v5.7.4", **kw):
    return {"t": t, "version": ver, "health": health(**kw)}


def status(checks, name):
    return next(c["status"] for c in checks if c["check"] == name)


class EvalTests(unittest.TestCase):
    def test_all_ok(self):
        c = bc.evaluate("v5.7.4", [smp(0), smp(5, uptime=1005)])
        self.assertEqual(bc.overall(c), bc.OK, c)

    def test_wrong_version(self):
        self.assertEqual(status(bc.evaluate("v5.7.5", [smp()]), "fw_version"), bc.FAIL)

    def test_version_text_mismatch(self):
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(ver="v5.7.3")]), "fw_version"), bc.FAIL)

    def test_uptime_decrease(self):
        c = bc.evaluate("v5.7.4", [smp(0, uptime=1000), smp(5, uptime=10)])
        self.assertEqual(status(c, "uptime"), bc.FAIL)

    def test_uptime_frozen(self):
        c = bc.evaluate("v5.7.4", [smp(0), smp(5)])
        self.assertEqual(status(c, "uptime"), bc.FAIL)

    def test_single_sample_skips_uptime(self):
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp()]), "uptime"), bc.SKIP)

    def test_heap_thresholds(self):
        c = bc.evaluate("v5.7.4", [smp(min_heap=8000, free_heap=20000)])
        self.assertEqual(status(c, "min_heap"), bc.FAIL)
        self.assertEqual(status(c, "free_heap"), bc.WARN)

    def test_panic_last_reset(self):
        rh = [{"reason": "Exception/Panic", "cause": "none"}]
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(reset_history=rh)]), "last_reset"), bc.FAIL)
        c = bc.evaluate("v5.7.4", [smp(reset_history=rh)], {"allow_last_reset": True})
        self.assertEqual(status(c, "last_reset"), bc.WARN)

    def test_oom_cause(self):
        rh = [{"reason": "Software reset", "cause": "oom_gate heap=1/1"}]
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(reset_history=rh)]), "last_reset"), bc.FAIL)

    def test_coredump(self):
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(coredump_present=True)]), "coredump"), bc.FAIL)

    def test_mqtt_disconnected(self):
        m = {"enabled": True, "connected": False}
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(mqtt=m)]), "mqtt"), bc.FAIL)

    def test_mqtt_stale_publish_warns(self):
        m = {"enabled": True, "connected": True, "last_publish_age_s": 999}
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(mqtt=m)]), "mqtt"), bc.WARN)

    def test_mqtt_disabled_skipped(self):
        self.assertEqual(status(bc.evaluate("v5.7.4", [smp(mqtt={"enabled": False})]), "mqtt"), bc.SKIP)

    def test_health_flags(self):
        c = bc.evaluate("v5.7.4", [smp(csi_data_ok=False)])
        self.assertEqual(status(c, "health_flags"), bc.WARN)


class SummarizeTests(unittest.TestCase):
    def test_slope(self):
        pts = [(0, 50000), (3600, 49000), (7200, 48000)]
        self.assertAlmostEqual(sm.slope_per_hour(pts), -1000.0)
        self.assertIsNone(sm.slope_per_hour([(0, 1)]))

    def test_counter_delta_with_reboot(self):
        self.assertEqual(sm.counter_delta([1, 3, 0, 2]), 2 + 0 + 2)

    def test_summarize(self):
        recs = [
            {"ts": 0, "node": "a", "uptime": 10, "min_heap": 50000, "mqtt_reconnect_total": 1},
            {"ts": 3600, "node": "a", "uptime": 3610, "min_heap": 49000, "mqtt_reconnect_total": 4},
            {"ts": 7200, "node": "a", "error": "timeout"},
        ]
        s = sm.summarize(recs)["a"]
        self.assertEqual(s["mqtt_reconnect_delta"], 3)
        self.assertEqual(s["errors"], 1)
        self.assertAlmostEqual(s["min_heap_slope_per_h"], -1000.0)


if __name__ == "__main__":
    unittest.main()
