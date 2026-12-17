import json
from pathlib import Path
import unittest

import numpy as np

from jpegtool_reference.metrics import (
    block_max_absolute_error,
    max_absolute_error,
    quantization_error_metrics,
    rmse,
    sample_error_increment,
    passes_quantization_limits,
)
from jpegtool_reference.quantization import dequantize, quantize, round_half_away_from_zero


VECTORS = json.loads(
    (Path(__file__).parents[1] / "vectors" / "analytic_vectors.json").read_text(encoding="utf-8")
)


class QuantizationTests(unittest.TestCase):
    def test_half_values_round_away_from_zero(self):
        vector = VECTORS["half_away_rounding"]
        actual = round_half_away_from_zero(vector["values"])
        np.testing.assert_array_equal(actual, vector["expected"])

    def test_quantize_and_dequantize_use_one_explicit_table(self):
        values = np.asarray([[-1.5, -0.5], [0.5, 1.5]], dtype=np.float64)
        table = np.ones((2, 2), dtype=np.float64)
        expected = np.asarray([[-2, -1], [1, 2]], dtype=np.int64)
        np.testing.assert_array_equal(quantize(values, table), expected)
        np.testing.assert_array_equal(dequantize(expected, table), expected.astype(np.float64))

    def test_quantization_rejects_non_positive_or_non_finite_steps(self):
        coefficients = np.ones((2, 2), dtype=np.float64)
        with self.assertRaises(ValueError):
            quantize(coefficients, np.asarray([[1.0, 0.0], [1.0, 1.0]]))
        with self.assertRaises(ValueError):
            dequantize(coefficients, np.full((2, 2), np.inf))


class ErrorMetricTests(unittest.TestCase):
    def test_candidate_error_metrics_use_q100_and_visible_samples(self):
        vector = VECTORS["quantization_error"]
        reference = np.asarray(vector["reference"], dtype=np.float64)
        q100 = np.asarray(vector["q100"], dtype=np.float64)
        candidate = np.asarray(vector["candidate"], dtype=np.float64)

        metrics = quantization_error_metrics(reference, candidate, q100)
        self.assertAlmostEqual(metrics.rmse, vector["candidate_rmse"], places=14)
        self.assertAlmostEqual(metrics.q100_rmse, vector["q100_rmse"], places=14)
        np.testing.assert_array_equal(
            metrics.sample_error_increment,
            np.asarray(vector["sample_error_increment"], dtype=np.float64),
        )
        self.assertEqual(metrics.max_sample_error_increment, vector["max_sample_error_increment"])
        self.assertTrue(
            passes_quantization_limits(
                reference,
                q100,
                q100,
                rmse_slack=0.0,
                block_slack=0.0,
                sample_error_limit=0.0,
            )
        )
        self.assertFalse(
            passes_quantization_limits(
                reference,
                candidate,
                q100,
                rmse_slack=0.0,
                block_slack=0.0,
                sample_error_limit=0.0,
            )
        )

    def test_scalar_and_block_metrics_respect_odd_visible_edges(self):
        vector = VECTORS["visible_block_edges"]
        height, width = vector["error_plane_shape"]
        reference = np.zeros((height, width), dtype=np.float64)
        candidate = reference.copy()
        for row, column, value in vector["nonzero_errors"]:
            candidate[row, column] = value
        self.assertEqual(rmse(reference, candidate), np.sqrt((4.0 + 16.0) / 81.0))
        self.assertEqual(max_absolute_error(reference, candidate), 4.0)
        np.testing.assert_array_equal(
            block_max_absolute_error(reference, candidate),
            np.asarray(vector["expected_block_maxima"], dtype=np.float64),
        )

    def test_sample_error_increment_is_signed_against_q100(self):
        reference = np.asarray([[0.0, 10.0]])
        q100 = np.asarray([[1.0, 12.0]])
        candidate = np.asarray([[3.0, 11.0]])
        np.testing.assert_array_equal(
            sample_error_increment(reference, candidate, q100),
            np.asarray([[2.0, -1.0]]),
        )

    def test_sample_error_bound_accepts_exact_limit_and_rejects_just_below_it(self):
        vector = VECTORS["quantization_error"]
        reference = np.asarray(vector["reference"], dtype=np.float64)
        q100 = np.asarray(vector["q100"], dtype=np.float64)
        candidate = np.asarray(vector["candidate"], dtype=np.float64)
        shared = dict(rmse_slack=100.0, block_slack=100.0)
        self.assertTrue(
            passes_quantization_limits(
                reference,
                candidate,
                q100,
                sample_error_limit=3.0,
                **shared,
            )
        )
        self.assertFalse(
            passes_quantization_limits(
                reference,
                candidate,
                q100,
                sample_error_limit=2.999,
                **shared,
            )
        )


if __name__ == "__main__":
    unittest.main()
