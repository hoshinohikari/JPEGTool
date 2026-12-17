"""Orthonormal DCT-II and IDCT for small reference planes and JPEG blocks."""

from functools import lru_cache
from typing import Iterable

import numpy as np


BLOCK_SIZE = 8


def _finite_array(values: Iterable[float] | np.ndarray, name: str) -> np.ndarray:
    array = np.asarray(values, dtype=np.float64)
    if array.ndim < 1 or any(dimension == 0 for dimension in array.shape):
        raise ValueError(f"{name} must have non-empty dimensions")
    if not np.isfinite(array).all():
        raise ValueError(f"{name} must contain only finite values")
    return array


@lru_cache(maxsize=None)
def dct_matrix(size: int = BLOCK_SIZE) -> np.ndarray:
    """Return D[k, n], the orthonormal DCT-II matrix for a positive size."""
    if not isinstance(size, (int, np.integer)) or size <= 0:
        raise ValueError("DCT matrix size must be a positive integer")

    frequency = np.arange(size, dtype=np.float64)[:, np.newaxis]
    sample = np.arange(size, dtype=np.float64)[np.newaxis, :]
    matrix = np.cos(np.pi * (sample + 0.5) * frequency / size)
    matrix *= np.sqrt(2.0 / size)
    matrix[0, :] = 1.0 / np.sqrt(size)
    matrix.setflags(write=False)
    return matrix


def dct2(samples: Iterable[float] | np.ndarray) -> np.ndarray:
    """Apply an orthonormal 2D DCT-II to a finite, non-empty sample block."""
    block = _finite_array(samples, "samples")
    if block.ndim != 2:
        raise ValueError("DCT input must be a 2D block")
    vertical = dct_matrix(block.shape[0])
    horizontal = dct_matrix(block.shape[1])
    return np.einsum("ui,ij,vj->uv", vertical, block, horizontal, optimize=True)


def idct2(coefficients: Iterable[float] | np.ndarray) -> np.ndarray:
    """Invert :func:`dct2` using the transpose of each orthonormal matrix."""
    block = _finite_array(coefficients, "coefficients")
    if block.ndim != 2:
        raise ValueError("IDCT input must be a 2D block")
    vertical = dct_matrix(block.shape[0])
    horizontal = dct_matrix(block.shape[1])
    return np.einsum("ui,uv,vj->ij", vertical, block, horizontal, optimize=True)


def samples_to_blocks(samples: Iterable[float] | np.ndarray) -> np.ndarray:
    """Pad a visible 2D plane on its bottom/right edges and split it into 8x8 blocks."""
    plane = _finite_array(samples, "samples")
    if plane.ndim != 2:
        raise ValueError("sample plane must be 2D")
    height, width = plane.shape
    padded_height = ((height + BLOCK_SIZE - 1) // BLOCK_SIZE) * BLOCK_SIZE
    padded_width = ((width + BLOCK_SIZE - 1) // BLOCK_SIZE) * BLOCK_SIZE
    padded = np.pad(
        plane,
        ((0, padded_height - height), (0, padded_width - width)),
        mode="edge",
    )
    return padded.reshape(
        padded_height // BLOCK_SIZE,
        BLOCK_SIZE,
        padded_width // BLOCK_SIZE,
        BLOCK_SIZE,
    ).transpose(0, 2, 1, 3)


def blocks_to_samples(blocks: Iterable[float] | np.ndarray, visible_shape: tuple[int, int]) -> np.ndarray:
    """Assemble 8x8 blocks in row-major order and crop to the visible plane shape."""
    block_array = _finite_array(blocks, "blocks")
    if block_array.ndim != 4 or block_array.shape[2:] != (BLOCK_SIZE, BLOCK_SIZE):
        raise ValueError("blocks must have shape (block_rows, block_columns, 8, 8)")
    if len(visible_shape) != 2:
        raise ValueError("visible shape must be (height, width)")
    height, width = visible_shape
    if not isinstance(height, (int, np.integer)) or not isinstance(width, (int, np.integer)):
        raise ValueError("visible dimensions must be integers")
    if height <= 0 or width <= 0:
        raise ValueError("visible dimensions must be positive")
    if height > block_array.shape[0] * BLOCK_SIZE or width > block_array.shape[1] * BLOCK_SIZE:
        raise ValueError("visible shape exceeds the supplied block grid")
    plane = block_array.transpose(0, 2, 1, 3).reshape(
        block_array.shape[0] * BLOCK_SIZE,
        block_array.shape[1] * BLOCK_SIZE,
    )
    return plane[:height, :width].copy()


def dct_plane(samples: Iterable[float] | np.ndarray) -> np.ndarray:
    """DCT a visible plane after edge-replicating its right and bottom block padding."""
    blocks = samples_to_blocks(samples)
    return np.einsum(
        "ui,...ij,vj->...uv",
        dct_matrix(BLOCK_SIZE),
        blocks,
        dct_matrix(BLOCK_SIZE),
        optimize=True,
    )


def idct_plane(coefficients: Iterable[float] | np.ndarray, visible_shape: tuple[int, int]) -> np.ndarray:
    """IDCT a block grid and return only the requested visible samples."""
    block_array = _finite_array(coefficients, "coefficients")
    if block_array.ndim != 4 or block_array.shape[2:] != (BLOCK_SIZE, BLOCK_SIZE):
        raise ValueError("coefficients must have shape (block_rows, block_columns, 8, 8)")
    blocks = np.einsum(
        "ui,...uv,vj->...ij",
        dct_matrix(BLOCK_SIZE),
        block_array,
        dct_matrix(BLOCK_SIZE),
        optimize=True,
    )
    return blocks_to_samples(blocks, visible_shape)
