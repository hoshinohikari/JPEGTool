import json
import pathlib
import shutil
import subprocess
import sys
import tempfile


def run(binary, *arguments):
    return subprocess.run(
        [str(binary), *map(str, arguments)],
        check=False,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )


def make_fixture(cjpeg, directory, width=32, height=32):
    ppm = directory / f"fixture-{width}x{height}.ppm"
    jpeg = directory / f"fixture-{width}x{height}.jpg"
    pixels = bytearray()
    for y in range(height):
        for x in range(width):
            pixels.extend(((x * 7 + y * 3) % 256,
                           (x * 11 + y * 5) % 256,
                           (x * 13 + y * 17) % 256))
    ppm.write_bytes(f"P6\n{width} {height}\n255\n".encode("ascii") + pixels)
    generated = subprocess.run(
        [str(cjpeg), "-quality", "90", "-sample", "2x2,1x1,1x1",
         "-outfile", str(jpeg), str(ppm)],
        check=False,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    assert generated.returncode == 0, generated.stderr
    return jpeg


def add_exif_orientation(source, target, orientation):
    tiff = (
        b"II*\x00\x08\x00\x00\x00"
        + b"\x01\x00"
        + b"\x12\x01\x03\x00\x01\x00\x00\x00"
        + bytes((orientation, 0, 0, 0))
        + b"\x00\x00\x00\x00"
    )
    payload = b"Exif\x00\x00" + tiff
    segment = b"\xff\xe1" + (len(payload) + 2).to_bytes(2, "big") + payload
    data = source.read_bytes()
    assert data[:2] == b"\xff\xd8"
    target.write_bytes(data[:2] + segment + data[2:])


def assert_zero_differences(report):
    assert report["mode"] == "compare", report
    for component in report["components"]:
        assert component["differing_coefficient_count"] == 0, report
        assert component["quantization_table"]["differing_entry_count"] == 0, report


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: cli_smoke.py JPEGTOOL_EXECUTABLE CJPEG_EXECUTABLE")

    binary = pathlib.Path(sys.argv[1])
    cjpeg = pathlib.Path(sys.argv[2])

    version = run(binary, "--version")
    assert version.returncode == 0, version.stderr
    assert version.stdout.strip() == "JPEGTool 1.1.0", version.stdout

    json_version = run(binary, "--version", "--json")
    assert json_version.returncode == 0, json_version.stderr
    assert json.loads(json_version.stdout) == {
        "application": "JPEGTool",
        "version": "1.1.0",
    }

    help_result = run(binary, "--help")
    assert help_result.returncode == 0, help_result.stderr
    assert "--info" in help_result.stdout, help_result.stdout
    assert "--compare" in help_result.stdout, help_result.stdout
    assert "--log-file" in help_result.stdout, help_result.stdout

    with tempfile.TemporaryDirectory(prefix="jpegtool cli ") as temporary:
        root = pathlib.Path(temporary)
        generated = make_fixture(cjpeg, root)
        image_directory = root / "日文 path with spaces"
        image_directory.mkdir()
        source = image_directory / "portrait sample-日本.JPG"
        shutil.copyfile(generated, source)

        before = sorted(path.name for path in image_directory.iterdir())
        info = run(binary, source, "--info", "--json")
        assert info.returncode == 0, info.stderr
        info_report = json.loads(info.stdout)
        assert info_report["mode"] == "info", info_report
        assert info_report["stored_size"] == {"width": 32, "height": 32}
        assert info_report["sampling"] == "420", info_report
        assert info_report["encoding"] == "baseline", info_report
        assert sorted(path.name for path in image_directory.iterdir()) == before

        oriented_source = root / "orientation six.jpg"
        add_exif_orientation(generated, oriented_source, 6)
        normalized_path = root / "normalized identity.jpg"
        normalized = run(binary, oriented_source, "--rotate", "270", "-o",
                         normalized_path, "--json")
        assert normalized.returncode == 0, normalized.stderr
        normalized_report = json.loads(normalized.stdout)
        assert normalized_report["direction_transform"] == "identity"
        assert normalized_report["output_orientation"] == 1
        normalized_info = run(binary, normalized_path, "--info", "--json")
        assert normalized_info.returncode == 0, normalized_info.stderr
        assert json.loads(normalized_info.stdout)["orientation"] == 1

        auto_oriented = run(binary, oriented_source, "--auto-orient", "--json")
        assert auto_oriented.returncode == 0, auto_oriented.stderr
        auto_report = json.loads(auto_oriented.stdout)
        assert auto_report["direction_transform"] == "rotate_90", auto_report
        assert auto_report["output_orientation"] == 1, auto_report
        assert pathlib.Path(auto_report["output"]).name == "orientation six_oriented.jpg"

        same = run(binary, source, "--compare", source, "--verbose", "--json")
        assert same.returncode == 0, same.stderr
        assert "[info]" in same.stderr.lower(), same.stderr
        assert_zero_differences(json.loads(same.stdout))
        assert sorted(path.name for path in image_directory.iterdir()) == before

        transposed = run(binary, source, "--rotate", "90", "--flip",
                          "horizontal", "--json")
        assert transposed.returncode == 0, transposed.stderr
        transpose_report = json.loads(transposed.stdout)
        transpose_path = pathlib.Path(transpose_report["output"])
        assert transpose_path.name == "portrait sample-日本_transpose.JPG"
        assert transpose_path.is_file()

        reversed_order = run(binary, source, "--flip", "horizontal",
                              "--rotate", "90", "--json")
        assert reversed_order.returncode == 0, reversed_order.stderr
        reversed_report = json.loads(reversed_order.stdout)
        transverse_path = pathlib.Path(reversed_report["output"])
        assert transverse_path.name == "portrait sample-日本_transverse.JPG"
        assert transverse_path.is_file()

        suffix_cases = [
            (("--rotate", "90"), "_rot90"),
            (("--rotate", "180"), "_rot180"),
            (("--rotate", "270"), "_rot270"),
            (("--flip", "horizontal"), "_fliph"),
            (("--flip", "vertical"), "_flipv"),
            (("--rotate", "90", "--rotate", "270"), "_identity"),
        ]
        for operations, suffix in suffix_cases:
            named = run(binary, source, *operations, "--json")
            assert named.returncode == 0, named.stderr
            named_report = json.loads(named.stdout)
            named_path = pathlib.Path(named_report["output"])
            assert named_path.name == source.stem + suffix + source.suffix
            assert named_path.is_file()

        direct_transpose_path = image_directory / "direct transpose.jpg"
        direct = run(binary, source, "--transpose", "-o",
                      direct_transpose_path, "--json")
        assert direct.returncode == 0, direct.stderr
        direct_report = json.loads(direct.stdout)
        assert direct_report["output"] == str(direct_transpose_path)

        direct_compare = run(binary, direct_transpose_path, "--compare",
                             transpose_path, "--json")
        assert direct_compare.returncode == 0, direct_compare.stderr
        assert_zero_differences(json.loads(direct_compare.stdout))

        aligned_compare = run(binary, source, "--compare", transpose_path,
                              "--orientation", "stored", "--rotate", "90",
                              "--flip", "horizontal", "--json")
        assert aligned_compare.returncode == 0, aligned_compare.stderr
        assert_zero_differences(json.loads(aligned_compare.stdout))

        progressive_path = image_directory / "progressive result.jpg"
        optimized = run(binary, source, "--optimize", "--encoding",
                        "progressive", "-o", progressive_path,
                        "--preserve-timestamps", "--verbose", "--json")
        assert optimized.returncode == 0, optimized.stderr
        assert "[info]" in optimized.stderr.lower(), optimized.stderr
        optimized_report = json.loads(optimized.stdout)
        assert optimized_report["verification"] == "verified", optimized_report
        assert optimized_report["encoding"] == "progressive", optimized_report
        assert progressive_path.is_file()

        no_verify = run(binary, source, "--optimize", "--no-verify", "--json")
        assert no_verify.returncode == 0, no_verify.stderr
        no_verify_report = json.loads(no_verify.stdout)
        assert no_verify_report["verification"] == "skipped", no_verify_report
        assert no_verify_report["y_differing_coefficients"] is None
        assert pathlib.Path(no_verify_report["output"]).name == \
            "portrait sample-日本_optimized.JPG"

        collision = image_directory / "existing output.jpg"
        collision.write_bytes(b"keep this output")
        rejected = run(binary, source, "--optimize", "-o", collision,
                       "--json")
        assert rejected.returncode == 5, (rejected.returncode, rejected.stderr)
        assert collision.read_bytes() == b"keep this output"
        overwritten = run(binary, source, "--optimize", "-o", collision,
                           "--overwrite", "--json")
        assert overwritten.returncode == 0, overwritten.stderr
        assert collision.read_bytes() != b"keep this output"

        source_before = source.read_bytes()
        alias = run(binary, source, "--optimize", "-o", source,
                    "--overwrite", "--json")
        assert alias.returncode == 5, (alias.returncode, alias.stderr)
        assert source.read_bytes() == source_before

        memory_error = run(binary, source, "--info", "--memory-limit", "0")
        assert memory_error.returncode == 2, (memory_error.returncode,
                                              memory_error.stderr)

        small = make_fixture(cjpeg, root, width=32, height=24)
        misaligned = run(binary, small, "--rotate", "90", "-o",
                         root / "should-not-exist.jpg", "--json")
        assert misaligned.returncode == 4, (misaligned.returncode,
                                            misaligned.stderr)
        assert not (root / "should-not-exist.jpg").exists()

        broken = image_directory / "broken.jpg"
        broken.write_bytes(b"not a jpeg")
        log_path = root / "final errors.log"
        broken_result = run(binary, broken, "--info", "--verbose", "--json",
                            "--log-file", log_path)
        assert broken_result.returncode == 3, (broken_result.returncode,
                                               broken_result.stderr)
        assert json.loads(broken_result.stdout)["status"] == "error"
        assert "error" in broken_result.stderr.lower(), broken_result.stderr
        log = log_path.read_text(encoding="utf-8")
        assert "error" in log.lower(), log

        logged_info = run(binary, source, "--info", "--verbose", "--json",
                          "--log-file", log_path)
        assert logged_info.returncode == 0, logged_info.stderr
        json.loads(logged_info.stdout)
        assert "info" in logged_info.stderr.lower(), logged_info.stderr
        assert "info" in log_path.read_text(encoding="utf-8").lower()


if __name__ == "__main__":
    main()
