"""Explicit-table quantization and the JPEGTool half-away rounding rule."""

import numpy as np


def round_half_away_from_zero(values):
    """Round finite values to the nearest integer, resolving ties away from zero."""
    array = np.asarray(values, dtype=np.float64)
    if not np.isfinite(array).all():
        raise ValueError("values must contain only finite numbers")
    magnitude = np.floor(np.abs(array) + 0.5)
    if np.any(magnitude >= float(np.iinfo(np.int64).max)):
        raise OverflowError("rounded value does not fit in int64")
    rounded = np.copysign(magnitude, array).astype(np.int64)
    if np.ndim(values) == 0:
        return int(rounded)
    return rounded


def _validate_pair(coefficients, quant_table) -> tuple[np.ndarray, np.ndarray]:
    values = np.asarray(coefficients, dtype=np.float64)
    table = np.asarray(quant_table, dtype=np.float64)
    if values.ndim < 2 or any(dimension == 0 for dimension in values.shape):
        raise ValueError("coefficients must have at least two non-empty dimensions")
    if table.ndim != 2 or table.shape != values.shape[-2:]:
        raise ValueError("quantization table shape must match the coefficient frequency axes")
    if not np.isfinite(values).all():
        raise ValueError("coefficients must contain only finite values")
    if not np.isfinite(table).all() or np.any(table <= 0.0):
        raise ValueError("quantization steps must be finite and positive")
    return values, table


def quantize(coefficients, quant_table) -> np.ndarray:
    """Divide by an explicit quantization table and round ties away from zero."""
    values, table = _validate_pair(coefficients, quant_table)
    return round_half_away_from_zero(values / table)


def dequantize(coefficients, quant_table) -> np.ndarray:
    """Multiply quantized coefficients by their explicit quantization table."""
    values, table = _validate_pair(coefficients, quant_table)
    reconstructed = values * table
    if not np.isfinite(reconstructed).all():
        raise OverflowError("dequantized coefficients overflow float64")
    return reconstructed
