import unittest

import numpy as np

from jpegtool_reference.candidate_search import (
    scale_source_table,
    search_component_candidates,
    standard_chroma_table,
)


def one_block(frequency: int, coefficient: float) -> np.ndarray:
    blocks = np.zeros((1, 1, 8, 8), dtype=np.float64)
    blocks[0, 0].flat[frequency] = coefficient
    return blocks


def find_scale(result, scale: float):
    for candidate in result.candidates:
        if any(source.kind == "source_scale" and source.scale == scale for source in candidate.sources):
            return candidate
    return None


class CandidateSearchReferenceTests(unittest.TestCase):
    def test_coarse_and_refined_budgets_match_the_cpp_seam(self):
        result = search_component_candidates(
            np.zeros((1, 1, 8, 8)),
            (1, 1),
            np.full((8, 8), 200),
            rmse_slack=0.25,
            block_max_slack=1.0,
            sample_error_increment_limit=0.0,
        )
        self.assertEqual(result.initial_candidate_count, 7)
        self.assertEqual(result.refined_candidate_count, 5)
        self.assertEqual(len(result.candidates), 12)

    def test_error_can_pass_fail_then_pass_and_duplicate_sources_merge(self):
        result = search_component_candidates(
            one_block(0, 6.0),
            (1, 1),
            np.full((8, 8), 7),
            rmse_slack=10.0,
            block_max_slack=10.0,
            sample_error_increment_limit=0.2,
        )
        quarter, half, full = (find_scale(result, scale) for scale in (0.25, 0.5, 1.0))
        self.assertIsNotNone(quarter)
        self.assertIsNotNone(half)
        self.assertIsNotNone(full)
        self.assertTrue(quarter.qualifies)
        self.assertFalse(half.qualifies)
        self.assertTrue(full.qualifies)
        eighth = find_scale(result, 0.125)
        self.assertTrue(any(source.kind == "q100" for source in eighth.sources))
        self.assertEqual(result.initial_candidate_count, 6)

    def test_only_q100_can_qualify_for_a_component(self):
        result = search_component_candidates(
            one_block(63, 17.0),
            (1, 1),
            np.full((8, 8), 200),
            rmse_slack=10.0,
            block_max_slack=10.0,
            sample_error_increment_limit=0.0,
        )
        qualified = [candidate for candidate in result.candidates if candidate.qualifies]
        self.assertEqual(len(qualified), 1)
        self.assertEqual(qualified[0].sources[0].kind, "q100")

    def test_exact_sample_limit_is_inclusive_and_a_lower_limit_rejects(self):
        blocks = one_block(0, 4.0)
        table = np.full((8, 8), 3)
        exact = search_component_candidates(
            blocks,
            (1, 1),
            table,
            rmse_slack=10.0,
            block_max_slack=10.0,
            sample_error_increment_limit=0.125,
        )
        below = search_component_candidates(
            blocks,
            (1, 1),
            table,
            rmse_slack=10.0,
            block_max_slack=10.0,
            sample_error_increment_limit=0.124,
        )
        self.assertTrue(find_scale(exact, 1.0).qualifies)
        self.assertFalse(find_scale(below, 1.0).qualifies)
        self.assertAlmostEqual(
            find_scale(exact, 1.0).metrics.max_sample_error_increment, 0.125, places=14
        )

    def test_visible_edge_excludes_target_block_padding(self):
        blocks = one_block(63, 0.6)
        table = np.ones((8, 8), dtype=np.uint16)
        table.flat[63] = 2
        result = search_component_candidates(
            blocks,
            (1, 1),
            table,
            rmse_slack=10.0,
            block_max_slack=10.0,
            sample_error_increment_limit=1.0,
        )
        candidate = find_scale(result, 1.0)
        basis_value = 0.5 * np.cos(np.pi * 0.5 * 7.0 / 8.0)
        visible_weight = basis_value**2
        self.assertAlmostEqual(candidate.metrics.rmse, 0.6 * visible_weight, places=14)
        self.assertAlmostEqual(candidate.metrics.q100_rmse, 0.4 * visible_weight, places=14)
        self.assertAlmostEqual(
            candidate.metrics.max_sample_error_increment, 0.2 * visible_weight, places=14
        )

    def test_scaled_table_uses_natural_order_rounding_and_clamping(self):
        source = np.ones(64, dtype=np.uint16)
        source[:4] = (1, 7, 8, 2040)
        scaled = scale_source_table(source, 0.125)
        np.testing.assert_array_equal(scaled.flat[:4], (1, 1, 1, 255))

    def test_standard_q99_and_q98_chroma_tables_use_quality_scaling(self):
        np.testing.assert_array_equal(
            standard_chroma_table(99).flat[:8], (1, 1, 1, 1, 2, 2, 2, 2)
        )
        np.testing.assert_array_equal(
            standard_chroma_table(98).flat[:8], (1, 1, 1, 2, 4, 4, 4, 4)
        )


if __name__ == "__main__":
    unittest.main()
