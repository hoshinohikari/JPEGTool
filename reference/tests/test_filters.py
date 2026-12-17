import json
from pathlib import Path
import unittest

import numpy as np

from jpegtool_reference.filters import FILTER_NAMES, downsample_chroma, filter_value


VECTORS = json.loads(
    (Path(__file__).parents[1] / "vectors" / "analytic_vectors.json").read_text(encoding="utf-8")
)


class ChromaFilterTests(unittest.TestCase):
    def test_all_six_declared_kernels_have_fixed_support_and_center(self):
        self.assertEqual(
            FILTER_NAMES,
            ("box", "bilinear", "bicubic", "lanczos2", "lanczos3", "mitchell-netravali"),
        )
        for name in FILTER_NAMES:
            with self.subTest(filter=name):
                self.assertAlmostEqual(
                    filter_value(name, 0.0),
                    8.0 / 9.0 if name == "mitchell-netravali" else 1.0,
                )
                self.assertAlmostEqual(filter_value(name, -0.375), filter_value(name, 0.375))
                self.assertEqual(filter_value(name, 100.0), 0.0)

    def test_named_kernel_literals_pin_bicubic_and_mitchell_parameters(self):
        self.assertEqual(filter_value("box", 0.25), 1.0)
        self.assertEqual(filter_value("box", 0.5), 0.0)
        self.assertEqual(filter_value("bilinear", 0.5), 0.5)
        self.assertAlmostEqual(filter_value("bicubic", 0.5), 0.5625)
        self.assertEqual(filter_value("bicubic", 1.0), 0.0)
        self.assertAlmostEqual(filter_value("mitchell", 0.0), 8.0 / 9.0)
        self.assertAlmostEqual(filter_value("mitchell", 1.0), 1.0 / 18.0)
        self.assertAlmostEqual(filter_value("lanczos2", 1.0), 0.0, delta=1e-15)
        self.assertAlmostEqual(filter_value("lanczos3", 1.0), 0.0, delta=1e-15)

    def test_box_filter_uses_center_aligned_2x2_averages_and_replicates_odd_edges(self):
        vector = VECTORS["box_odd_edge"]
        actual = downsample_chroma(vector["input"], filter_name="box")
        np.testing.assert_array_equal(actual, np.asarray(vector["expected"], dtype=np.float64))

    def test_every_kernel_preserves_constants_for_odd_shapes_and_both_extensions(self):
        for name in FILTER_NAMES:
            for edge in ("replicate", "mirror"):
                for constant in (-17.25, 300.25):
                    samples = np.full((5, 7), constant, dtype=np.float64)
                    with self.subTest(filter=name, edge=edge, constant=constant):
                        actual = downsample_chroma(samples, filter_name=name, edge=edge)
                        self.assertEqual(actual.shape, (3, 4))
                        np.testing.assert_allclose(actual, constant, rtol=0.0, atol=1e-13)

    def test_box_impulse_averages_across_the_center_aligned_source_cell(self):
        vector = VECTORS["box_impulse"]
        actual = downsample_chroma(vector["input"], filter_name="box")
        np.testing.assert_array_equal(actual, np.asarray(vector["expected"], dtype=np.float64))

    def test_mirror_edge_does_not_repeat_the_terminal_sample(self):
        samples = np.asarray([[0.0, 0.0, 0.0, 0.0, 10.0]])
        replicated = downsample_chroma(samples, filter_name="box", edge="replicate")
        mirrored = downsample_chroma(samples, filter_name="box", edge="mirror")
        self.assertEqual(replicated[0, -1], 10.0)
        self.assertEqual(mirrored[0, -1], 5.0)

    def test_center_alignment_preserves_an_interior_affine_ramp_for_all_kernels(self):
        yy, xx = np.mgrid[0:32, 0:32]
        samples = xx.astype(np.float64) + 2.0 * yy
        expected = (2 * 6 + 0.5) + 2.0 * (2 * 6 + 0.5)
        for name in FILTER_NAMES:
            with self.subTest(filter=name):
                actual = downsample_chroma(samples, filter_name=name)[6, 6]
                self.assertAlmostEqual(actual, expected, delta=2e-12)

    def test_single_sample_plane_repeats_for_each_kernel(self):
        for name in FILTER_NAMES:
            with self.subTest(filter=name):
                actual = downsample_chroma([[5.5]], filter_name=name)
                np.testing.assert_allclose(actual, [[5.5]], rtol=0.0, atol=5e-15)


if __name__ == "__main__":
    unittest.main()
