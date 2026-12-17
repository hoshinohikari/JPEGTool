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


def make_fixture(cjpeg, directory, width=32, height=32,
                 sampling="2x2,1x1,1x1", quality=90):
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
        [str(cjpeg), "-quality", str(quality), "-sample", sampling,
         "-outfile", str(jpeg), str(ppm)],
        check=False,
        capture_output=True,
        text=True,
        encoding="utf-8",
    )
    assert generated.returncode == 0, generated.stderr
    return jpeg


def make_saturated_edge_fixture(cjpeg, directory, width=192, height=128):
    ppm = directory / "saturated-edge.ppm"
    jpeg = directory / "saturated-edge.jpg"
    pixels = bytearray()
    for y in range(height):
        for x in range(width):
            pixels.extend((255, 18, 30) if x < width // 2 else (20, 32, 255))
    ppm.write_bytes(f"P6\n{width} {height}\n255\n".encode("ascii") + pixels)
    generated = subprocess.run(
        [str(cjpeg), "-quality", "100", "-sample", "1x1,1x1,1x1",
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


def add_app1_metadata(source, target, payload):
    data = source.read_bytes()
    assert data[:2] == b"\xff\xd8"
    assert data[2:4] == b"\xff\xe0"
    assert data[6:11] == b"JFIF\x00"
    jfif_end = 4 + int.from_bytes(data[4:6], "big")
    segment = b"\xff\xe1" + (len(payload) + 2).to_bytes(2, "big") + payload
    target.write_bytes(data[:jfif_end] + segment + data[jfif_end:])


def add_exif_ycbcr_positioning(source, target, positioning):
    tiff = (
        b"II*\x00\x08\x00\x00\x00"
        + b"\x01\x00"
        + b"\x13\x02\x03\x00\x01\x00\x00\x00"
        + int(positioning).to_bytes(2, "little")
        + b"\x00\x00"
        + b"\x00\x00\x00\x00"
    )
    payload = b"Exif\x00\x00" + tiff
    segment = b"\xff\xe1" + (len(payload) + 2).to_bytes(2, "big") + payload
    data = source.read_bytes()
    assert data[:2] == b"\xff\xd8"
    target.write_bytes(data[:2] + segment + data[2:])


def read_exif_ycbcr_positioning(path):
    data = path.read_bytes()
    if data[:2] != b"\xff\xd8":
        return None
    offset = 2
    while offset + 4 <= len(data):
        if data[offset] != 0xFF:
            return None
        marker = data[offset + 1]
        if marker == 0xDA:
            return None
        length = int.from_bytes(data[offset + 2:offset + 4], "big")
        payload_start = offset + 4
        payload_end = offset + 2 + length
        if payload_end > len(data):
            return None
        payload = data[payload_start:payload_end]
        if marker == 0xE1 and payload.startswith(b"Exif\x00\x00"):
            tiff = payload[6:]
            if tiff[:2] != b"II":
                return None
            ifd_offset = int.from_bytes(tiff[4:8], "little")
            if ifd_offset + 2 > len(tiff):
                return None
            entry_count = int.from_bytes(tiff[ifd_offset:ifd_offset + 2],
                                         "little")
            for index in range(entry_count):
                entry = tiff[ifd_offset + 2 + index * 12:
                             ifd_offset + 14 + index * 12]
                if len(entry) != 12:
                    return None
                if int.from_bytes(entry[:2], "little") == 0x0213:
                    return int.from_bytes(entry[8:10], "little")
        offset = payload_end
    return None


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
    assert "--subsampling" in help_result.stdout, help_result.stdout
    assert "--filter" in help_result.stdout, help_result.stdout
    assert "--chroma-quality" in help_result.stdout, help_result.stdout

    with tempfile.TemporaryDirectory(prefix="jpegtool cli ") as temporary:
        root = pathlib.Path(temporary)
        generated = make_fixture(cjpeg, root)
        malformed_metadata = [
            ("malformed EXIF", b"Exif\x00\x00II*\x00\xff\xff\xff\x7f"),
            ("malformed XMP",
             b"http://ns.adobe.com/xap/1.0/\x00<x:xmpmeta"),
        ]
        for name, payload in malformed_metadata:
            malformed_input = root / f"{name}.jpg"
            metadata_output = root / f"{name} output.jpg"
            add_app1_metadata(generated, malformed_input, payload)
            malformed_result = run(binary, malformed_input, "--optimize",
                                   "-o", metadata_output, "--json")
            assert malformed_result.returncode == 3, (
                name, malformed_result.returncode, malformed_result.stderr,
                malformed_result.stdout)
            assert json.loads(malformed_result.stdout)["status"] == "error"
            assert not metadata_output.exists(), name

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

        odd_444 = make_fixture(cjpeg, root, width=17, height=15,
                               sampling="1x1,1x1,1x1")
        box_path = root / "box 420 output.jpg"
        box_result = run(binary, odd_444, "--subsampling", "420", "--filter",
                         "box", "--chroma-quality", "100", "-o", box_path,
                         "--json")
        assert box_result.returncode == 0, box_result.stderr
        box_report = json.loads(box_result.stdout)
        assert box_report["input_sampling"] == "444", box_report
        assert box_report["output_sampling"] == "420", box_report
        assert box_report["input_size"] == {"width": 17, "height": 15}
        assert box_report["output_size"] == {"width": 17, "height": 15}
        assert box_report["chroma_filter"] == "box", box_report
        assert box_report["chroma_quality"] == 100, box_report
        assert box_report["chroma_quality_mode"] == "fixed", box_report
        assert box_report["chroma_trial_encodes"] == 0, box_report
        assert box_report["final_encodes"] == 1, box_report
        assert box_report["verification"] == "verified", box_report
        assert box_path.is_file()
        assert read_exif_ycbcr_positioning(box_path) is None

        analysis_disabled_path = root / "quality analysis disabled.jpg"
        analysis_enabled_path = root / "quality analysis enabled.jpg"
        analysis_disabled = run(
            binary, odd_444, "--subsampling", "420", "--filter", "box",
            "--chroma-quality", "100", "-o", analysis_disabled_path, "--json")
        assert analysis_disabled.returncode == 0, analysis_disabled.stderr
        analysis_disabled_report = json.loads(analysis_disabled.stdout)
        analysis_enabled = run(
            binary, odd_444, "--subsampling", "420", "--filter", "box",
            "--chroma-quality", "100", "-o", analysis_enabled_path,
            "--analyze-quality", "--json")
        assert analysis_enabled.returncode == 0, analysis_enabled.stderr
        analysis_enabled_report = json.loads(analysis_enabled.stdout)
        assert analysis_enabled_report["quality_analysis"] is not None
        quality = analysis_enabled_report["quality_analysis"]
        assert quality["pixels"] == 17 * 15
        assert quality["delta_e00"]["mean"] >= 0
        assert quality["q100_reference_delta_e00"]["mean"] == \
            quality["delta_e00"]["mean"]
        assert quality["channels"]["cb"]["decibels"] is not None
        assert quality["channels"]["cr"]["decibels"] is not None
        quantization_loss = quality["chroma_quantization_loss"]
        assert quantization_loss is not None
        assert quantization_loss["cb"]["selected_rmse_to_unquantized"] == \
            quantization_loss["cb"]["q100_rmse_to_unquantized"]
        assert quantization_loss["cr"]["selected_rmse_to_unquantized"] == \
            quantization_loss["cr"]["q100_rmse_to_unquantized"]
        assert quality["chroma_overshoot"]["cb_above_local_max"] >= 0
        assert quality["worst_regions"]
        assert analysis_disabled_path.read_bytes() == analysis_enabled_path.read_bytes()
        assert analysis_disabled_report["output_bytes"] == \
            analysis_enabled_report["output_bytes"]
        assert analysis_disabled_report["chroma_quality_mode"] == \
            analysis_enabled_report["chroma_quality_mode"]
        disabled_info = run(binary, analysis_disabled_path, "--info", "--json")
        enabled_info = run(binary, analysis_enabled_path, "--info", "--json")
        assert disabled_info.returncode == enabled_info.returncode == 0
        assert json.loads(disabled_info.stdout)["components"] == \
            json.loads(enabled_info.stdout)["components"]

        box_info = run(binary, box_path, "--info", "--json")
        assert box_info.returncode == 0, box_info.stderr
        box_info_report = json.loads(box_info.stdout)
        assert box_info_report["sampling"] == "420", box_info_report
        assert box_info_report["stored_size"] == {"width": 17, "height": 15}
        assert box_info_report["components"][1]["sample_width"] == 9
        assert box_info_report["components"][1]["sample_height"] == 8

        default_420 = run(binary, odd_444, "--subsampling", "420", "--filter",
                          "box", "--chroma-quality", "100", "--json")
        assert default_420.returncode == 0, default_420.stderr
        default_420_report = json.loads(default_420.stdout)
        assert pathlib.Path(default_420_report["output"]).name == \
            odd_444.stem + "_420" + odd_444.suffix

        y_compare = run(binary, odd_444, "--compare", box_path, "--json")
        assert y_compare.returncode == 0, y_compare.stderr
        y_report = json.loads(y_compare.stdout)
        assert y_report["image_dimensions_match"], y_report
        assert y_report["components"][0]["differing_coefficient_count"] == 0
        assert y_report["components"][0]["quantization_table"][
            "differing_entry_count"] == 0

        positioned_source = root / "positioned 444.jpg"
        add_exif_ycbcr_positioning(odd_444, positioned_source, 2)
        assert read_exif_ycbcr_positioning(positioned_source) == 2
        positioned_output = root / "positioned 420.jpg"
        positioned_result = run(binary, positioned_source, "--subsampling",
                                "420", "--filter", "box", "--chroma-quality",
                                "100", "-o", positioned_output, "--json")
        assert positioned_result.returncode == 0, positioned_result.stderr
        assert read_exif_ycbcr_positioning(positioned_output) == 1

        lanczos_path = root / "lanczos 420 output.jpg"
        lanczos_result = run(binary, odd_444, "--subsampling", "420",
                             "--chroma-quality", "98", "-o", lanczos_path,
                             "--json")
        assert lanczos_result.returncode == 0, lanczos_result.stderr
        lanczos_report = json.loads(lanczos_result.stdout)
        assert lanczos_report["chroma_filter"] == "lanczos3", lanczos_report
        assert lanczos_report["chroma_quality"] == 98, lanczos_report

        quality77_444 = make_fixture(cjpeg, root, width=17, height=15,
                                     sampling="1x1,1x1,1x1", quality=77)
        quality77_output = root / "quality 77 output.jpg"
        quality77_result = run(binary, quality77_444, "--subsampling", "420",
                               "--filter", "box", "--chroma-quality", "77",
                               "-o", quality77_output, "--json")
        assert quality77_result.returncode == 0, quality77_result.stderr
        quality77_info = run(binary, quality77_output, "--info", "--json")
        assert quality77_info.returncode == 0, quality77_info.stderr
        quality77_tables = json.loads(quality77_info.stdout)["components"]
        quality77_source_info = run(binary, quality77_444, "--info", "--json")
        assert quality77_source_info.returncode == 0, quality77_source_info.stderr
        source_tables = json.loads(quality77_source_info.stdout)["components"]
        assert quality77_tables[1]["quantization_table"] == \
            source_tables[1]["quantization_table"]

        auto_path = root / "auto quality output.jpg"
        auto_repeat_path = root / "auto quality repeat.jpg"
        auto_quality = run(binary, odd_444, "--subsampling", "420", "--filter",
                           "box", "-o", auto_path, "--json")
        assert auto_quality.returncode == 0, auto_quality.stderr
        auto_report = json.loads(auto_quality.stdout)
        assert auto_report["chroma_quality_mode"] == "auto", auto_report
        assert auto_report["chroma_candidate_pairs"] > 0, auto_report
        assert 1 <= auto_report["chroma_trial_encodes"] <= 8, auto_report
        assert auto_report["final_encodes"] == 1, auto_report
        assert auto_report["chroma_rmse_slack"] == 0.25, auto_report
        assert auto_report["chroma_block_max_slack"] == 2.0, auto_report
        assert auto_report["chroma_sample_error_increment_limit"] == 3.0, \
            auto_report
        assert auto_report["chroma_sample_error_increment_calibration_ticket"] \
            == 17, auto_report
        assert auto_path.is_file()

        saturated_edge = make_saturated_edge_fixture(cjpeg, root)
        saturated_auto_path = root / "saturated edge auto output.jpg"
        saturated_auto = run(binary, saturated_edge, "--subsampling", "420",
                             "-o", saturated_auto_path, "--json")
        assert saturated_auto.returncode == 0, saturated_auto.stderr
        saturated_report = json.loads(saturated_auto.stdout)
        assert saturated_report["chroma_rmse_slack"] == 0.25
        assert saturated_report["chroma_block_max_slack"] == 2.0
        assert saturated_report["chroma_sample_error_increment_limit"] == 3.0
        assert saturated_report["chroma_candidate_pairs"] > 8, saturated_report
        assert saturated_report["chroma_trial_encodes"] == 8, saturated_report
        assert saturated_report["chroma_q100_bytes"] > \
            saturated_report["output_bytes"], saturated_report

        auto_repeat = run(binary, odd_444, "--subsampling", "420", "--filter",
                          "box", "-o", auto_repeat_path, "--json")
        assert auto_repeat.returncode == 0, auto_repeat.stderr
        repeat_report = json.loads(auto_repeat.stdout)
        assert auto_repeat_path.read_bytes() == auto_path.read_bytes()
        assert repeat_report["chroma_trial_encodes"] == \
            auto_report["chroma_trial_encodes"]
        assert repeat_report["output_bytes"] == auto_report["output_bytes"]

        auto_analyzed_path = root / "auto quality analyzed.jpg"
        auto_analyzed = run(binary, odd_444, "--subsampling", "420", "--filter",
                            "box", "-o", auto_analyzed_path,
                            "--analyze-quality", "--verbose", "--json")
        assert auto_analyzed.returncode == 0, auto_analyzed.stderr
        for stage_name in ("candidate search", "verification", "analysis"):
            assert f"estimated {stage_name} stage:" in \
                auto_analyzed.stderr.lower(), auto_analyzed.stderr
        for phase_name in (
            "chroma_source_idct", "chroma_horizontal_filter",
            "chroma_vertical_filter", "chroma_target_dct_and_basis_overhead",
            "chroma_basis_internal_total", "final_encode",
            "readback_verification", "staging_and_publish",
        ):
            assert f"stage timing: {phase_name} = " in \
                auto_analyzed.stderr.lower(), auto_analyzed.stderr
        auto_analyzed_report = json.loads(auto_analyzed.stdout)
        assert auto_analyzed_report["quality_analysis"] is not None
        assert auto_analyzed_report["quality_analysis"][
            "chroma_quantization_loss"] is not None
        assert auto_analyzed_path.read_bytes() == auto_path.read_bytes()
        assert auto_analyzed_report["chroma_candidate_pairs"] == \
            auto_report["chroma_candidate_pairs"]
        assert auto_analyzed_report["chroma_trial_encodes"] == \
            auto_report["chroma_trial_encodes"]
        auto_info = run(binary, auto_path, "--info", "--json")
        auto_analyzed_info = run(binary, auto_analyzed_path, "--info", "--json")
        assert json.loads(auto_info.stdout)["components"] == \
            json.loads(auto_analyzed_info.stdout)["components"]

        fixed_q100_path = root / "fixed q100 reference.jpg"
        fixed_q100 = run(binary, odd_444, "--subsampling", "420", "--filter",
                         "box", "--chroma-quality", "100", "-o",
                         fixed_q100_path, "--json")
        assert fixed_q100.returncode == 0, fixed_q100.stderr
        q100_report = json.loads(fixed_q100.stdout)
        assert auto_report["output_bytes"] <= q100_report["output_bytes"], \
            (auto_report, q100_report)
        assert auto_report["chroma_q100_bytes"] == q100_report["output_bytes"], \
            (auto_report, q100_report)
        assert auto_report["chroma_minimum_measured_bytes"] < \
            q100_report["output_bytes"], (auto_report, q100_report)
        assert auto_report["output_bytes"] == \
            auto_report["chroma_minimum_measured_bytes"], auto_report

        experiment_source_before = odd_444.read_bytes()
        experiment_files_before = set(path.name for path in root.iterdir())
        filter_experiment = run(binary, odd_444, "--filter-experiment", "--json")
        assert filter_experiment.returncode == 0, filter_experiment.stderr
        filter_experiment_report = json.loads(filter_experiment.stdout)
        assert filter_experiment_report["mode"] == "filter_experiment"
        assert filter_experiment_report["status"] == "success"
        assert len(filter_experiment_report["cases"]) == 8
        assert {case["filter"] for case in filter_experiment_report["cases"]} == {
            "box", "bilinear", "bicubic", "lanczos2", "lanczos3",
            "mitchell-netravali",
        }
        assert any(case["edge"] == "mirror" for case in
                   filter_experiment_report["cases"])
        assert any(case["anti_ringing"] for case in
                   filter_experiment_report["cases"])
        for case in filter_experiment_report["cases"]:
            assert case["chroma_quality"] == 100
            assert case["output_bytes"] > 0
            assert case["quality"]["delta_e00"]["mean"] >= 0
            assert case["quality"]["q100_reference_delta_e00"]["mean"] == \
                case["quality"]["delta_e00"]["mean"]
            assert case["quality"]["channels"]["cb"]["decibels"] is not None
        assert odd_444.read_bytes() == experiment_source_before
        assert set(path.name for path in root.iterdir()) == experiment_files_before

        auto_y_compare = run(binary, odd_444, "--compare", auto_path, "--json")
        assert auto_y_compare.returncode == 0, auto_y_compare.stderr
        auto_y_report = json.loads(auto_y_compare.stdout)
        assert auto_y_report["components"][0][
            "differing_coefficient_count"] == 0, auto_y_report
        assert auto_y_report["components"][0]["quantization_table"][
            "differing_entry_count"] == 0, auto_y_report

        second_downsample = run(binary, source, "--subsampling", "420",
                                "--chroma-quality", "100", "--json")
        assert second_downsample.returncode == 2, second_downsample.stderr
        assert "already 4:2:0" in json.loads(second_downsample.stdout)["message"]

        invalid_quality = run(binary, odd_444, "--subsampling", "420",
                               "--chroma-quality", "101", "--json")
        assert invalid_quality.returncode == 2, invalid_quality.stderr
        assert "from 1 to 100" in json.loads(invalid_quality.stdout)["message"]

        fixed_without_sampling = run(binary, odd_444, "--chroma-quality", "98",
                                     "--json")
        assert fixed_without_sampling.returncode == 2, fixed_without_sampling.stderr

        combined_444 = make_fixture(cjpeg, root, width=32, height=24,
                                    sampling="1x1,1x1,1x1")
        rotated_path = root / "rotated 444.jpg"
        rotated = run(binary, combined_444, "--rotate", "90", "-o",
                       rotated_path, "--json")
        assert rotated.returncode == 0, rotated.stderr

        two_step_path = root / "two step 420.jpg"
        two_step = run(binary, rotated_path, "--subsampling", "420",
                       "--filter", "box", "--chroma-quality", "100", "-o",
                       two_step_path, "--json")
        assert two_step.returncode == 0, two_step.stderr

        combined_path = root / "combined 420.jpg"
        combined = run(binary, combined_444, "--rotate", "90", "--subsampling",
                        "420", "--filter", "box", "--chroma-quality", "100",
                        "-o", combined_path, "--json")
        assert combined.returncode == 0, combined.stderr
        combined_report = json.loads(combined.stdout)
        assert combined_report["direction_transform"] == "rotate_90"
        equivalent = run(binary, two_step_path, "--compare", combined_path,
                          "--json")
        assert equivalent.returncode == 0, equivalent.stderr
        assert_zero_differences(json.loads(equivalent.stdout))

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
