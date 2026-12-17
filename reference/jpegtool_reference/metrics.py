"""Visible-sample error measurements used by the independent reference."""

from dataclasses import dataclass

import numpy as np


def _plane(values, name: str) -> np.ndarray:
    array = np.asarray(values, dtype=np.float64)
    if array.ndim != 2 or any(dimension == 0 for dimension in array.shape):
        raise ValueError(f"{name} must be a non-empty 2D plane")
    if not np.isfinite(array).all():
        raise ValueError(f"{name} must contain only finite values")
    return array


def _same_shape(*arrays: np.ndarray) -> None:
    if any(array.shape != arrays[0].shape for array in arrays[1:]):
        raise ValueError("sample planes must have identical visible dimensions")


def _difference(reference, candidate) -> np.ndarray:
    expected = _plane(reference, "reference")
    actual = _plane(candidate, "candidate")
    _same_shape(expected, actual)
    return actual - expected


def rmse(reference, candidate) -> float:
    """Root mean squared difference over all visible samples."""
    difference = _difference(reference, candidate)
    return float(np.sqrt(np.mean(np.square(difference), dtype=np.float64)))


def max_absolute_error(reference, candidate) -> float:
    """Largest absolute sample difference over the visible plane."""
    difference = _difference(reference, candidate)
    return float(np.max(np.abs(difference)))


def block_max_absolute_error(reference, candidate, block_size: int = 8) -> np.ndarray:
    """Return visible-only maximum absolute errors for each spatial block."""
    difference = np.abs(_difference(reference, candidate))
    if isinstance(block_size, bool) or not isinstance(block_size, (int, np.integer)) or block_size <= 0:
        raise ValueError("block size must be a positive integer")
    rows = (difference.shape[0] + block_size - 1) // block_size
    columns = (difference.shape[1] + block_size - 1) // block_size
    maxima = np.empty((rows, columns), dtype=np.float64)
    for block_y in range(rows):
        for block_x in range(columns):
            top = block_y * block_size
            left = block_x * block_size
            region = difference[
                top : min(top + block_size, difference.shape[0]),
                left : min(left + block_size, difference.shape[1]),
            ]
            maxima[block_y, block_x] = np.max(region)
    return maxima


def sample_error_increment(reference, candidate, q100) -> np.ndarray:
    """Return |candidate-reference| - |Q100-reference| for each visible sample."""
    expected = _plane(reference, "reference")
    actual = _plane(candidate, "candidate")
    baseline = _plane(q100, "Q100")
    _same_shape(expected, actual, baseline)
    return np.abs(actual - expected) - np.abs(baseline - expected)


@dataclass(frozen=True)
class QuantizationErrorMetrics:
    rmse: float
    max_abs_error: float
    block_max_abs_error: np.ndarray
    q100_rmse: float
    q100_max_abs_error: float
    q100_block_max_abs_error: np.ndarray
    sample_error_increment: np.ndarray
    max_sample_error_increment: float


def quantization_error_metrics(reference, candidate, q100, block_size: int = 8) -> QuantizationErrorMetrics:
    """Measure a quantized candidate against the pre-quantized plane and Q100."""
    expected = _plane(reference, "reference")
    actual = _plane(candidate, "candidate")
    baseline = _plane(q100, "Q100")
    _same_shape(expected, actual, baseline)
    increments = sample_error_increment(expected, actual, baseline)
    return QuantizationErrorMetrics(
        rmse=rmse(expected, actual),
        max_abs_error=max_absolute_error(expected, actual),
        block_max_abs_error=block_max_absolute_error(expected, actual, block_size),
        q100_rmse=rmse(expected, baseline),
        q100_max_abs_error=max_absolute_error(expected, baseline),
        q100_block_max_abs_error=block_max_absolute_error(expected, baseline, block_size),
        sample_error_increment=increments,
        max_sample_error_increment=float(np.max(increments)),
    )


def passes_quantization_limits(
    reference,
    candidate,
    q100,
    *,
    rmse_slack: float = 0.25,
    block_slack: float = 1.0,
    sample_error_limit: float | None = None,
    block_size: int = 8,
) -> bool:
    """Apply the v1 RMSE, per-block, and optional per-sample Q100 bounds."""
    for name, value in (("RMSE slack", rmse_slack), ("block slack", block_slack)):
        if not np.isfinite(value) or value < 0.0:
            raise ValueError(f"{name} must be finite and non-negative")
    if sample_error_limit is not None and (
        not np.isfinite(sample_error_limit) or sample_error_limit < 0.0
    ):
        raise ValueError("sample error limit must be finite and non-negative when provided")

    metrics = quantization_error_metrics(reference, candidate, q100, block_size)
    if metrics.rmse > metrics.q100_rmse + rmse_slack:
        return False
    if np.any(metrics.block_max_abs_error > metrics.q100_block_max_abs_error + block_slack):
        return False
    if (
        sample_error_limit is not None
        and metrics.max_sample_error_increment > sample_error_limit
    ):
        return False
    return True
