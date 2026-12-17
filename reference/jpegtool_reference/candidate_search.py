"""Independent float64 oracle for chroma table candidates and error screening."""

from dataclasses import dataclass

import numpy as np

from .dct import idct_plane
from .metrics import QuantizationErrorMetrics, passes_quantization_limits, quantization_error_metrics
from .quantization import quantize


_STANDARD_CHROMA = np.asarray(
    [
        17, 18, 24, 47, 99, 99, 99, 99,
        18, 21, 26, 66, 99, 99, 99, 99,
        24, 26, 56, 99, 99, 99, 99, 99,
        47, 66, 99, 99, 99, 99, 99, 99,
        *([99] * 32),
    ],
    dtype=np.uint16,
).reshape(8, 8)

_SOURCE_SCALES = (0.125, 0.25, 0.5, 1.0)


@dataclass(frozen=True)
class CandidateOrigin:
    kind: str
    scale: float | None = None
    quality: int | None = None


@dataclass(frozen=True)
class CandidateAssessment:
    table: np.ndarray
    sources: tuple[CandidateOrigin, ...]
    metrics: QuantizationErrorMetrics
    qualifies: bool


@dataclass(frozen=True)
class ComponentCandidateSearch:
    candidates: tuple[CandidateAssessment, ...]
    initial_candidate_count: int
    refined_candidate_count: int


def scale_source_table(source_table, scale: float) -> np.ndarray:
    """Scale a natural-order source table, round half up, and clamp to [1,255]."""
    table = np.asarray(source_table, dtype=np.float64)
    if table.shape not in ((64,), (8, 8)) or not np.isfinite(table).all() or np.any(table <= 0):
        raise ValueError("source table must contain 64 finite positive natural-order entries")
    if not np.isfinite(scale) or scale <= 0.0:
        raise ValueError("scale must be finite and positive")
    return np.clip(np.floor(table * scale + 0.5), 1.0, 255.0).astype(np.uint16).reshape(8, 8)


def standard_chroma_table(quality: int) -> np.ndarray:
    """Return the IJG/libjpeg standard chroma table for quality 1..100."""
    if isinstance(quality, bool) or not isinstance(quality, (int, np.integer)) or not 1 <= quality <= 100:
        raise ValueError("quality must be an integer from 1 through 100")
    scale = 5000 // quality if quality < 50 else 200 - 2 * quality
    scaled = (_STANDARD_CHROMA.astype(np.uint32) * scale + 50) // 100
    return np.clip(scaled, 1, 255).astype(np.uint16)


def _validate_search_inputs(unquantized_blocks, visible_shape, source_table, sample_limit):
    blocks = np.asarray(unquantized_blocks, dtype=np.float64)
    if blocks.ndim != 4 or blocks.shape[2:] != (8, 8) or any(size == 0 for size in blocks.shape):
        raise ValueError("unquantized blocks must have shape (block_rows, block_columns, 8, 8)")
    if not np.isfinite(blocks).all():
        raise ValueError("unquantized blocks must be finite")
    if len(visible_shape) != 2 or any(isinstance(size, bool) or not isinstance(size, (int, np.integer)) or size <= 0 for size in visible_shape):
        raise ValueError("visible shape must contain two positive integers")
    height, width = visible_shape
    if height > blocks.shape[0] * 8 or width > blocks.shape[1] * 8:
        raise ValueError("visible shape exceeds the block grid")
    table = np.asarray(source_table, dtype=np.float64)
    if table.shape not in ((64,), (8, 8)) or not np.isfinite(table).all() or np.any(table <= 0):
        raise ValueError("source table must contain 64 finite positive entries")
    if sample_limit is None or not np.isfinite(sample_limit) or sample_limit < 0.0:
        raise ValueError("sample error increment limit must be explicitly finite and non-negative")
    return blocks, tuple(map(int, visible_shape)), table.reshape(8, 8)


def search_component_candidates(
    unquantized_blocks,
    visible_shape,
    source_table,
    *,
    rmse_slack: float,
    block_max_slack: float,
    sample_error_increment_limit: float,
) -> ComponentCandidateSearch:
    """Screen one component's seven coarse and up to five refined tables."""
    for label, value in (("RMSE slack", rmse_slack), ("block max slack", block_max_slack)):
        if not np.isfinite(value) or value < 0.0:
            raise ValueError(f"{label} must be finite and non-negative")
    blocks, visible_shape, source_table = _validate_search_inputs(
        unquantized_blocks, visible_shape, source_table, sample_error_increment_limit
    )
    reference = idct_plane(blocks, visible_shape)
    q100_blocks = quantize(blocks, np.ones((8, 8), dtype=np.float64))
    q100 = idct_plane(q100_blocks, visible_shape)
    candidates: list[dict] = []

    def insert(table, origin):
        value = np.asarray(table, dtype=np.uint16).reshape(8, 8).copy()
        for index, existing in enumerate(candidates):
            if np.array_equal(existing["table"], value):
                existing["sources"].append(origin)
                return index, False
        reconstructed = idct_plane(quantize(blocks, value) * value, visible_shape)
        metrics = quantization_error_metrics(reference, reconstructed, q100)
        qualifies = passes_quantization_limits(
            reference,
            reconstructed,
            q100,
            rmse_slack=rmse_slack,
            block_slack=block_max_slack,
            sample_error_limit=sample_error_increment_limit,
        )
        # Keep the independent reference's reported values and replace only the
        # per-block comparison with its equivalent scalar form.
        candidates.append(
            {
                "table": value,
                "sources": [origin],
                "metrics": metrics,
                "qualifies": qualifies,
            }
        )
        return len(candidates) - 1, True

    q100_table = np.ones((8, 8), dtype=np.uint16)
    insert(q100_table, CandidateOrigin("q100", quality=100))
    scale_points = []
    for scale in _SOURCE_SCALES:
        index, _ = insert(scale_source_table(source_table, scale), CandidateOrigin("source_scale", scale=scale))
        scale_points.append((scale, index))
    for quality in (99, 98):
        insert(standard_chroma_table(quality), CandidateOrigin("standard_quality", quality=quality))
    initial_count = len(candidates)

    intervals = [
        {
            "left_scale": scale_points[index - 1][0],
            "right_scale": scale_points[index][0],
            "left_candidate": scale_points[index - 1][1],
            "right_candidate": scale_points[index][1],
            "depth": 0,
        }
        for index in range(1, len(scale_points))
    ]
    refined_count = 0
    while refined_count < 5 and intervals:
        def priority(interval):
            mixed = candidates[interval["left_candidate"]]["qualifies"] != candidates[interval["right_candidate"]]["qualifies"]
            width = interval["right_scale"] - interval["left_scale"]
            return interval["depth"], not mixed, -width, interval["left_scale"]

        intervals.sort(key=priority)
        next_intervals = []
        for interval in intervals:
            if refined_count >= 5:
                next_intervals.append(interval)
                continue
            left_table = scale_source_table(source_table, interval["left_scale"])
            right_table = scale_source_table(source_table, interval["right_scale"])
            if np.array_equal(left_table, right_table):
                continue
            middle = (interval["left_scale"] + interval["right_scale"]) / 2.0
            if middle in (interval["left_scale"], interval["right_scale"]):
                continue
            middle_index, is_new = insert(
                scale_source_table(source_table, middle),
                CandidateOrigin("source_scale", scale=middle),
            )
            refined_count += int(is_new)
            next_intervals.extend(
                (
                    {
                        "left_scale": interval["left_scale"],
                        "right_scale": middle,
                        "left_candidate": interval["left_candidate"],
                        "right_candidate": middle_index,
                        "depth": interval["depth"] + 1,
                    },
                    {
                        "left_scale": middle,
                        "right_scale": interval["right_scale"],
                        "left_candidate": middle_index,
                        "right_candidate": interval["right_candidate"],
                        "depth": interval["depth"] + 1,
                    },
                )
            )
        intervals = next_intervals

    assessments = tuple(
        CandidateAssessment(
            table=item["table"],
            sources=tuple(item["sources"]),
            metrics=item["metrics"],
            qualifies=item["qualifies"],
        )
        for item in candidates
    )
    return ComponentCandidateSearch(assessments, initial_count, refined_count)
