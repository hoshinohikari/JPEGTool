"""Run the no-output JPEGTool filter experiment on synthetic and local JPEGs.

The JPEGTool process creates every candidate in memory. The harness writes only
temporary synthetic fixtures and a metrics-only report; it never copies or
exports source photo pixels.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
from pathlib import Path
import platform
import subprocess
import tempfile
import time


def _ppm_pattern(name: str, width: int, height: int) -> bytes:
    pixels = bytearray(width * height * 3)
    for y in range(height):
        for x in range(width):
            offset = (y * width + x) * 3
            if name == "saturated-edge":
                color = (255, 18, 30) if x < width // 2 else (20, 32, 255)
            elif name == "checkerboard":
                color = (255, 24, 220) if ((x // 2) + (y // 2)) % 2 else (8, 220, 32)
            elif name == "fine-lines":
                color = (250, 25, 25) if x % 8 < 2 else (20, 30, 245)
            elif name == "color-blocks":
                color = ((255, 32, 24) if (x // 16 + y // 16) % 3 == 0 else
                         (24, 220, 250) if (x // 16 + y // 16) % 3 == 1 else
                         (210, 32, 235))
            else:
                raise ValueError(f"unknown synthetic pattern: {name}")
            pixels[offset : offset + 3] = bytes(color)
    return f"P6\n{width} {height}\n255\n".encode("ascii") + pixels


def _synthetic_jpegs(cjpeg: Path, directory: Path) -> list[tuple[str, Path]]:
    results = []
    patterns = ("saturated-edge", "checkerboard", "fine-lines", "color-blocks")
    for index, pattern in enumerate(patterns, 1):
        ppm = directory / f"synthetic-{index:02d}.ppm"
        jpeg = directory / f"synthetic-{index:02d}.jpg"
        ppm.write_bytes(_ppm_pattern(pattern, 192, 128))
        encoded = subprocess.run(
            [str(cjpeg), "-quality", "100", "-sample", "1x1,1x1,1x1",
             "-outfile", str(jpeg), str(ppm)],
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
        )
        if encoded.returncode != 0:
            raise RuntimeError(f"cjpeg failed for synthetic sample {index}: {encoded.stderr}")
        results.append((f"synthetic-{index:02d}", jpeg))
    return results


def _read_jpeg_sampling(path: Path) -> tuple[tuple[int, int, tuple[int, ...]] | None, bool]:
    """Read SOF geometry/sampling and detect MPF from JPEG marker headers only."""
    frame = None
    has_mpf = False
    try:
        with path.open("rb") as stream:
            if stream.read(2) != b"\xff\xd8":
                return None, False
            while True:
                prefix = stream.read(1)
                if not prefix:
                    break
                if prefix != b"\xff":
                    continue
                marker_byte = stream.read(1)
                while marker_byte == b"\xff":
                    marker_byte = stream.read(1)
                if not marker_byte:
                    break
                marker = marker_byte[0]
                if marker in {0xD8, 0xD9, 0x01} or 0xD0 <= marker <= 0xD7:
                    continue
                length_bytes = stream.read(2)
                if len(length_bytes) != 2:
                    break
                segment_length = int.from_bytes(length_bytes, "big")
                if segment_length < 2:
                    break
                payload = stream.read(segment_length - 2)
                if len(payload) != segment_length - 2:
                    break
                if marker == 0xE2 and payload.startswith(b"MPF\0"):
                    has_mpf = True
                if marker == 0xDA:
                    break
                if marker in {
                    0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
                    0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF,
                } and len(payload) >= 6:
                    component_count = payload[5]
                    factors = []
                    offset = 6
                    for _ in range(component_count):
                        if offset + 3 > len(payload):
                            factors = []
                            break
                        factors.append(payload[offset + 1])
                        offset += 3
                    if factors:
                        height = int.from_bytes(payload[1:3], "big")
                        width = int.from_bytes(payload[3:5], "big")
                        frame = (width, height, tuple(factors))
    except OSError:
        return None, has_mpf
    return frame, has_mpf


class _ProcessMemoryCountersEx(ctypes.Structure):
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
        ("PrivateUsage", ctypes.c_size_t),
    ]


def _peak_working_set_sampler(process: subprocess.Popen) -> tuple[callable, callable]:
    """Return a sampling callback and cleanup callback for a child process."""
    if os.name != "nt":
        return (lambda: None, lambda: None)
    try:
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        psapi = ctypes.WinDLL("psapi", use_last_error=True)
        kernel32.OpenProcess.argtypes = [ctypes.c_ulong, ctypes.c_bool, ctypes.c_ulong]
        kernel32.OpenProcess.restype = ctypes.c_void_p
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        kernel32.GetCurrentProcess.restype = ctypes.c_void_p
        psapi.GetProcessMemoryInfo.argtypes = [
            ctypes.c_void_p,
            ctypes.POINTER(_ProcessMemoryCountersEx),
            ctypes.c_ulong,
        ]
        psapi.GetProcessMemoryInfo.restype = ctypes.c_bool
        handle = kernel32.OpenProcess(0x0400 | 0x0010, False, process.pid)
        if not handle:
            return (lambda: None, lambda: None)

        peak = [0]

        def sample() -> None:
            counters = _ProcessMemoryCountersEx()
            counters.cb = ctypes.sizeof(counters)
            if psapi.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
                peak[0] = max(peak[0], int(counters.PeakWorkingSetSize))

        def finish() -> int | None:
            sample()
            kernel32.CloseHandle(handle)
            return peak[0] or None

        return sample, finish
    except (AttributeError, OSError):
        return (lambda: None, lambda: None)


def _run_experiment(binary: Path, label: str, image: Path,
                    timeout_seconds: float) -> dict:
    started = time.perf_counter()
    process = subprocess.Popen(
        [str(binary), str(image), "--filter-experiment", "--json"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
    )
    sample_memory, finish_memory = _peak_working_set_sampler(process)
    while True:
        sample_memory()
        try:
            stdout, stderr = process.communicate(timeout=0.1)
            break
        except subprocess.TimeoutExpired:
            if time.perf_counter() - started > timeout_seconds:
                process.kill()
                stdout, stderr = process.communicate()
                peak_working_set = finish_memory()
                return {
                    "label": label,
                    "status": "error",
                    "elapsed_ms": (time.perf_counter() - started) * 1000.0,
                    "peak_working_set_bytes": peak_working_set,
                    "error": "filter experiment timed out",
                }
    peak_working_set = finish_memory()
    elapsed_ms = (time.perf_counter() - started) * 1000.0
    try:
        report = json.loads(stdout)
    except json.JSONDecodeError:
        return {
            "label": label,
            "status": "error",
            "elapsed_ms": elapsed_ms,
            "peak_working_set_bytes": peak_working_set,
            "error": "JPEGTool did not return a JSON filter report",
            "stderr": stderr[-1000:],
        }
    if process.returncode != 0:
        message = report.get("message", stderr[-1000:])
        return {
            "label": label,
            "status": "skipped" if any(
                marker in message
                for marker in ("4:4:4", "Multi-picture JPEG containers")
            ) else "error",
            "elapsed_ms": elapsed_ms,
            "peak_working_set_bytes": peak_working_set,
            "error": message,
        }
    return {
        "label": label,
        "status": report["status"],
        "elapsed_ms": elapsed_ms,
        "peak_working_set_bytes": peak_working_set,
        "input_size": report["input_size"],
        "input_bytes": report["input_bytes"],
        "estimated_source_memory_bytes": report["estimated_source_memory_bytes"],
        "cases": report["cases"],
        "warnings": report["warnings"],
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", required=True, type=Path,
                        help="JPEGTool executable with --filter-experiment support")
    parser.add_argument("--cjpeg", required=True, type=Path,
                        help="libjpeg-turbo cjpeg executable for synthetic inputs")
    parser.add_argument("--sample-dir", type=Path,
                        help="Optional read-only directory of real JPEG samples")
    parser.add_argument("--sample-limit", type=int,
                        help="Optional maximum valid local photos, chosen by smallest file size")
    parser.add_argument("--build-label", default="unreported",
                        help="Short build/config label, such as VS18 Debug")
    parser.add_argument("--timeout-seconds", type=float, default=300.0)
    parser.add_argument("--report", type=Path,
                        help="Optional metrics-only JSON output path")
    args = parser.parse_args()

    if not args.binary.is_file():
        parser.error(f"JPEGTool binary not found: {args.binary}")
    if not args.cjpeg.is_file():
        parser.error(f"cjpeg binary not found: {args.cjpeg}")
    if args.sample_dir is not None and not args.sample_dir.is_dir():
        parser.error(f"sample directory not found: {args.sample_dir}")
    if args.sample_limit is not None and args.sample_limit < 1:
        parser.error("--sample-limit must be a positive integer")

    samples = []
    local_skipped = []
    local_not_run = 0
    local_file_count = 0
    with tempfile.TemporaryDirectory(prefix="jpegtool-filter-experiment-") as temp:
        samples.extend(_synthetic_jpegs(args.cjpeg, Path(temp)))
        if args.sample_dir is not None:
            local_paths = sorted(
                path for path in args.sample_dir.iterdir()
                if path.is_file() and path.suffix.lower() in {".jpg", ".jpeg"}
            )
            local_file_count = len(local_paths)
            eligible = []
            for path in local_paths:
                frame, has_mpf = _read_jpeg_sampling(path)
                if has_mpf:
                    local_skipped.append(
                        (path, "multi-picture JPEG container is unsupported")
                    )
                elif frame is None or frame[2] != (0x11, 0x11, 0x11):
                    local_skipped.append(
                        (path, "only three-component 4:4:4 JPEGs are supported")
                    )
                else:
                    eligible.append(path)
            eligible.sort(key=lambda path: path.stat().st_size)
            if args.sample_limit is not None:
                local_not_run = max(0, len(eligible) - args.sample_limit)
                eligible = eligible[: args.sample_limit]
            samples.extend((f"local-{index:02d}", path)
                           for index, path in enumerate(eligible, 1))

        results = [
            _run_experiment(args.binary, label, image, args.timeout_seconds)
            for label, image in samples
        ]
        results.extend(
            {
                "label": f"local-skipped-{index:02d}",
                "status": "skipped",
                "error": reason,
            }
            for index, (_, reason) in enumerate(local_skipped, 1)
        )
        results.extend(
            {
                "label": f"local-not-run-{index:02d}",
                "status": "not_run",
                "error": "eligible 4:4:4 sample excluded by --sample-limit",
            }
            for index in range(1, local_not_run + 1)
        )

    summary = {
        "tool": "JPEGTool filter experiment",
        "build_label": args.build_label,
        "python_version": platform.python_version(),
        "platform": platform.platform(),
        "cpu": platform.processor(),
        "logical_cpu_count": os.cpu_count(),
        "sample_dir_used": args.sample_dir is not None,
        "sample_file_count": local_file_count,
        "local_files_analyzed": sum(
            1 for item in results
            if item["label"].startswith("local-")
            and item["label"].split("-", 1)[1].isdigit()
            and item["status"] == "success"
        ),
        "local_files_skipped": len(local_skipped),
        "local_files_not_run": local_not_run,
        "memory_measurement": (
            "Windows PeakWorkingSetSize sampled from child process; null means unavailable"
            if os.name == "nt"
            else "unavailable on this platform"
        ),
        "temporary_synthetic_images_removed_after_run": True,
        "private_pixel_content_persisted": False,
        "results": results,
    }
    serialized = json.dumps(summary, indent=2, ensure_ascii=False)
    if args.report is not None:
        args.report.write_text(serialized + "\n", encoding="utf-8")
    print(serialized)
    return 0 if all(item["status"] in {"success", "skipped", "not_run"} for item in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
