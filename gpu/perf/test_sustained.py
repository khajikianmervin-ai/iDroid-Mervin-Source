# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay regressions requiring neither adb nor a GPU."""
import unittest

from sustained import summary


class SummaryTests(unittest.TestCase):
    def replay(self, frames, **extra):
        record = dict(start_ns=0, end_ns=2_000_000_000, timestamps_ns=frames,
                      capture_gaps=[], ready_ns=[None] * len(frames))
        record.update(extra)
        return summary(record, 120)

    def test_no_present_means_whole_gesture_stall(self):
        result = self.replay([])
        self.assertEqual(result["fps"], 0)
        self.assertEqual(result["worst_full_second_frames"], 0)
        self.assertIsNone(result["p99_ms"])
        self.assertIsNone(result["estimated_missed_refreshes"])
        self.assertEqual(result["longest_without_new_present"],
                         dict(ms=2000, location="entire_gesture"))

    def test_one_present_compares_both_edges(self):
        for t, loc in ((200_000_000, "before_up"), (1_800_000_000, "after_down")):
            with self.subTest(t=t):
                result = self.replay([t])
                self.assertEqual(result["fps"], 0.5)
                self.assertIsNone(result["max_ms"])
                self.assertEqual(result["longest_without_new_present"], dict(ms=1800, location=loc))

    def test_two_presents_keep_interval_metrics(self):
        result = self.replay([100_000_000, 1_900_000_000])
        self.assertEqual(result["p99_ms"], 1800)
        self.assertEqual(result["longest_without_new_present"],
                         dict(ms=1800, location="between_presents"))

    def test_sparse_incomplete_capture_is_not_a_stall(self):
        for frames, gaps in (([], [[1, 2]]), ([1], None)):
            with self.subTest(frames=frames):
                with self.assertRaises(ValueError):
                    self.replay(frames, capture_gaps=gaps)

    def test_missed_refreshes_need_complete_fixed_cadence(self):
        frames = [100_000_000, 116_666_667]
        for periods, gaps, expected in (([8_333_333], [], 1),
                                        ([8_333_333, 16_666_667], [], None),
                                        ([16_666_667], [], None),
                                        ([8_333_333], [[1, 2]], None),
                                        ([], [], None)):
            with self.subTest(periods=periods, gaps=gaps):
                result = self.replay(frames, refresh_periods_ns=periods, capture_gaps=gaps)
                self.assertEqual(result["estimated_missed_refreshes"], expected)
                self.assertEqual(result["p99_ms"], 16.67)

    def test_out_of_order_frames_rejected(self):
        with self.assertRaises(ValueError):
            self.replay([10, 10])


if __name__ == "__main__":
    unittest.main()
