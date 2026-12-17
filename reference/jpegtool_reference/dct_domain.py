"""Small DCT-domain prototypes for linear 4:4:4 to 4:2:0 filtering.

The input is a grid of dequantized, orthonormal 8x8 DCT blocks. This module
composes source IDCT, the separable filter, and target DCT as block-local
matrices; it is a research prototype, not a production conversion path.
"""

import math

import numpy as np

from .dct import BLOCK_SIZE, dct_matrix
from .filters import _canonical_filter, filter_value


_SUPPORT = {"box": 0.5, "lanczos3": 3.0}


def _visible_shape(shape, block_grid: np.ndarray) -> tuple[int, int]:
    if len(shape) != 2:
        raise ValueError("visible shape must be (height, width)")
    height, width = shape
    if not isinstance(height, (int, np.integer)) or not isinstance(width, (int, np.integer)):
        raise ValueError("visible dimensions must be integers")
    if height <= 0 or width <= 0:
        raise ValueError("visible dimensions must be positive")
    if height > block_grid.shape[0] * BLOCK_SIZE or width > block_grid.shape[1] * BLOCK_SIZE:
        raise ValueError("visible shape exceeds the supplied source block grid")
    return int(height), int(width)


def _extend_index(index: int, length: int, edge: str) -> int:
    if edge == "replicate":
        return min(max(index, 0), length - 1)
    if edge == "mirror":
        if length == 1:
            return 0
        period = 2 * (length - 1)
        folded = index % period
        return folded if folded < length else period - folded
    raise ValueError("edge must be 'replicate' or 'mirror'")


def _axis_block_maps(
    source_length: int,
    target_block: int,
    filter_name: str,
    edge: str,
) -> dict[int, np.ndarray]:
    """Map each contributing source block's DCT to one target DCT axis."""
    target_length = (source_length + 1) // 2
    support = _SUPPORT[filter_name]
    target_start = target_block * BLOCK_SIZE
    target_positions = np.minimum(
        target_start + np.arange(BLOCK_SIZE, dtype=np.int64), target_length - 1
    )
    dct = dct_matrix(BLOCK_SIZE)
    sample_maps: dict[int, np.ndarray] = {}

    for local_target, target_index in enumerate(target_positions):
        center = 2.0 * float(target_index) + 0.5
        first = math.ceil(center - 2.0 * support)
        last = math.floor(center + 2.0 * support)
        raw_indices = np.arange(first, last + 1, dtype=np.int64)
        weights = np.asarray(
            filter_value(filter_name, (raw_indices - center) / 2.0), dtype=np.float64
        )
        active = weights != 0.0
        raw_indices = raw_indices[active]
        weights = weights[active]
        weight_sum = float(np.sum(weights, dtype=np.float64))
        if not math.isfinite(weight_sum) or abs(weight_sum) <= np.finfo(np.float64).tiny:
            raise ArithmeticError(f"{filter_name} filter has zero weight sum")
        weights /= weight_sum

        for raw_index, weight in zip(raw_indices, weights, strict=True):
            source_index = _extend_index(int(raw_index), source_length, edge)
            source_block, local_sample = divmod(source_index, BLOCK_SIZE)
            sample_map = sample_maps.setdefault(
                source_block, np.zeros((BLOCK_SIZE, BLOCK_SIZE), dtype=np.float64)
            )
            sample_map[local_target, local_sample] += float(weight)

    return {
        source_block: dct @ sample_map @ dct.T
        for source_block, sample_map in sample_maps.items()
    }


def downsample_dct_domain(
    source_coefficients,
    visible_shape: tuple[int, int],
    filter_name: str = "lanczos3",
    edge: str = "replicate",
) -> np.ndarray:
    """Return unquantized target DCT blocks without constructing a source plane.

    The result is mathematically equivalent to ``dct_plane(downsample_chroma(
    idct_plane(source_coefficients, visible_shape)))`` for the same linear
    filter, edge extension, and edge-replicated target-block padding. It
    accepts only Box and Lanczos3 and intentionally excludes anti-ringing,
    whose clipping makes the transform nonlinear.
    """
    coefficients = np.asarray(source_coefficients, dtype=np.float64)
    if coefficients.ndim != 4 or coefficients.shape[2:] != (BLOCK_SIZE, BLOCK_SIZE):
        raise ValueError("source coefficients must have shape (block_rows, block_columns, 8, 8)")
    if coefficients.shape[0] == 0 or coefficients.shape[1] == 0:
        raise ValueError("source coefficient grid must be non-empty")
    if not np.isfinite(coefficients).all():
        raise ValueError("source coefficients must contain only finite values")
    height, width = _visible_shape(visible_shape, coefficients)
    kernel = _canonical_filter(filter_name)
    if kernel not in _SUPPORT:
        raise ValueError("DCT-domain prototype supports only 'box' and 'lanczos3'")
    if edge not in ("replicate", "mirror"):
        raise ValueError("edge must be 'replicate' or 'mirror'")

    target_height = (height + 1) // 2
    target_width = (width + 1) // 2
    output_rows = (target_height + BLOCK_SIZE - 1) // BLOCK_SIZE
    output_columns = (target_width + BLOCK_SIZE - 1) // BLOCK_SIZE
    vertical_maps = [
        _axis_block_maps(height, block, kernel, edge) for block in range(output_rows)
    ]
    horizontal_maps = [
        _axis_block_maps(width, block, kernel, edge) for block in range(output_columns)
    ]
    output = np.zeros((output_rows, output_columns, BLOCK_SIZE, BLOCK_SIZE), dtype=np.float64)

    for target_y, maps_y in enumerate(vertical_maps):
        for target_x, maps_x in enumerate(horizontal_maps):
            target_coefficients = output[target_y, target_x]
            for source_y, map_y in maps_y.items():
                for source_x, map_x in maps_x.items():
                    target_coefficients += (
                        map_y
                        @ coefficients[source_y, source_x]
                        @ map_x.T
                    )
    return output
