import unittest

import numpy as np

from jpegtool_reference.dct import dct_plane, idct_plane
from jpegtool_reference.dct_domain import downsample_dct_domain
from jpegtool_reference.filters import downsample_chroma
from jpegtool_reference.quantization import round_half_away_from_zero


class DctDomainChromaTests(unittest.TestCase):
    @staticmethod
    def spatial_reference(source_coefficients, visible_shape, filter_name, edge):
        source = idct_plane(source_coefficients, visible_shape)
        target = downsample_chroma(source, filter_name=filter_name, edge=edge)
        return dct_plane(target)

    def test_box_and_lanczos_map_each_source_dct_basis_into_the_target_block(self):
        visible_shape = (16, 16)
        for filter_name in ("box", "lanczos3"):
            for block_y in range(2):
                for block_x in range(2):
                    for frequency_y in range(8):
                        for frequency_x in range(8):
                            with self.subTest(
                                filter=filter_name,
                                source_block=(block_y, block_x),
                                source_frequency=(frequency_y, frequency_x),
                            ):
                                source_coefficients = np.zeros((2, 2, 8, 8), dtype=np.float64)
                                source_coefficients[
                                    block_y, block_x, frequency_y, frequency_x
                                ] = 1.0
                                expected = self.spatial_reference(
                                    source_coefficients,
                                    visible_shape,
                                    filter_name,
                                    "replicate",
                                )
                                actual = downsample_dct_domain(
                                    source_coefficients,
                                    visible_shape,
                                    filter_name=filter_name,
                                )
                                self.assertLessEqual(
                                    float(np.max(np.abs(actual - expected))), 1e-7
                                )

    def test_lanczos3_four_source_block_neighborhood_matches_spatial_reference(self):
        source_coefficients = np.zeros((4, 7, 8, 8), dtype=np.float64)
        source_coefficients[1, 6, 2, 3] = 1.0
        visible_shape = (32, 56)
        expected = self.spatial_reference(
            source_coefficients, visible_shape, "lanczos3", "replicate"
        )
        actual = downsample_dct_domain(
            source_coefficients, visible_shape, filter_name="lanczos3"
        )
        self.assertGreater(float(np.max(np.abs(actual[0, 2]))), 1e-8)
        self.assertLessEqual(float(np.max(np.abs(actual - expected))), 1e-7)

    def test_random_blocks_match_both_linear_filters_and_edge_rules(self):
        generator = np.random.default_rng(0xD_C7)
        for visible_shape in ((1, 1), (7, 9), (8, 8), (9, 17), (15, 16), (17, 33), (64, 80)):
            height, width = visible_shape
            source_coefficients = generator.normal(
                size=(((height + 7) // 8), ((width + 7) // 8), 8, 8)
            )
            for filter_name in ("box", "lanczos3"):
                for edge in ("replicate", "mirror"):
                    with self.subTest(shape=visible_shape, filter=filter_name, edge=edge):
                        expected = self.spatial_reference(
                            source_coefficients, visible_shape, filter_name, edge
                        )
                        actual = downsample_dct_domain(
                            source_coefficients,
                            visible_shape,
                            filter_name=filter_name,
                            edge=edge,
                        )
                        self.assertEqual(actual.shape, expected.shape)
                        self.assertLessEqual(
                            float(np.max(np.abs(actual - expected))), 1e-7
                        )

    def test_spatial_impulses_at_block_and_visible_edges_match_both_filters(self):
        for row, column in ((0, 0), (7, 8), (8, 7), (15, 16), (16, 32)):
            samples = np.zeros((17, 33), dtype=np.float64)
            samples[row, column] = 1.0
            source_coefficients = dct_plane(samples)
            for filter_name in ("box", "lanczos3"):
                with self.subTest(impulse=(row, column), filter=filter_name):
                    expected = self.spatial_reference(
                        source_coefficients, samples.shape, filter_name, "replicate"
                    )
                    actual = downsample_dct_domain(
                        source_coefficients, samples.shape, filter_name=filter_name
                    )
                    self.assertLessEqual(
                        float(np.max(np.abs(actual - expected))), 1e-7
                    )

    def test_exact_half_rounds_away_and_lanczos_near_tie_is_inspected(self):
        self.assertEqual(round_half_away_from_zero(0.5), 1)
        self.assertEqual(round_half_away_from_zero(-0.5), -1)
        below_half = np.nextafter(0.5, 0.0)
        self.assertLess(below_half, 0.5)
        self.assertEqual(round_half_away_from_zero(below_half), 1)

        source_dc = np.nextafter(0.5, np.inf)
        for sign in (-1.0, 1.0):
            source_coefficients = np.zeros((3, 3, 8, 8), dtype=np.float64)
            source_coefficients[..., 0, 0] = sign * source_dc
            visible_shape = (17, 17)
            expected = self.spatial_reference(
                source_coefficients, visible_shape, "lanczos3", "replicate"
            )
            actual = downsample_dct_domain(
                source_coefficients, visible_shape, filter_name="lanczos3"
            )
            oracle_value = float(expected[0, 0, 0, 0])
            fused_value = float(actual[0, 0, 0, 0])
            self.assertLessEqual(abs(fused_value - oracle_value), 1e-7)
            self.assertLessEqual(abs(abs(oracle_value) - 0.5), 1e-14)
            self.assertLessEqual(abs(abs(fused_value) - 0.5), 1e-14)


if __name__ == "__main__":
    unittest.main()
