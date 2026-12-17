"""Generate deterministic P6 fixtures for the JPEGTool task 16 benchmark."""

from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np


def write_ppm(path: Path, width: int, height: int) -> None:
    x = np.arange(width, dtype=np.uint32)
    red = np.empty(width, dtype=np.uint8)
    green = np.empty(width, dtype=np.uint8)
    blue = np.empty(width, dtype=np.uint8)
    with path.open("wb") as stream:
        stream.write(f"P6\n{width} {height}\n255\n".encode("ascii"))
        row = np.empty((width, 3), dtype=np.uint8)
        for y in range(height):
            yy = np.uint32(y)
            red[:] = (x * 13 + yy * 7 + ((x ^ yy) * 3)) & 255
            green[:] = (x // 7 + yy * 17 + ((x * yy) & 255)) & 255
            blue[:] = ((x * 5) ^ (yy * 11) ^ ((x // 13) * 9)) & 255
            row[:, 0] = red
            row[:, 1] = green
            row[:, 2] = blue
            stream.write(row.tobytes())


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("width", type=int)
    parser.add_argument("height", type=int)
    args = parser.parse_args()
    if args.width <= 0 or args.height <= 0:
        parser.error("width and height must be positive")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    write_ppm(args.output, args.width, args.height)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
