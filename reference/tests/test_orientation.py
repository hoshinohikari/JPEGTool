import json
from pathlib import Path
import unittest

import numpy as np

from jpegtool_reference.dct import dct_plane, idct_plane
from jpegtool_reference.orientation import orient_plane, transform_coefficients, transform_quant_table


VECTORS = json.loads(
    (Path(__file__).parents[1] / "vectors" / "analytic_vectors.json").read_text(encoding="utf-8")
)


class OrientationTests(unittest.TestCase):
    def test_all_exif_orientations_match_literal_non_square_plane_vectors(self):
        vector = VECTORS["orientation"]
        source = np.asarray(vector["input"], dtype=np.int64)
        for orientation in range(1, 9):
            with self.subTest(orientation=orientation):
                expected = np.asarray(vector["expected"][str(orientation)], dtype=np.int64)
                np.testing.assert_array_equal(orient_plane(source, orientation), expected)

    def test_coefficient_mapping_matches_independent_spatial_transform_for_all_directions(self):
        rng = np.random.default_rng(0x4A504547)
        source_blocks = rng.normal(size=(2, 3, 8, 8)).astype(np.float64)
        for orientation in range(1, 9):
            with self.subTest(orientation=orientation):
                expected_plane = orient_plane(idct_plane(source_blocks, (16, 24)), orientation)
                expected_coefficients = dct_plane(expected_plane)
                actual_coefficients = transform_coefficients(source_blocks, orientation)
                self.assertEqual(actual_coefficients.shape, expected_coefficients.shape)
                np.testing.assert_allclose(actual_coefficients, expected_coefficients, rtol=0.0, atol=2e-12)

    def test_only_axis_exchanging_orientations_transpose_asymmetric_table(self):
        table = np.arange(64, dtype=np.uint16).reshape(8, 8)
        for orientation in range(1, 9):
            with self.subTest(orientation=orientation):
                expected = table.T if orientation in (5, 6, 7, 8) else table
                np.testing.assert_array_equal(transform_quant_table(table, orientation), expected)

    def test_invalid_orientation_is_rejected(self):
        with self.assertRaises(ValueError):
            orient_plane([[1]], 9)


if __name__ == "__main__":
    unittest.main()
