"""Exhaustively count eligible ticket15 candidate pairs outside the product budget.

All generated JPEGs, PPMs, and review crops are written under ignored ``out/``.
Real local JPEGs are read directly; only a small RGB crop is decoded to a
temporary PPM and re-encoded as a metadata-free 4:4:4 experiment fixture.
"""

from __future__ import annotations

import argparse
import datetime as dt
import json
import platform
import struct
import subprocess
import sys
import zlib
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
DEFAULT_REAL_SAMPLE_ROOT = Path(
    r"E:\Code\cpp\cmake\JPEGTool\tests\samples\local"
)
SOF_MARKERS = {
    0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
    0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF,
}


def run(command: list[str | Path], *, capture: bool = True) -> subprocess.CompletedProcess:
    result = subprocess.run(
        [str(part) for part in command],
        check=False,
        capture_output=capture,
        text=capture,
        encoding="utf-8" if capture else None,
    )
    if result.returncode != 0:
        details = result.stderr if capture else ""
        raise RuntimeError(f"Command failed ({result.returncode}): {command}\n{details}")
    return result


def jpeg_header(path: Path) -> dict | None:
    """Read JPEG SOF geometry/sampling and MPF status without decoding pixels."""
    frame = None
    has_mpf = False
    try:
        with path.open("rb") as stream:
            if stream.read(2) != b"\xff\xd8":
                return None
            while True:
                prefix = stream.read(1)
                while prefix and prefix != b"\xff":
                    prefix = stream.read(1)
                if not prefix:
                    break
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
                length = int.from_bytes(length_bytes, "big")
                if length < 2:
                    break
                payload = stream.read(length - 2)
                if len(payload) != length - 2:
                    break
                if marker == 0xE2 and payload.startswith(b"MPF\0"):
                    has_mpf = True
                if marker in SOF_MARKERS and len(payload) >= 6:
                    count = payload[5]
                    factors = []
                    offset = 6
                    for _ in range(count):
                        if offset + 3 > len(payload):
                            factors = []
                            break
                        factors.append(payload[offset + 1])
                        offset += 3
                    if factors:
                        frame = {
                            "width": int.from_bytes(payload[3:5], "big"),
                            "height": int.from_bytes(payload[1:3], "big"),
                            "components": count,
                            "sampling_factors": factors,
                        }
                if marker == 0xDA:
                    break
    except OSError:
        return None
    if frame is not None:
        frame["has_mpf"] = has_mpf
    return frame


def is_eligible_real_444(info: dict | None, crop_size: int) -> bool:
    return bool(
        info
        and info["components"] == 3
        and info["sampling_factors"] == [0x11, 0x11, 0x11]
        and not info["has_mpf"]
        and info["width"] >= crop_size
        and info["height"] >= crop_size
    )


def synthetic_pixels(pattern: str, width: int, height: int) -> bytes:
    pixels = bytearray(width * height * 3)
    offset = 0
    palettes = {
        "checkerboard": ((244, 32, 24), (18, 58, 244),
                         (24, 220, 48), (245, 218, 22)),
        "fine-lines": ((250, 24, 132), (20, 180, 240)),
        "color-blocks": ((240, 28, 34), (20, 45, 230),
                         (30, 210, 55), (245, 216, 20)),
    }
    for y in range(height):
        for x in range(width):
            if pattern == "neutral-gradient":
                value = (17 * x + 29 * y + (x * y) % 37) % 256
                color = (value, value, value)
            elif pattern == "saturated-edge":
                color = (255, 18, 30) if x < width // 2 else (20, 32, 255)
            elif pattern == "checkerboard":
                color = palettes[pattern][((x // 8) + (y // 8)) % 4]
            elif pattern == "fine-lines":
                color = palettes[pattern][(x // 2 + y // 3) % 2]
            elif pattern == "color-blocks":
                color = palettes[pattern][(x >= width // 2) +
                                           2 * (y >= height // 2)]
            else:
                raise ValueError(f"Unknown synthetic pattern: {pattern}")
            pixels[offset:offset + 3] = bytes(color)
            offset += 3
    return bytes(pixels)


def write_ppm(path: Path, width: int, height: int, pixels: bytes) -> None:
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    path.write_bytes(header + pixels)


def read_ppm(path: Path) -> tuple[int, int, bytes]:
    data = path.read_bytes()
    offset = 0

    def token() -> bytes:
        nonlocal offset
        while offset < len(data):
            if data[offset] in b" \t\r\n":
                offset += 1
                continue
            if data[offset] == ord("#"):
                while offset < len(data) and data[offset] not in b"\r\n":
                    offset += 1
                continue
            break
        start = offset
        while offset < len(data) and data[offset] not in b" \t\r\n#":
            offset += 1
        return data[start:offset]

    if token() != b"P6":
        raise ValueError(f"Expected binary RGB PPM: {path}")
    width = int(token())
    height = int(token())
    if token() != b"255":
        raise ValueError(f"Expected 8-bit PPM samples: {path}")
    if data[offset:offset + 2] == b"\r\n":
        offset += 2
    elif offset < len(data) and data[offset] in b" \t\r\n":
        offset += 1
    else:
        raise ValueError(f"Missing PPM payload separator: {path}")
    pixels = data[offset:]
    if len(pixels) != width * height * 3:
        raise ValueError(f"Unexpected PPM payload length: {path}")
    return width, height, pixels


def png_chunk(kind: bytes, payload: bytes) -> bytes:
    return (struct.pack(">I", len(payload)) + kind + payload +
            struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def write_ppm_crop_png(ppm: Path, png: Path, x: int, y: int,
                       width: int, height: int) -> None:
    source_width, source_height, pixels = read_ppm(ppm)
    if x < 0 or y < 0 or x + width > source_width or y + height > source_height:
        raise ValueError(f"Crop is outside the PPM image: {ppm}")
    row_bytes = width * 3
    raw = bytearray()
    for row in range(y, y + height):
        raw.append(0)
        start = (row * source_width + x) * 3
        raw.extend(pixels[start:start + row_bytes])
    ihdr = struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)
    png.write_bytes(b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", ihdr) +
                    png_chunk(b"IDAT", zlib.compress(bytes(raw), 9)) +
                    png_chunk(b"IEND", b""))


def encode_444(cjpeg: Path, ppm: Path, jpeg: Path) -> None:
    run([cjpeg, "-quality", "90", "-sample", "1x1,1x1,1x1",
         "-outfile", jpeg, ppm])


def encode_rgb_q100_420(cjpeg: Path, ppm: Path, jpeg: Path) -> None:
    run([cjpeg, "-quality", "100", "-sample", "2x2,1x1,1x1",
         "-outfile", jpeg, ppm])


def create_synthetic_fixture(label: str, cjpeg: Path, fixture_dir: Path,
                             width: int = 256, height: int = 192) -> dict:
    ppm = fixture_dir / f"{label}.ppm"
    source_444 = fixture_dir / f"{label}-input-444.jpg"
    control = fixture_dir / f"{label}-rgb-q100-420-control.jpg"
    write_ppm(ppm, width, height, synthetic_pixels(label, width, height))
    encode_444(cjpeg, ppm, source_444)
    encode_rgb_q100_420(cjpeg, ppm, control)
    return {"label": label, "kind": "synthetic", "ppm": ppm,
            "source_444": source_444, "control": control,
            "width": width, "height": height,
            "source_dimensions": {"width": width, "height": height}}


def decode_local_crop(djpeg: Path, cjpeg: Path, source: Path,
                      source_info: dict, fixture_dir: Path, jpegtool: Path,
                      crop_size: int) -> dict:
    crop_x = ((source_info["width"] - crop_size) // 2) // 8 * 8
    crop_y = ((source_info["height"] - crop_size) // 2) // 8 * 8
    ppm = fixture_dir / "local-444-crop.ppm"
    source_444 = fixture_dir / "local-crop-input-444.jpg"
    control = fixture_dir / "local-crop-rgb-q100-420-control.jpg"
    run([djpeg, "-rgb", "-crop",
         f"{crop_size}x{crop_size}+{crop_x}+{crop_y}",
         "-outfile", ppm, source])
    actual_width, actual_height, _ = read_ppm(ppm)
    if actual_width != crop_size or actual_height != crop_size:
        raise RuntimeError("djpeg did not return the requested 4:4:4 sample crop")
    encode_444(cjpeg, ppm, source_444)
    encode_rgb_q100_420(cjpeg, ppm, control)
    info_result = subprocess.run(
        [str(jpegtool), str(source), "--info", "--json"],
        check=False,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    try:
        info_report = json.loads(info_result.stdout)
        source_info_status = (
            "supported" if info_result.returncode == 0
            else f"unsupported: {info_report.get('message', 'reader rejected metadata')}"
        )
    except json.JSONDecodeError:
        source_info_status = "unsupported: invalid JSON response"
    return {"label": "real-local-444-01", "kind": "real_local_crop",
            "ppm": ppm, "source_444": source_444, "control": control,
            "width": crop_size, "height": crop_size,
            "source_dimensions": {"width": source_info["width"],
                                 "height": source_info["height"]},
            "source_info_status": source_info_status,
            "crop_origin": {"x": crop_x, "y": crop_y}}


def jpeg_y_difference(jpegtool: Path, source: Path, other: Path) -> int:
    result = run([jpegtool, source, "--compare", other, "--json"])
    report = json.loads(result.stdout)
    if report.get("mode") != "compare":
        raise RuntimeError(f"Unexpected compare result: {report}")
    value = report["components"][0]["differing_coefficient_count"]
    if value is None:
        raise RuntimeError(f"Y coefficients were not comparable: {report}")
    return int(value)


def create_full_image_rgb_q100_control(djpeg: Path, cjpeg: Path,
                                       jpegtran: Path, jpegtool: Path,
                                       source: Path, source_info: dict,
                                       fixture_dir: Path) -> dict:
    """Stream a complete local JPEG through RGB PPM and back to Q100 4:2:0."""
    output_dir = fixture_dir / "full-image-control"
    output_dir.mkdir(parents=True, exist_ok=True)
    control = output_dir / "full-image-rgb-q100-420.jpg"
    coefficient_source = output_dir / "full-image-source-coefficients.jpg"

    decoder = subprocess.Popen(
        [str(djpeg), "-rgb", str(source)],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    assert decoder.stdout is not None
    encoder = subprocess.Popen(
        [str(cjpeg), "-quality", "100", "-sample", "2x2,1x1,1x1",
         "-outfile", str(control)],
        stdin=decoder.stdout,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
    )
    decoder.stdout.close()
    encoder_stderr = encoder.communicate()[1]
    decoder.wait()
    if decoder.returncode != 0:
        raise RuntimeError(f"Full-image RGB decode failed ({decoder.returncode}).")
    if encoder.returncode != 0:
        raise RuntimeError(
            "Full-image Q100 encode failed: " + encoder_stderr.decode(
                "utf-8", errors="replace"))

    run([jpegtran, "-copy", "none", "-outfile", coefficient_source, source])
    y_differences = jpeg_y_difference(jpegtool, coefficient_source, control)
    return {
        "width": source_info["width"],
        "height": source_info["height"],
        "control_bytes": control.stat().st_size,
        "source_y_differing_coefficients": y_differences,
        "selection_independent": True,
    }


def make_review_crops(djpeg: Path, fixture: dict, harness_dir: Path,
                      review_dir: Path) -> list[str]:
    width = fixture["width"]
    height = fixture["height"]
    crop_width = min(192, width)
    crop_height = min(128 if fixture["kind"] == "synthetic" else 192,
                      height)
    crop_width -= crop_width % 16
    crop_height -= crop_height % 16
    crop_x = ((width - crop_width) // 2) // 16 * 16
    crop_y = ((height - crop_height) // 2) // 16 * 16
    crop_info = {"x": crop_x, "y": crop_y,
                 "width": crop_width, "height": crop_height}
    review_dir.mkdir(parents=True, exist_ok=True)
    written: list[str] = []

    source_png = review_dir / "source-rgb.png"
    write_ppm_crop_png(fixture["ppm"], source_png, crop_x, crop_y,
                       crop_width, crop_height)
    written.append(str(source_png.resolve().relative_to(ROOT.resolve())))

    images = {
        "q100-coefficient-420": harness_dir / "q100-420.jpg",
        "bounded-winner-420": harness_dir / "bounded-winner-420.jpg",
        "exhaustive-winner-420": harness_dir / "exhaustive-winner-420.jpg",
        "rgb-q100-control": fixture["control"],
    }
    crop_text = f"{crop_width}x{crop_height}+{crop_x}+{crop_y}"
    for label, jpeg in images.items():
        png = review_dir / f"{label}.png"
        run([djpeg, "-rgb", "-png", "-crop", crop_text,
             "-outfile", png, jpeg])
        written.append(str(png.resolve().relative_to(ROOT.resolve())))
    fixture["review_crop"] = crop_info
    return written


def process_fixture(fixture: dict, harness: Path, jpegtool: Path,
                    cjpeg: Path, djpeg: Path, run_dir: Path) -> dict:
    label = fixture["label"]
    harness_dir = run_dir / "products" / label
    counted = run([harness, fixture["source_444"], harness_dir])
    result = json.loads(counted.stdout)
    pair_count = result["eligible_pair_count"]
    if result["exhaustively_counted_pair_count"] != pair_count:
        raise RuntimeError(f"Not every eligible pair was counted: {result}")
    if result["counted_outside_bounded_budget"] != (
            pair_count - result["bounded_trial_count"]):
        raise RuntimeError(f"Outside-budget pair count is inconsistent: {result}")
    if result["bounded_trial_count"] > 8:
        raise RuntimeError(f"The bounded plan exceeded its eight-trial budget: {result}")

    control_size = fixture["control"].stat().st_size
    result["rgb_to_jpeg_q100_control_bytes"] = control_size
    result["coefficient_q100_bytes"] = result["q100_bytes"]
    result["rgb_control_y_differing_coefficients"] = jpeg_y_difference(
        jpegtool, fixture["source_444"], fixture["control"])
    result["coefficient_q100_y_differing_coefficients"] = jpeg_y_difference(
        jpegtool, fixture["source_444"], harness_dir / "q100-420.jpg")
    result["file_sizes"] = {
        "input_444": fixture["source_444"].stat().st_size,
        "coefficient_q100_420": (harness_dir / "q100-420.jpg").stat().st_size,
        "bounded_winner_420": (harness_dir / "bounded-winner-420.jpg").stat().st_size,
        "exhaustive_winner_420": (harness_dir / "exhaustive-winner-420.jpg").stat().st_size,
        "rgb_to_jpeg_q100_control_420": control_size,
    }
    review_dir = run_dir / "review-crops" / label
    result["review_crop_pngs"] = make_review_crops(
        djpeg, fixture, harness_dir, review_dir)
    result["fixture"] = {
        "label": label,
        "kind": fixture["kind"],
        "width": fixture["width"],
        "height": fixture["height"],
        "source_dimensions": fixture["source_dimensions"],
        "crop_origin": fixture.get("crop_origin"),
        "source_sampling": fixture.get("source_sampling"),
        "source_info_status": fixture.get("source_info_status"),
        "review_crop": fixture.get("review_crop"),
    }
    if fixture.get("full_image_control") is not None:
        result["full_image_control"] = fixture["full_image_control"]
    return result


def summarize(results: list[dict]) -> dict:
    by_kind = {}
    for kind in ("synthetic", "real_local_crop"):
        group = [result for result in results if result["fixture"]["kind"] == kind]
        if not group:
            by_kind[kind] = {"fixtures": 0, "missed_minimum": 0,
                             "missed_minimum_rate": None,
                             "missed_in_band_winner": 0,
                             "missed_in_band_winner_rate": None}
            continue
        missed_minimum = sum(bool(item["missed_minimum"]) for item in group)
        missed_winner = sum(bool(item["missed_in_band_winner"]) for item in group)
        by_kind[kind] = {
            "fixtures": len(group),
            "missed_minimum": missed_minimum,
            "missed_minimum_rate": missed_minimum / len(group),
            "missed_in_band_winner": missed_winner,
            "missed_in_band_winner_rate": missed_winner / len(group),
        }
    missed_minimum = sum(bool(item["missed_minimum"]) for item in results)
    missed_winner = sum(bool(item["missed_in_band_winner"]) for item in results)
    return {
        "fixtures": len(results),
        "eligible_pairs": sum(item["eligible_pair_count"] for item in results),
        "bounded_trials": sum(item["bounded_trial_count"] for item in results),
        "exhaustive_count_encodes": sum(
            item["exhaustively_counted_pair_count"] for item in results),
        "counted_outside_bounded_budget": sum(
            item["counted_outside_bounded_budget"] for item in results),
        "missed_minimum": missed_minimum,
        "missed_minimum_rate": missed_minimum / len(results) if results else None,
        "missed_in_band_winner": missed_winner,
        "missed_in_band_winner_rate": missed_winner / len(results) if results else None,
        "by_kind": by_kind,
    }


def format_report(report: dict, json_path: Path, out_path: Path) -> str:
    lines = [
        "# Ticket 15 Exhaustive Candidate-Pair Experiment",
        "",
        "This offline run counts every eligible Cb/Cr table pair with the same libjpeg-turbo count-only encoder used by JPEGTool. The product's bounded prefilter still selects at most eight trials; the exhaustive path is analysis only.",
        "",
        "## Method",
        "",
        f"- Date: {report['date']}",
        f"- Python: {report['python_version']}",
        f"- Platform: {report['platform']}",
        f"- Synthetic 4:4:4 fixtures: {report['synthetic_fixture_count']}",
        f"- Real-source 4:4:4 crops: {report['real_fixture_count']}",
        "- Candidate filter: Lanczos3 with edge replication; RMSE slack 0.25, block maximum slack 2.0, per-sample increment limit 3.0.",
        "- Each local photo is read directly and only a centered 256×256 RGB crop is decoded to a temporary PPM under ignored `out/`; that crop is re-encoded as a metadata-free 4:4:4 fixture for counting. No source photo or crop is committed.",
        "- The conventional control encodes the same fixture RGB pixels with `cjpeg -quality 100 -sample 2x2,1x1,1x1`. It is not used by pair generation, prefiltering, or selection.",
        "- For the local source, a separate full-dimension RGB→JPEG Q100 control is streamed through `djpeg`→`cjpeg`; Y differences are measured against a coefficient-preserving, metadata-stripped copy. This full-image control is independent of the 256×256 exhaustive crop and selection.",
        "",
        "## Aggregate Results",
        "",
        "| Group | Fixtures | Eligible pairs | Bounded trials | Exhaustive count encodes | Outside-budget count encodes | Missed minimum rate | Missed in-band winner rate |",
        "|---|---:|---:|---:|---:|---:|---:|---:|",
    ]
    for kind in ("synthetic", "real_local_crop"):
        group = report["summary"]["by_kind"][kind]
        group_results = [item for item in report["results"]
                         if item["fixture"]["kind"] == kind]
        if not group_results:
            continue
        label = "Synthetic" if kind == "synthetic" else "Real-source crop"
        lines.append(
            f"| {label} | {group['fixtures']} | "
            f"{sum(item['eligible_pair_count'] for item in group_results)} | "
            f"{sum(item['bounded_trial_count'] for item in group_results)} | "
            f"{sum(item['exhaustively_counted_pair_count'] for item in group_results)} | "
            f"{sum(item['counted_outside_bounded_budget'] for item in group_results)} | "
            f"{group['missed_minimum_rate']:.1%} | "
            f"{group['missed_in_band_winner_rate']:.1%} |")
    summary = report["summary"]
    lines.extend([
        f"| Total | {summary['fixtures']} | {summary['eligible_pairs']} | "
        f"{summary['bounded_trials']} | {summary['exhaustive_count_encodes']} | "
        f"{summary['counted_outside_bounded_budget']} | "
        f"{summary['missed_minimum_rate']:.1%} | "
        f"{summary['missed_in_band_winner_rate']:.1%} |",
        "",
        "## Fixture Results",
        "",
        "| Fixture | Dimensions | Eligible | Bounded | Exhaustive | Outside budget | Bounded winner bytes | Exhaustive minimum bytes | RGB→Q100 bytes | Y differences: coefficient Q100 | Y differences: RGB→Q100 | Missed minimum | Missed in-band winner | Original metadata status |",
        "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|",
    ])
    for item in report["results"]:
        fixture = item["fixture"]
        lines.append(
            f"| {fixture['label']} | {fixture['width']}×{fixture['height']} | "
            f"{item['eligible_pair_count']} | {item['bounded_trial_count']} | "
            f"{item['exhaustively_counted_pair_count']} | "
            f"{item['counted_outside_bounded_budget']} | "
            f"{item['bounded_winner_bytes']} | {item['exhaustive_minimum_bytes']} | "
            f"{item['rgb_to_jpeg_q100_control_bytes']} | "
            f"{item['coefficient_q100_y_differing_coefficients']} | "
            f"{item['rgb_control_y_differing_coefficients']} | "
            f"{item['missed_minimum']} | {item['missed_in_band_winner']} | "
            f"{fixture.get('source_info_status') or 'n/a'} |")
    lines.extend([
        "",
        "The minimum miss is true when the bounded trials failed to measure the smallest encoded result among all eligible pairs. The in-band winner miss compares the product selector's chosen pair with the selector run over exhaustive measurements, using the same measured 1% volume band and quality ranking keys.",
        "",
        "## Review Crops",
        "",
        "Generated crop PNGs are kept under ignored `out/` for review only. They are intentionally absent from this report and from version control.",
        "",
        f"Detailed pair counts and sizes: `{json_path.resolve().relative_to(ROOT.resolve())}`.",
        f"Generated review artifacts: `{out_path.resolve().relative_to(ROOT.resolve())}`.",
        "",
    ])
    if report["real_fixture_count"]:
        lines.extend([
            "## Real-Source Metadata Limit",
            "",
            "The selected source passed the JPEG header check as three-component 4:4:4 and `djpeg` decoded its crop. JPEGTool `--info` rejects its EXIF orientation/YCbCrPositioning type or count, so the exhaustive input is a sanitized crop fixture; this run does not validate full-file metadata preservation on that source.",
            "",
        ])
    full_controls = [item for item in report["results"]
                     if item.get("full_image_control") is not None]
    if full_controls:
        lines.extend([
            "## Full-Image Local Control",
            "",
            "| Fixture | Full dimensions | RGB→Q100 4:2:0 bytes | Y coefficient differences vs coefficient-preserved source |",
            "|---|---:|---:|---:|",
        ])
        for item in full_controls:
            control = item["full_image_control"]
            lines.append(
                f"| {item['fixture']['label']} | {control['width']}×{control['height']} | "
                f"{control['control_bytes']} | "
                f"{control['source_y_differing_coefficients']} |")
        lines.append("")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--harness", type=Path, required=True)
    parser.add_argument("--jpegtool", type=Path, required=True)
    parser.add_argument("--cjpeg", type=Path, required=True)
    parser.add_argument("--djpeg", type=Path, required=True)
    parser.add_argument("--jpegtran", type=Path, required=True)
    parser.add_argument("--real-sample-root", type=Path,
                        default=DEFAULT_REAL_SAMPLE_ROOT)
    parser.add_argument("--max-real-samples", type=int, default=1)
    parser.add_argument("--crop-size", type=int, default=256)
    parser.add_argument("--output-dir", type=Path)
    parser.add_argument("--report-dir", type=Path,
                        default=ROOT / "reference" / "benchmarks" / "results" / "task15")
    args = parser.parse_args()

    if args.max_real_samples < 0 or args.crop_size < 64 or args.crop_size % 16 != 0:
        parser.error("max real samples must be non-negative and crop size a multiple of 16 >= 64")
    stamp = dt.datetime.now().strftime("%Y%m%d-%H%M%S")
    run_dir = args.output_dir or ROOT / "out" / "task15-exhaustive" / stamp
    resolved_run = run_dir.resolve()
    try:
        resolved_run.relative_to((ROOT / "out").resolve())
    except ValueError:
        parser.error("Generated fixtures and crops must stay under the workspace out/ directory")
    if run_dir.exists() and any(run_dir.iterdir()):
        parser.error(f"Output directory must be new or empty: {run_dir}")
    run_dir.mkdir(parents=True, exist_ok=True)

    fixtures = []
    synthetic_dir = run_dir / "synthetic"
    synthetic_dir.mkdir(parents=True, exist_ok=True)
    for label in ("neutral-gradient", "saturated-edge", "checkerboard",
                  "fine-lines", "color-blocks"):
        fixtures.append(create_synthetic_fixture(label, args.cjpeg,
                                                 synthetic_dir))

    real_count = 0
    sample_root = args.real_sample_root
    if args.max_real_samples > 0 and sample_root.exists():
        sources = sorted(
            (path for path in sample_root.iterdir()
             if path.is_file() and path.suffix.lower() in {".jpg", ".jpeg"}),
            key=lambda path: path.stat().st_size)
        for source in sources:
            info = jpeg_header(source)
            if not is_eligible_real_444(info, args.crop_size):
                continue
            fixture_dir = run_dir / f"real-local-{real_count + 1:02d}"
            fixture_dir.mkdir(parents=True, exist_ok=True)
            try:
                fixture = decode_local_crop(args.djpeg, args.cjpeg, source,
                                            info, fixture_dir, args.jpegtool,
                                            args.crop_size)
            except (RuntimeError, ValueError, OSError):
                continue
            fixture["source_sampling"] = "444"
            fixture["label"] = f"real-local-444-{real_count + 1:02d}"
            fixture["full_image_control"] = create_full_image_rgb_q100_control(
                args.djpeg, args.cjpeg, args.jpegtran, args.jpegtool,
                source, info, fixture_dir)
            fixtures.append(fixture)
            real_count += 1
            if real_count >= args.max_real_samples:
                break

    results = [process_fixture(fixture, args.harness, args.jpegtool,
                               args.cjpeg, args.djpeg, run_dir)
               for fixture in fixtures]
    if not any(item["eligible_pair_count"] == 144 for item in results
               if item["fixture"]["kind"] == "synthetic"):
        raise RuntimeError("The neutral synthetic fixture did not produce the required 144 eligible pairs")

    report = {
        "date": dt.datetime.now().isoformat(timespec="seconds"),
        "python_version": sys.version.split()[0],
        "platform": platform.platform(),
        "synthetic_fixture_count": sum(
            item["fixture"]["kind"] == "synthetic" for item in results),
        "real_fixture_count": sum(
            item["fixture"]["kind"] == "real_local_crop" for item in results),
        "real_source_policy": "Read directly; no source photo or derived crop is written to version control.",
        "selection_policy": "Exhaustive counts are analysis only and are not used by the product selection path.",
        "results": results,
    }
    report["summary"] = summarize(results)
    args.report_dir.mkdir(parents=True, exist_ok=True)
    json_path = args.report_dir / f"ticket15-exhaustive-{stamp}.json"
    markdown_path = args.report_dir / f"ticket15-exhaustive-{stamp}.md"
    json_path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    markdown_path.write_text(format_report(report, json_path, run_dir),
                             encoding="utf-8")
    print(markdown_path)
    print(json_path)
    print(run_dir)
    print(json.dumps(report["summary"], sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
