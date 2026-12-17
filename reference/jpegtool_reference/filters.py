"""Separable, center-aligned 4:4:4 to 4:2:0 reference filters."""

import math

import numpy as np


FILTER_NAMES = (
    "box",
    "bilinear",
    "bicubic",
    "lanczos2",
    "lanczos3",
    "mitchell-netravali",
)
_SUPPORT = {
    "box": 0.5,
    "bilinear": 1.0,
    "bicubic": 2.0,
    "lanczos2": 2.0,
    "lanczos3": 3.0,
    "mitchell-netravali": 2.0,
}


def _canonical_filter(name: str) -> str:
    if not isinstance(name, str):
        raise ValueError("filter name must be a string")
    normalized = name.strip().lower().replace("–", "-").replace("—", "-")
    if normalized == "mitchell":
        normalized = "mitchell-netravali"
    if normalized not in _SUPPORT:
        raise ValueError(f"unsupported chroma filter: {name}")
    return normalized


def filter_value(name: str, scaled_distance):
    """Evaluate a normalized filter kernel at a distance scaled by 2x decimation.

    Bicubic is Keys cubic with a=-0.5. Mitchell is Mitchell–Netravali with
    B=C=1/3. Lanczos kernels use the normalized sinc product and strict support.
    """
    kernel = _canonical_filter(name)
    x = np.abs(np.asarray(scaled_distance, dtype=np.float64))
    result = np.zeros_like(x, dtype=np.float64)
    if kernel == "box":
        result[x < 0.5] = 1.0
    elif kernel == "bilinear":
        result = np.maximum(1.0 - x, 0.0)
    elif kernel == "bicubic":
        inner = x < 1.0
        outer = (x >= 1.0) & (x < 2.0)
        a = -0.5
        result[inner] = (a + 2.0) * x[inner] ** 3 - (a + 3.0) * x[inner] ** 2 + 1.0
        result[outer] = (
            a * x[outer] ** 3
            - 5.0 * a * x[outer] ** 2
            + 8.0 * a * x[outer]
            - 4.0 * a
        )
    elif kernel in ("lanczos2", "lanczos3"):
        support = _SUPPORT[kernel]
        inside = x < support
        result[inside] = np.sinc(x[inside]) * np.sinc(x[inside] / support)
    else:
        b = c = 1.0 / 3.0
        inner = x < 1.0
        outer = (x >= 1.0) & (x < 2.0)
        result[inner] = (
            (12.0 - 9.0 * b - 6.0 * c) * x[inner] ** 3
            + (-18.0 + 12.0 * b + 6.0 * c) * x[inner] ** 2
            + (6.0 - 2.0 * b)
        ) / 6.0
        result[outer] = (
            (-b - 6.0 * c) * x[outer] ** 3
            + (6.0 * b + 30.0 * c) * x[outer] ** 2
            + (-12.0 * b - 48.0 * c) * x[outer]
            + (8.0 * b + 24.0 * c)
        ) / 6.0
    if np.ndim(scaled_distance) == 0:
        return float(result)
    return result


def _extend_indices(indices: np.ndarray, length: int, edge: str) -> np.ndarray:
    if edge == "replicate":
        return np.clip(indices, 0, length - 1)
    if edge == "mirror":
        if length == 1:
            return np.zeros_like(indices)
        period = 2 * (length - 1)
        folded = np.mod(indices, period)
        return np.where(folded < length, folded, period - folded)
    raise ValueError("edge must be 'replicate' or 'mirror'")


def _downsample_axis(
    samples: np.ndarray,
    axis: int,
    kernel: str,
    edge: str,
    anti_ringing: bool,
) -> np.ndarray:
    source = np.moveaxis(samples, axis, -1)
    source_length = source.shape[-1]
    target_length = (source_length + 1) // 2
    support = _SUPPORT[kernel]
    output = np.empty((*source.shape[:-1], target_length), dtype=np.float64)

    for target in range(target_length):
        center = 2.0 * target + 0.5
        first = math.ceil(center - 2.0 * support)
        last = math.floor(center + 2.0 * support)
        raw_indices = np.arange(first, last + 1, dtype=np.int64)
        weights = np.asarray(filter_value(kernel, (raw_indices - center) / 2.0))
        active = weights != 0.0
        raw_indices = raw_indices[active]
        weights = weights[active]
        weight_sum = float(np.sum(weights, dtype=np.float64))
        if not math.isfinite(weight_sum) or abs(weight_sum) <= np.finfo(np.float64).tiny:
            raise ArithmeticError(f"{kernel} filter has zero weight sum at target {target}")
        weights /= weight_sum

        mapped_indices = _extend_indices(raw_indices, source_length, edge)
        neighborhood = source[..., mapped_indices]
        filtered = np.sum(neighborhood * weights, axis=-1, dtype=np.float64)
        if anti_ringing:
            filtered = np.clip(
                filtered,
                np.min(neighborhood, axis=-1),
                np.max(neighborhood, axis=-1),
            )
        output[..., target] = filtered
    return np.moveaxis(output, -1, axis)


def downsample_chroma(
    samples,
    filter_name: str = "lanczos3",
    edge: str = "replicate",
    anti_ringing: bool = False,
) -> np.ndarray:
    """Downsample a visible 2D plane to center-aligned half-size float64 samples.

    The output shape is `(ceil(height/2), ceil(width/2))`. Filtering is
    horizontal then vertical; samples remain unclipped and floating point.
    """
    kernel = _canonical_filter(filter_name)
    if edge not in ("replicate", "mirror"):
        raise ValueError("edge must be 'replicate' or 'mirror'")
    if not isinstance(anti_ringing, bool):
        raise ValueError("anti_ringing must be a boolean")
    source = np.asarray(samples, dtype=np.float64)
    if source.ndim != 2 or any(dimension == 0 for dimension in source.shape):
        raise ValueError("chroma samples must be a non-empty 2D plane")
    if not np.isfinite(source).all():
        raise ValueError("chroma samples must contain only finite values")
    horizontal = _downsample_axis(source, axis=1, kernel=kernel, edge=edge, anti_ringing=anti_ringing)
    return _downsample_axis(horizontal, axis=0, kernel=kernel, edge=edge, anti_ringing=anti_ringing)
