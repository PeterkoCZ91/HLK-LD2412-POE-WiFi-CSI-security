"""Cista logika csi_record / csi_summarize; zadna sit."""
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bench"))
import csi_record as cr  # noqa: E402
import csi_summarize as cs  # noqa: E402


def row(label, motion, var=1.0, turb=2.0):
    return {"t": 0, "label": label, "csi": {"motion": motion, "variance": var,
                                            "turbulence": turb, "pps": 100}, "radar": None}


class ParseTests(unittest.TestCase):
    def test_parse_csi_filters_fields(self):
        c = cr.parse_csi({"active": True, "motion": True, "variance": 3.5, "secret": 1})
        self.assertEqual(c, {"motion": True, "variance": 3.5})

    def test_parse_csi_inactive(self):
        self.assertIsNone(cr.parse_csi({"active": False}))
        self.assertIsNone(cr.parse_csi([]))

    def test_parse_radar_present(self):
        self.assertTrue(cr.parse_radar({"state": "hold", "distance_mm": 900})["present"])
        self.assertFalse(cr.parse_radar({"state": "idle"})["present"])
        self.assertIsNone(cr.parse_radar({"error": "mutex_timeout"}))

    def test_parse_sse(self):
        self.assertEqual(cr.parse_sse_line('data: {"a":1}\n'), {"a": 1})
        self.assertIsNone(cr.parse_sse_line("data: hello!"))
        self.assertIsNone(cr.parse_sse_line("event: telemetry"))

    def test_build_row_sse(self):
        r = cr.build_row(1.0, "empty", {}, {}, {"csi": {"variance": 2, "x": 9}}, 0.1234)
        self.assertEqual(r["sse"], {"variance": 2})
        self.assertEqual(r["sse_age_s"], 0.123)

    def test_label_keys(self):
        s = cr.LabelState()
        self.assertEqual(s.handle_key("1\n"), "still")
        self.assertEqual(s.get(), "still")
        self.assertIsNone(s.handle_key("9"))
        self.assertEqual(s.get(), "still")
        s.handle_key("Q")
        self.assertTrue(s.stop.is_set())


class SummarizeTests(unittest.TestCase):
    def test_percentile(self):
        self.assertEqual(cs.percentile([1, 2, 3, 4, 5], 50), 3)
        self.assertAlmostEqual(cs.percentile(list(range(101)), 95), 95)
        self.assertEqual(cs.percentile([7], 95), 7)

    def test_summary_and_rates(self):
        rows = [row("motion", True)] * 8 + [row("motion", False)] * 2 \
            + [row("empty", False)] * 9 + [row("empty", True)] \
            + [row("still", False, var=5.0)] * 10
        s = cs.summarize(rows)
        self.assertEqual(s["motion"]["n"], 10)
        self.assertAlmostEqual(s["motion"]["motion_frac"], 0.8)
        self.assertAlmostEqual(s["still"]["metrics"]["variance"]["mean"], 5.0)
        r = cs.rates(s)
        self.assertAlmostEqual(r["tpr"], 0.8)
        self.assertAlmostEqual(r["fpr"], 1 / 20)

    def test_missing_csi_and_no_positive(self):
        s = cs.summarize([{"label": "empty", "csi": None, "radar": None}])
        self.assertIsNone(s["empty"]["metrics"]["variance"])
        self.assertIsNone(s["empty"]["motion_frac"])
        self.assertEqual(cs.rates(s), {"tpr": None, "fpr": None})
        self.assertIn("n/a", cs.format_table(s))

    def test_load_rows_skips_truncated(self):
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, "a.jsonl")
            with open(p, "w") as f:
                f.write(json.dumps(row("empty", False)) + "\n\n{\"label\": \"em")
            self.assertEqual(len(cs.load_rows([p])), 1)


if __name__ == "__main__":
    unittest.main()
