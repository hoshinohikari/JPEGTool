"""EXIF direction mappings for sample planes and JPEG coefficient blocks."""

import numpy as np


_U_SIGN = np.where(np.arange(8) % 2 == 0, 1, -1)
_V_SIGN = _U_SIGN.copy()


def _orientation_number(orientation: int) -> int:
    if isinstance(orientation, bool) or not isinstance(orientation, (int, np.integer)):
        raise ValueError("orientation must be an integer from 1 through 8")
    number = int(orientation)
    if not 1 <= number <= 8:
        raise ValueError("orientation must be an integer from 1 through 8")
    return number


def _orient_axes(array: np.ndarray, orientation: int, axes: tuple[int, int]) -> np.ndarray:
    first, second = axes
    if orientation == 1:
        transformed = array
    elif orientation == 2:
        transformed = np.flip(array, axis=second)
    elif orientation == 3:
        transformed = np.flip(array, axis=(first, second))
    elif orientation == 4:
        transformed = np.flip(array, axis=first)
    elif orientation == 5:
        transformed = np.swapaxes(array, first, second)
    elif orientation == 6:
        transformed = np.rot90(array, k=3, axes=(first, second))
    elif orientation == 7:
        transformed = np.flip(
            np.swapaxes(array, first, second),
            axis=(first, second),
        )
    else:
        transformed = np.rot90(array, k=1, axes=(first, second))
    return transformed.copy()


def orient_plane(plane, orientation: int) -> np.ndarray:
    """Map a 2D sample plane using EXIF/TIFF orientation 1 through 8."""
    number = _orientation_number(orientation)
    samples = np.asarray(plane)
    if samples.ndim != 2 or any(dimension == 0 for dimension in samples.shape):
        raise ValueError("plane must be a non-empty 2D array")
    return _orient_axes(samples, number, (0, 1))


def transform_coefficients(blocks, orientation: int) -> np.ndarray:
    """Rearrange an 8x8 quantized or float coefficient block grid.

    Block axes are `(block_y, block_x)` and frequency axes are `(v, u)`,
    matching natural JPEG coefficient order `8*v + u`.
    """
    number = _orientation_number(orientation)
    coefficients = np.asarray(blocks)
    if coefficients.ndim != 4 or coefficients.shape[2:] != (8, 8):
        raise ValueError("blocks must have shape (block_rows, block_columns, 8, 8)")
    if coefficients.shape[0] == 0 or coefficients.shape[1] == 0:
        raise ValueError("block grid must be non-empty")
    if coefficients.dtype.kind not in "iuf":
        raise ValueError("coefficients must be real integer or floating-point values")
    if coefficients.dtype.kind == "f" and not np.isfinite(coefficients).all():
        raise ValueError("coefficients must contain only finite values")
    if coefficients.dtype.kind == "u":
        coefficients = coefficients.astype(np.int64)

    transformed = _orient_axes(coefficients, number, (0, 1))
    if number >= 5:
        transformed = np.swapaxes(transformed, -1, -2)

    if number in (2, 6):
        transformed = transformed * _U_SIGN[np.newaxis, np.newaxis, np.newaxis, :]
    elif number in (4, 8):
        transformed = transformed * _V_SIGN[np.newaxis, np.newaxis, :, np.newaxis]
    elif number in (3, 7):
        signs = _V_SIGN[:, np.newaxis] * _U_SIGN[np.newaxis, :]
        transformed = transformed * signs[np.newaxis, np.newaxis, :, :]
    return transformed


def transform_quant_table(table, orientation: int) -> np.ndarray:
    """Map a natural-order 8x8 quantization table with its coefficient plane."""
    number = _orientation_number(orientation)
    quant_table = np.asarray(table)
    if quant_table.shape != (8, 8):
        raise ValueError("quantization table must be 8x8")
    if quant_table.dtype.kind not in "iuf" or not np.isfinite(quant_table).all():
        raise ValueError("quantization table must contain finite real values")
    if number >= 5:
        return quant_table.T.copy()
    return quant_table.copy()
