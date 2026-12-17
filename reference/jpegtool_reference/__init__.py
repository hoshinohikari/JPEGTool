"""Independent float64 calculations for JPEGTool development and validation."""

from .dct import (
    BLOCK_SIZE,
    blocks_to_samples,
    dct2,
    dct_matrix,
    dct_plane,
    idct2,
    idct_plane,
    samples_to_blocks,
)
from .filters import FILTER_NAMES, downsample_chroma, filter_value
from .metrics import (
    QuantizationErrorMetrics,
    block_max_absolute_error,
    max_absolute_error,
    passes_quantization_limits,
    quantization_error_metrics,
    rmse,
    sample_error_increment,
)
from .orientation import orient_plane, transform_coefficients, transform_quant_table
from .quantization import dequantize, quantize, round_half_away_from_zero

__all__ = [
    "BLOCK_SIZE",
    "FILTER_NAMES",
    "QuantizationErrorMetrics",
    "block_max_absolute_error",
    "blocks_to_samples",
    "dequantize",
    "dct2",
    "dct_matrix",
    "dct_plane",
    "downsample_chroma",
    "filter_value",
    "idct2",
    "idct_plane",
    "max_absolute_error",
    "orient_plane",
    "passes_quantization_limits",
    "quantization_error_metrics",
    "quantize",
    "rmse",
    "round_half_away_from_zero",
    "sample_error_increment",
    "samples_to_blocks",
    "transform_coefficients",
    "transform_quant_table",
]
