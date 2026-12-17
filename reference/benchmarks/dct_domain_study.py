"""Reproducible error, timing, and optional Windows peak-working-set study."""

from __future__ import annotations

import argparse
import ctypes
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys
import time

import numpy as np


REFERENCE_ROOT = Path(__file__).parents[1]
sys.path.insert(0, str(REFERENCE_ROOT))

from jpegtool_reference.dct import dct_plane, idct_plane  # noqa: E402
from jpegtool_reference.dct_domain import downsample_dct_domain  # noqa: E402
from jpegtool_reference.filters import downsample_chroma  # noqa: E402


def _spatial(coefficients, visible_shape, filter_name, edge):
    samples = idct_plane(coefficients, visible_shape)
    filtered = downsample_chroma(samples, filter_name=filter_name, edge=edge)
    return dct_plane(filtered)


def _run_route(route, coefficients, visible_shape, filter_name, edge):
    if route == "spatial":
        return _spatial(coefficients, visible_shape, filter_name, edge)
    return downsample_dct_domain(coefficients, visible_shape, filter_name, edge)


def _max_error_coverage() -> dict[str, float]:
    maximum = {
        "box_basis": 0.0,
        "lanczos3_basis": 0.0,
        "random_edges": 0.0,
        "impulses": 0.0,
    }
    for filter_name in ("box", "lanczos3"):
        for block_y in range(2):
            for block_x in range(2):
                for frequency_y in range(8):
                    for frequency_x in range(8):
                        source = np.zeros((2, 2, 8, 8), dtype=np.float64)
                        source[block_y, block_x, frequency_y, frequency_x] = 1.0
                        expected = _spatial(source, (16, 16), filter_name, "replicate")
                        actual = downsample_dct_domain(source, (16, 16), filter_name)
                        key = f"{filter_name}_basis"
                        maximum[key] = max(
                            maximum[key], float(np.max(np.abs(actual - expected)))
                        )

    generator = np.random.default_rng(0xD_C7)
    for visible_shape in ((1, 1), (7, 9), (8, 8), (9, 17), (15, 16), (17, 33), (64, 80)):
        height, width = visible_shape
        source = generator.normal(size=(((height + 7) // 8), ((width + 7) // 8), 8, 8))
        for filter_name in ("box", "lanczos3"):
            for edge in ("replicate", "mirror"):
                expected = _spatial(source, visible_shape, filter_name, edge)
                actual = downsample_dct_domain(source, visible_shape, filter_name, edge)
                maximum["random_edges"] = max(
                    maximum["random_edges"], float(np.max(np.abs(actual - expected)))
                )

    for row, column in ((0, 0), (7, 8), (8, 7), (15, 16), (16, 32)):
        samples = np.zeros((17, 33), dtype=np.float64)
        samples[row, column] = 1.0
        source = dct_plane(samples)
        for filter_name in ("box", "lanczos3"):
            expected = _spatial(source, samples.shape, filter_name, "replicate")
            actual = downsample_dct_domain(source, samples.shape, filter_name)
            maximum["impulses"] = max(
                maximum["impulses"], float(np.max(np.abs(actual - expected)))
            )
    return maximum


class _ProcessMemoryCounters(ctypes.Structure):
    _fields_ = [
        ("cb", ctypes.c_ulong),
        ("PageFaultCount", ctypes.c_ulong),
        ("PeakWorkingSetSize", ctypes.c_size_t),
        ("WorkingSetSize", ctypes.c_size_t),
        ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPagedPoolUsage", ctypes.c_size_t),
        ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
        ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
        ("PagefileUsage", ctypes.c_size_t),
        ("PeakPagefileUsage", ctypes.c_size_t),
    ]


def _windows_memory_counters() -> _ProcessMemoryCounters:
    if os.name != "nt":
        raise OSError("peak working-set measurement is available only on Windows")
    kernel32 = ctypes.windll.kernel32
    psapi = ctypes.windll.psapi
    kernel32.GetCurrentProcess.restype = ctypes.c_void_p
    process = kernel32.GetCurrentProcess()
    counters = _ProcessMemoryCounters()
    counters.cb = ctypes.sizeof(counters)
    get_process_memory_info = psapi.GetProcessMemoryInfo
    get_process_memory_info.argtypes = (
        ctypes.c_void_p,
        ctypes.POINTER(_ProcessMemoryCounters),
        ctypes.c_ulong,
    )
    get_process_memory_info.restype = ctypes.c_int
    ok = get_process_memory_info(process, ctypes.byref(counters), counters.cb)
    if not ok:
        raise ctypes.WinError()
    return counters


def _memory_child(route: str, size: int, filter_name: str) -> dict[str, float | int | str]:
    generator = np.random.default_rng(0xD_C7)
    blocks = size // 8
    coefficients = generator.normal(scale=20.0, size=(blocks, blocks, 8, 8))
    baseline = _windows_memory_counters()
    result = _run_route(route, coefficients, (size, size), filter_name, "replicate")
    after = _windows_memory_counters()
    baseline_peak = max(baseline.PeakWorkingSetSize, baseline.WorkingSetSize)
    incremental_peak = max(0, after.PeakWorkingSetSize - baseline_peak)
    return {
        "route": route,
        "filter": filter_name,
        "source_size": size,
        "incremental_peak_working_set_bytes": int(incremental_peak),
        "process_peak_working_set_bytes": int(after.PeakWorkingSetSize),
        "output_blocks": int(result.shape[0] * result.shape[1]),
    }


def _measure_peak_working_set(route: str, size: int, filter_name: str, runs: int = 5):
    command = [
        sys.executable,
        str(Path(__file__).resolve()),
        "--memory-child",
        route,
        str(size),
        filter_name,
    ]
    samples = []
    for _ in range(runs):
        completed = subprocess.run(
            command,
            check=True,
            capture_output=True,
            text=True,
        )
        samples.append(json.loads(completed.stdout))
    incremental = [sample["incremental_peak_working_set_bytes"] for sample in samples]
    process_peaks = [sample["process_peak_working_set_bytes"] for sample in samples]
    return {
        "runs": runs,
        "incremental_peak_working_set_median_bytes": int(statistics.median(incremental)),
        "incremental_peak_working_set_range_bytes": [min(incremental), max(incremental)],
        "process_peak_working_set_median_bytes": int(statistics.median(process_peaks)),
    }


def _timing(route, coefficients, visible_shape, filter_name, edge, repeats=7):
    for _ in range(2):
        _run_route(route, coefficients, visible_shape, filter_name, edge)
    elapsed = []
    for _ in range(repeats):
        start = time.perf_counter()
        _run_route(route, coefficients, visible_shape, filter_name, edge)
        elapsed.append(time.perf_counter() - start)
    return {
        "repeats": repeats,
        "median_seconds": statistics.median(elapsed),
        "min_seconds": min(elapsed),
        "max_seconds": max(elapsed),
    }


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--size", type=int, default=512)
    parser.add_argument("--filter", choices=("box", "lanczos3"), default="lanczos3")
    parser.add_argument("--memory-runs", type=int, default=5)
    parser.add_argument("--memory-child", nargs=3, metavar=("ROUTE", "SIZE", "FILTER"))
    args = parser.parse_args()

    if args.memory_child:
        route, size, filter_name = args.memory_child
        print(json.dumps(_memory_child(route, int(size), filter_name)))
        return

    error = _max_error_coverage()
    generator = np.random.default_rng(0xD_C7)
    block_count = args.size // 8
    coefficients = generator.normal(scale=20.0, size=(block_count, block_count, 8, 8))
    summary = {
        "python": sys.version.split()[0],
        "numpy": np.__version__,
        "source_shape": [args.size, args.size],
        "source_dequantized_coefficients": "seeded normal, mean=0, sigma=20",
        "filter": args.filter,
        "edge": "replicate",
        "max_abs_coefficient_error": error,
        "timing": {
            route: _timing(
                route, coefficients, (args.size, args.size), args.filter, "replicate"
            )
            for route in ("spatial", "dct-domain")
        },
    }
    if os.name == "nt":
        summary["peak_working_set"] = {
            route: _measure_peak_working_set(
                route, args.size, args.filter, runs=args.memory_runs
            )
            for route in ("spatial", "dct-domain")
        }
    print(json.dumps(summary, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
