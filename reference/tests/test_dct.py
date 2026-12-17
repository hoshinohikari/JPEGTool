import json
from pathlib import Path
import unittest

import numpy as np

from jpegtool_reference.dct import dct2, dct_matrix, dct_plane, idct2, idct_plane


VECTORS = json.loads(
    (Path(__file__).parents[1] / "vectors" / "analytic_vectors.json").read_text(encoding="utf-8")
)


class NormalizedDctTests(unittest.TestCase):
    def test_dct_matrix_matches_analytic_two_point_transform(self):
        expected = np.asarray(VECTORS["dct"]["two_point_matrix"], dtype=np.float64)
        np.testing.assert_allclose(dct_matrix(2), expected, rtol=0.0, atol=1e-15)
        values = np.ones((2, 2), dtype=np.float64)
        expected_coefficients = np.asarray(
            VECTORS["dct"]["two_point_constant_coefficients"], dtype=np.float64
        )
        np.testing.assert_allclose(dct2(values), expected_coefficients, rtol=0.0, atol=1e-15)

    def test_constant_jpeg_block_has_only_analytic_dc_term(self):
        vector = VECTORS["dct"]
        samples = np.full(
            (vector["constant_block_size"], vector["constant_block_size"]),
            vector["constant_value"],
            dtype=np.float64,
        )
        coefficients = dct2(samples)
        self.assertAlmostEqual(coefficients[0, 0], vector["constant_dc"], delta=1e-14)
        np.testing.assert_allclose(coefficients[1:, :], vector["constant_ac"], atol=5e-14)
        np.testing.assert_allclose(coefficients[0, 1:], vector["constant_ac"], atol=5e-14)
        np.testing.assert_allclose(idct2(coefficients), samples, rtol=0.0, atol=2e-14)

    def test_float64_reference_keeps_samples_outside_eight_bit_range(self):
        samples = np.full((8, 8), 300.25, dtype=np.float64)
        coefficients = dct2(samples)
        self.assertAlmostEqual(coefficients[0, 0], 2402.0, delta=1e-12)
        np.testing.assert_allclose(coefficients[1:, :], 0.0, atol=5e-12)

    def test_plane_round_trip_trims_replicated_dct_padding(self):
        samples = np.arange(99, dtype=np.float64).reshape(9, 11) / 7.0
        coefficients = dct_plane(samples)
        self.assertEqual(coefficients.shape, (2, 2, 8, 8))
        np.testing.assert_allclose(idct_plane(coefficients, samples.shape), samples, atol=2e-13)


if __name__ == "__main__":
    unittest.main()
