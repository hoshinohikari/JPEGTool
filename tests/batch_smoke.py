import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile


def run(binary, *arguments, cwd=None):
    return subprocess.run(
        [str(binary), *map(str, arguments)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=False,
        cwd=cwd,
    )


def digest(path):
    return hashlib.sha256(path.read_bytes()).digest()


def make_fixture(cjpeg, directory, name="source", size=32):
    ppm = directory / f"{name}.ppm"
    jpeg = directory / f"{name}.jpg"
    width = height = size
    pixels = bytearray()
    for y in range(height):
        for x in range(width):
            pixels.extend(((x * 7 + y * 3) % 256,
                           (x * 11 + y * 5) % 256,
                           (x * 13 + y * 17) % 256))
    ppm.write_bytes(f"P6\n{width} {height}\n255\n".encode() + pixels)
    generated = subprocess.run(
        [str(cjpeg), "-quality", "90", "-sample", "1x1,1x1,1x1",
         "-outfile", str(jpeg), str(ppm)],
        capture_output=True,
        check=False,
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


def make_grayscale_fixture(cjpeg, directory):
    ppm = directory / "grayscale.ppm"
    jpeg = directory / "grayscale.jpg"
    width = height = 32
    pixels = bytes((x * 7 + y * 11) % 256
                   for y in range(height) for x in range(width))
    ppm.write_bytes(f"P5\n{width} {height}\n255\n".encode() + pixels)
    generated = subprocess.run(
        [str(cjpeg), "-grayscale", "-quality", "90", "-outfile", str(jpeg),
         str(ppm)],
        capture_output=True,
        check=False,
    )
    assert generated.returncode == 0, generated.stderr
    return jpeg


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: batch_smoke.py JPEGTOOL_EXECUTABLE CJPEG_EXECUTABLE")
    binary = pathlib.Path(sys.argv[1]).resolve()
    cjpeg = pathlib.Path(sys.argv[2]).resolve()
    help_result = run(binary, "batch", "--help")
    assert help_result.returncode == 0, help_result.stderr
    assert "--recursive" in help_result.stdout
    assert "--output-dir" in help_result.stdout
    assert "--jobs" in help_result.stdout
    missing_inputs = run(binary, "batch", "--json")
    assert missing_inputs.returncode == 2
    assert "input path" in json.loads(missing_inputs.stdout)["message"]
    malformed_option = run(binary, "batch", "--unknown", "--json")
    assert malformed_option.returncode == 2
    assert json.loads(malformed_option.stdout)["status"] == "error"

    with tempfile.TemporaryDirectory(prefix="jpegtool batch ") as temporary:
        root = pathlib.Path(temporary)
        samples = root / "照片 with spaces"
        nested = samples / "album"
        nested.mkdir(parents=True)
        sample = make_fixture(cjpeg, root)
        first = root / "first.JPG"
        second = root / "second.jfif"
        shutil.copyfile(sample, first)
        shutil.copyfile(sample, second)
        copied_first = samples / "第一张.JPG"
        copied_second = samples / "second.JpEg"
        shutil.copyfile(first, copied_first)
        shutil.copyfile(second, copied_second)
        nested_image = samples / "album" / "nested.jpe"
        shutil.copyfile(first, nested_image)
        prior_output = samples / "album" / "JPEGTool_Output"
        prior_output.mkdir()
        shutil.copyfile(first, prior_output / "previous.jpg")
        directory_link_created = False
        try:
            link_target = root / "link target"
            link_target.mkdir()
            shutil.copyfile(sample, link_target / "only-through-link.jpg")
            (samples / "album-link").symlink_to(link_target, target_is_directory=True)
            directory_link_created = True
        except OSError:
            print("Skipping directory-link check because link creation is unavailable.",
                  file=sys.stderr)
        (samples / "ignore.txt").write_text("not a JPEG", encoding="utf-8")
        originals = [copied_first, copied_second, nested_image]
        before = [digest(path) for path in originals]

        shallow = run(binary, "batch", samples, "--optimize", "--json")
        assert shallow.returncode == 0, (shallow.stdout, shallow.stderr)
        report = json.loads(shallow.stdout)
        assert (report["total"], report["succeeded"], report["failed"]) == (2, 2, 0)
        expected_input_bytes = sum(path.stat().st_size for path in originals[:2])
        expected_output_files = [
            samples / "JPEGTool_Output" / copied_first.name,
            samples / "JPEGTool_Output" / copied_second.name,
        ]
        expected_output_bytes = sum(path.stat().st_size
                                    for path in expected_output_files)
        assert report["input_bytes"] == expected_input_bytes
        assert report["output_bytes"] == expected_output_bytes
        assert report["saved_bytes"] == expected_input_bytes - expected_output_bytes
        assert not (samples / "JPEGTool_Output" / "album" / "nested.jpe").exists()
        assert (samples / "JPEGTool_Output" / copied_first.name).is_file()
        assert before == [digest(path) for path in originals]
        assert "1/2" in shallow.stderr
        assert "\"report\":" in shallow.stdout

        direct = root / "direct.jpg"
        direct_result = run(binary, copied_first, "--optimize", "--output",
                            direct, "--json")
        assert direct_result.returncode == 0, direct_result.stderr
        comparison = run(binary, direct, "--compare",
                         samples / "JPEGTool_Output" / copied_first.name,
                         "--json")
        assert comparison.returncode == 0, comparison.stderr
        compare_report = json.loads(comparison.stdout)
        assert all(component["differing_coefficient_count"] == 0
                   for component in compare_report["components"])

        direct_rotation = root / "direct rotation.jpg"
        direct_rotation_result = run(
            binary, copied_first, "--rotate", "180", "--output",
            direct_rotation, "--json",
        )
        assert direct_rotation_result.returncode == 0, direct_rotation_result.stderr
        direction_output = root / "direction output"
        batch_rotation = run(
            binary, "batch", copied_first, "--rotate", "180",
            "--output-dir", direction_output, "--json",
        )
        assert batch_rotation.returncode == 0, batch_rotation.stderr
        rotated_file = direction_output / copied_first.name
        assert json.loads(batch_rotation.stdout)["items"][0]["report"][
            "verification"] == "verified"
        rotated_comparison = run(
            binary, direct_rotation, "--compare", rotated_file, "--json",
        )
        assert rotated_comparison.returncode == 0, rotated_comparison.stderr
        assert all(component["differing_coefficient_count"] == 0
                   for component in json.loads(rotated_comparison.stdout)["components"])

        oriented_source = root / "oriented source.jpg"
        add_exif_orientation(copied_first, oriented_source, 6)
        direct_oriented = root / "direct oriented.jpg"
        direct_orientation_result = run(
            binary, oriented_source, "--auto-orient", "--output",
            direct_oriented, "--json",
        )
        assert direct_orientation_result.returncode == 0
        batch_oriented_dir = root / "batch oriented"
        batch_orientation_result = run(
            binary, "batch", oriented_source, "--auto-orient",
            "--output-dir", batch_oriented_dir, "--json",
        )
        assert batch_orientation_result.returncode == 0
        batch_oriented = batch_oriented_dir / oriented_source.name
        oriented_compare = run(
            binary, direct_oriented, "--compare", batch_oriented, "--json",
        )
        assert oriented_compare.returncode == 0
        assert all(component["differing_coefficient_count"] == 0
                   for component in json.loads(oriented_compare.stdout)["components"])
        orientation_info = run(binary, batch_oriented, "--info", "--json")
        orientation_report = json.loads(orientation_info.stdout)
        assert orientation_report["orientation"] == 1
        assert orientation_report["orientation_present"] is True

        recursive = run(binary, "batch", samples, "--recursive", "--optimize",
                        "--overwrite", "--json")
        assert recursive.returncode == 0, (recursive.stdout, recursive.stderr)
        report = json.loads(recursive.stdout)
        assert (report["total"], report["succeeded"]) == (3, 3)
        assert (samples / "JPEGTool_Output" / "album" / "nested.jpe").is_file()
        if directory_link_created:
            assert not (samples / "JPEGTool_Output" / "album-link" /
                        "only-through-link.jpg").exists()
        assert before == [digest(path) for path in originals]
        custom_output = root / "custom recursive output"
        custom_recursive = run(binary, "batch", samples, "--recursive",
                               "--output-dir", custom_output, "--optimize",
                               "--json")
        assert custom_recursive.returncode == 0, custom_recursive.stderr
        assert (custom_output / "album" / "nested.jpe").is_file()
        empty = root / "empty"
        empty.mkdir()
        empty_result = run(binary, "batch", empty, "--optimize", "--json")
        assert empty_result.returncode == 2
        assert json.loads(empty_result.stdout)["status"] == "error"

        repeated = run(binary, "batch", samples, "--recursive", "--optimize",
                        "--json")
        assert repeated.returncode == 0, repeated.stderr
        repeated_report = json.loads(repeated.stdout)
        assert repeated_report["skipped"] == 3
        assert repeated_report["succeeded"] == 0

        invalid = samples / "broken.jpg"
        invalid.write_bytes(b"not a JPEG")
        grayscale = make_grayscale_fixture(cjpeg, root)
        missing = samples / "missing.jpg"
        after_failure = samples / "after.jpg"
        shutil.copyfile(first, after_failure)
        failed = run(binary, "batch", invalid, grayscale, missing, after_failure,
                     "--optimize", "--json")
        assert failed.returncode == 1, (
            failed.returncode, failed.stdout, failed.stderr)
        failed_report = json.loads(failed.stdout)
        assert (failed_report["failed"], failed_report["succeeded"]) == (3, 1)
        assert any(item["exit_code"] == 3 for item in failed_report["items"])
        assert (samples / "JPEGTool_Output" / after_failure.name).is_file()

        info = run(binary, "batch", copied_first, "--info", "--json")
        assert info.returncode == 0, info.stderr
        assert json.loads(info.stdout)["items"][0]["status"] == "succeeded"
        info_text = run(binary, "batch", copied_first, "--info")
        assert info_text.returncode == 0, info_text.stderr
        assert "Input size:" not in info_text.stdout
        info_directory = root / "info only"
        info_directory.mkdir()
        shutil.copyfile(sample, info_directory / "only.jpg")
        info_folder = run(binary, "batch", info_directory, "--info", "--json")
        assert info_folder.returncode == 0, info_folder.stderr
        assert not (info_directory / "JPEGTool_Output").exists()

        text_directory = root / "text output"
        text_directory.mkdir()
        shutil.copyfile(sample, text_directory / "one.jpg")
        text_result = run(binary, "batch", text_directory, "--optimize")
        assert text_result.returncode == 0, text_result.stderr
        assert "Batch summary" in text_result.stdout
        assert "[1/1] succeeded" in text_result.stderr

        loose_image = root / "loose.jpg"
        mixed_directory = root / "mixed input"
        mixed_directory.mkdir()
        shutil.copyfile(sample, loose_image)
        shutil.copyfile(sample, mixed_directory / "inside.jpg")
        mixed = run(binary, "batch", mixed_directory, loose_image,
                    "--optimize", "--json")
        assert mixed.returncode == 0, mixed.stderr
        assert json.loads(mixed.stdout)["succeeded"] == 2

        unusual_extension = root / "JPEG data.bin"
        shutil.copyfile(sample, unusual_extension)
        explicit_unusual = run(binary, "batch", unusual_extension,
                               "--optimize", "--json")
        assert explicit_unusual.returncode == 0, explicit_unusual.stderr
        assert json.loads(explicit_unusual.stdout)["succeeded"] == 1

        occupied_output = root / "output is a file"
        occupied_output.write_text("occupied", encoding="utf-8")
        unavailable_output = run(
            binary, "batch", copied_first, "--output-dir",
            occupied_output, "--optimize", "--json",
        )
        assert unavailable_output.returncode == 5
        assert json.loads(unavailable_output.stdout)["status"] == "error"

        log_conflict_input = samples / "log conflict.jpg"
        shutil.copyfile(sample, log_conflict_input)
        planned_log_path = samples / "JPEGTool_Output" / log_conflict_input.name
        log_output_conflict = run(
            binary, "batch", log_conflict_input, "--optimize", "--json",
            "--log-file", planned_log_path,
        )
        assert log_output_conflict.returncode == 5
        assert not planned_log_path.exists()

        large_sample = make_fixture(cjpeg, root, "large", size=2048)
        large_input = root / "large input.jpg"
        small_input = root / "small input.jpg"
        shutil.copyfile(large_sample, large_input)
        shutil.copyfile(sample, small_input)
        limited = run(binary, "batch", large_input, small_input, "--optimize",
                      "--memory-limit", "2", "--json")
        assert limited.returncode == 1, limited.stderr
        limited_report = json.loads(limited.stdout)
        assert (limited_report["failed"], limited_report["succeeded"]) == (1, 1), limited_report

        verify_parallel_jobs(binary, root, first, second, large_input)

        relative_directory = root / "relative input"
        relative_directory.mkdir()
        relative_image = relative_directory / "bare.jpg"
        shutil.copyfile(sample, relative_image)
        relative_result = run(binary, "batch", relative_image.name, "--optimize",
                              "--json", cwd=relative_directory)
        assert relative_result.returncode == 0, relative_result.stderr
        assert (relative_directory / "JPEGTool_Output" / relative_image.name).is_file()

        converted = samples / "already-420.jpg"
        converted_result = run(binary, copied_first, "--subsampling", "420",
                               "--output", converted, "--chroma-quality", "100",
                               "--json")
        assert converted_result.returncode == 0, converted_result.stderr
        batch_420_output = root / "batch 420"
        batch_420_result = run(
            binary, "batch", copied_first, "--subsampling", "420",
            "--chroma-quality", "100", "--output-dir", batch_420_output,
            "--json",
        )
        assert batch_420_result.returncode == 0, batch_420_result.stderr
        assert json.loads(batch_420_result.stdout)["succeeded"] == 1
        downsample_comparison = run(
            binary, converted, "--compare",
            batch_420_output / copied_first.name, "--json",
        )
        assert downsample_comparison.returncode == 0, downsample_comparison.stderr
        assert all(component["differing_coefficient_count"] == 0
                   for component in
                   json.loads(downsample_comparison.stdout)["components"])
        already_420 = run(binary, "batch", converted, "--subsampling", "420",
                          "--json")
        assert already_420.returncode == 0, already_420.stderr
        assert json.loads(already_420.stdout)["skipped"] == 1
        combined = run(binary, "batch", converted, "--subsampling", "420",
                       "--optimize", "--json")
        assert combined.returncode == 0, combined.stderr
        assert json.loads(combined.stdout)["succeeded"] == 1
        analyzed = run(binary, "batch", converted, "--subsampling", "420",
                       "--analyze-quality", "--overwrite", "--json")
        assert analyzed.returncode == 0, analyzed.stderr
        analyzed_item = json.loads(analyzed.stdout)["items"][0]
        assert analyzed_item["status"] == "succeeded"
        assert analyzed_item["report"]["quality_analysis"] is not None
        encoding = run(binary, "batch", converted, "--subsampling", "420",
                       "--encoding", "progressive", "--overwrite", "--json")
        assert encoding.returncode == 0, encoding.stderr
        assert json.loads(encoding.stdout)["succeeded"] == 1
        encoded_info = run(binary, samples / "JPEGTool_Output" / "already-420.jpg",
                           "--info", "--json")
        assert json.loads(encoded_info.stdout)["encoding"] == "progressive"
        encoding_only = run(binary, "batch", converted, "--encoding",
                            "progressive", "--json")
        assert encoding_only.returncode == 2

        hash_before_log_conflict = digest(copied_first)
        log_conflict = run(binary, "batch", copied_first, "--optimize",
                           "--log-file", copied_first, "--json")
        assert log_conflict.returncode == 5
        assert digest(copied_first) == hash_before_log_conflict

        log_alias = root / "log hardlink.txt"
        log_alias.hardlink_to(copied_first)
        linked_log = run(binary, "batch", copied_first, "--optimize",
                         "--log-file", log_alias, "--json")
        assert linked_log.returncode == 5
        assert digest(copied_first) == hash_before_log_conflict

        left = root / "left"
        right = root / "right"
        left.mkdir()
        right.mkdir()
        same_name_left = left / "same.jpg"
        same_name_right = right / "same.jpg"
        shutil.copyfile(first, same_name_left)
        shutil.copyfile(second, same_name_right)
        output = root / "shared output"
        conflict = run(binary, "batch", left, right, "--output-dir", output,
                       "--optimize", "--jobs", "2", "--json")
        assert conflict.returncode == 1
        conflict_report = json.loads(conflict.stdout)
        assert conflict_report["failed"] == 2
        assert conflict_report["saved_percent"] is None
        assert not (output / "same.jpg").exists()

        invalid_output = run(binary, "batch", copied_first, "--optimize",
                             "--output", root / "single-output.jpg", "--json")
        assert invalid_output.returncode == 2
        assert json.loads(invalid_output.stdout)["status"] == "error"
        invalid_memory = run(binary, "batch", copied_first, "--optimize",
                             "--memory-limit", "0", "--json")
        assert invalid_memory.returncode == 2
        assert json.loads(invalid_memory.stdout)["status"] == "error"
        invalid_verify = run(binary, "batch", copied_first, "--optimize",
                             "--verify", "--no-verify", "--json")
        assert invalid_verify.returncode == 2
        assert json.loads(invalid_verify.stdout)["status"] == "error"

        hardlink_output = root / "hardlink outputs"
        hardlink_output.mkdir()
        try:
            (hardlink_output / copied_first.name).hardlink_to(copied_first)
        except OSError:
            pass
        else:
            protected = run(binary, "batch", copied_first, "--output-dir",
                            hardlink_output, "--overwrite", "--optimize",
                            "--json")
            assert protected.returncode == 1
            assert digest(copied_first) == hash_before_log_conflict


def verify_parallel_jobs(binary, root, first, second, large_input):
    bad = root / "bad parallel input.jpg"
    bad.write_bytes(b"not a JPEG")
    mib = 1024 * 1024
    originals = {path: digest(path) for path in (first, second, bad, large_input)}
    serial_output = root / "jobs serial"
    serial = run(binary, "batch", first, second, bad, "--optimize",
                 "--output-dir", serial_output, "--json")
    assert serial.returncode == 1, (serial.stdout, serial.stderr)
    serial_report = json.loads(serial.stdout)
    assert serial_report["requested_jobs"] == serial_report["effective_jobs"] == 1

    parallel_output = root / "jobs parallel"
    parallel = run(binary, "batch", first, second, bad, "--optimize", "--json",
                   "--jobs", "2", "--memory-limit", "17",
                   "--output-dir", parallel_output)
    assert parallel.returncode == 1, (parallel.stdout, parallel.stderr)
    report = json.loads(parallel.stdout)
    assert report["requested_jobs"] == 2
    assert 1 <= report["effective_jobs"] <= 2
    assert report["batch_memory_budget_bytes"] == 17 * mib
    assert report["per_worker_memory_limit_bytes"] == (
        17 // report["effective_jobs"] * mib
    )
    assert (report["succeeded"], report["failed"]) == (2, 1)
    assert [(item["input"], item["status"]) for item in report["items"]] == [
        (item["input"], item["status"]) for item in serial_report["items"]
    ]
    for source in (first, second):
        assert (parallel_output / source.name).read_bytes() == (
            serial_output / source.name
        ).read_bytes()
    assert not (parallel_output / bad.name).exists()

    inspection = run(binary, "batch", first, second, "--info", "--jobs", "2",
                     "--json")
    assert inspection.returncode == 0, (inspection.stdout, inspection.stderr)
    inspection_report = json.loads(inspection.stdout)
    assert inspection_report["batch_memory_budget_bytes"] > 0
    assert inspection_report["succeeded"] == 2
    assert all(item["report"]["mode"] == "info"
               for item in inspection_report["items"])

    one_input = run(binary, "batch", first, "--info", "--jobs", "1000",
                    "--memory-limit", "8", "--json")
    assert one_input.returncode == 0, (one_input.stdout, one_input.stderr)
    one_report = json.loads(one_input.stdout)
    assert (one_report["requested_jobs"], one_report["effective_jobs"]) == (1000, 1)
    assert one_report["per_worker_memory_limit_bytes"] == 8 * mib

    constrained = run(
        binary, "batch", large_input, first, "--optimize", "--json",
        "--jobs", "2", "--memory-limit", "4", "--output-dir", root / "jobs limited",
    )
    assert constrained.returncode == 1, (constrained.stdout, constrained.stderr)
    constrained_report = json.loads(constrained.stdout)
    assert constrained_report["batch_memory_budget_bytes"] == 4 * mib
    assert 1 <= constrained_report["effective_jobs"] <= 2
    assert constrained_report["per_worker_memory_limit_bytes"] == (
        4 // constrained_report["effective_jobs"] * mib
    )
    assert constrained_report["per_worker_memory_limit_bytes"] == 2 * mib
    assert (constrained_report["succeeded"], constrained_report["failed"]) == (1, 1)
    assert not (root / "jobs limited" / large_input.name).exists()

    for invalid_jobs in ("0", "-1", "2.5"):
        invalid = run(binary, "batch", first, "--info", "--jobs", invalid_jobs,
                      "--json")
        assert invalid.returncode == 2, (invalid.stdout, invalid.stderr)
        assert json.loads(invalid.stdout)["status"] == "error"

    single = run(binary, first, "--info", "--jobs", "2")
    assert single.returncode == 2, (single.stdout, single.stderr)
    assert all(digest(path) == before for path, before in originals.items())


if __name__ == "__main__":
    main()
