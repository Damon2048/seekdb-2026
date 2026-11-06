#!/usr/bin/env python3
"""Checks local scoring/measurement validation; no GPU required."""
import copy
import unittest
import q5_benchmark as b


def measurement():
    return {"complete": True, "dataset": {"sha": "same"}, "build_seconds": 20,
            "groups": {str(k): {"nq": 4096, "integrity": True, "recall": .98,
                                "qps": 100} for k in (10, 100)}}


class MeasurementTests(unittest.TestCase):
    def test_query_ratios_use_geometric_mean(self):
        baseline = measurement()
        candidate = copy.deepcopy(baseline)
        candidate["build_seconds"] = 10
        candidate["groups"]["10"]["qps"] = 200
        candidate["groups"]["100"]["qps"] = 50
        result = b.speed_and_gates(baseline, candidate)
        self.assertEqual(result["build_speedup"], 2)
        self.assertEqual(result["query_speedup"], 1)
        self.assertEqual(result["measured_gate_failures"], [])

    def test_relative_recall_gate_is_stricter_than_absolute_minimum(self):
        baseline, candidate = measurement(), measurement()
        candidate["groups"]["100"]["recall"] = .974
        self.assertIn("recall@100_baseline_delta",
                      b.speed_and_gates(baseline, candidate)["measured_gate_failures"])
        candidate["groups"]["100"]["recall"] = .975
        self.assertEqual(b.speed_and_gates(baseline, candidate)["measured_gate_failures"], [])

    def test_query_gate_is_per_dataset_and_checks_nq(self):
        baseline, candidate = measurement(), measurement()
        for group in candidate["groups"].values():
            group["qps"] = 89
            group["nq"] = 4
        failures = b.speed_and_gates(baseline, candidate)["measured_gate_failures"]
        self.assertIn("query_regression", failures)
        self.assertIn("nq_is_not_4096", failures)

    def test_incomplete_and_different_data_cannot_be_compared(self):
        candidate = measurement()
        candidate["complete"] = False
        with self.assertRaises(ValueError):
            b.speed_and_gates(measurement(), candidate)
        candidate["complete"] = True
        candidate["dataset"] = {"sha": "different"}
        with self.assertRaises(ValueError):
            b.speed_and_gates(measurement(), candidate)

    def test_id_validation_checks_count_duplicates_and_membership(self):
        self.assertEqual(b.validate_ids(["-3", "1000"], 2, {-3, 1000}), [-3, 1000])
        for rows in (["-3"], ["-3", "-3"], ["-3", "99"]):
            with self.assertRaises(ValueError):
                b.validate_ids(rows, 2, {-3, 1000})

    def test_relative_and_absolute_memory_limits(self):
        baseline, candidate = measurement(), measurement()
        baseline["sampled_vram_peak_bytes"] = 1024**3
        candidate["sampled_vram_peak_bytes"] = 2 * 1024**3
        self.assertIn("relative_vram_limit",
                      b.speed_and_gates(baseline, candidate)["measured_gate_failures"])
        candidate["sampled_vram_peak_bytes"] = 46 * 1024**3
        candidate["sampled_host_peak_bytes"] = 97 * 1024**3
        failures = b.speed_and_gates(baseline, candidate)["measured_gate_failures"]
        self.assertIn("physical_vram_limit", failures)
        self.assertIn("host_memory_limit", failures)


if __name__ == "__main__":
    unittest.main()
