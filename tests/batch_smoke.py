import hashlib
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile


def run(binary, *arguments):
    return subprocess.run(
        [str(binary), *map(str, arguments)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        check=False,
    )


def digest(path):
    return hashlib.sha256(path.read_bytes()).digest()


def make_fixture(cjpeg, directory):
    ppm = directory / "source.ppm"
    jpeg = directory / "source.jpg"
    width = height = 32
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


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: batch_smoke.py JPEGTOOL_EXECUTABLE CJPEG_EXECUTABLE")
    binary = pathlib.Path(sys.argv[1]).resolve()
    cjpeg = pathlib.Path(sys.argv[2]).resolve()
    help_result = run(binary, "batch", "--help")
    assert help_result.returncode == 0, help_result.stderr
    assert "--recursive" in help_result.stdout
    assert "--output-dir" in help_result.stdout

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
        try:
            (samples / "album-link").symlink_to(nested, target_is_directory=True)
        except OSError:
            pass
        (samples / "ignore.txt").write_text("not a JPEG", encoding="utf-8")
        originals = [copied_first, copied_second, nested_image]
        before = [digest(path) for path in originals]

        shallow = run(binary, "batch", samples, "--optimize", "--json")
        assert shallow.returncode == 0, (shallow.stdout, shallow.stderr)
        report = json.loads(shallow.stdout)
        assert (report["total"], report["succeeded"], report["failed"]) == (2, 2, 0)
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

        recursive = run(binary, "batch", samples, "--recursive", "--optimize",
                        "--overwrite", "--json")
        assert recursive.returncode == 0, (recursive.stdout, recursive.stderr)
        report = json.loads(recursive.stdout)
        assert (report["total"], report["succeeded"]) == (3, 3)
        assert (samples / "JPEGTool_Output" / "album" / "nested.jpe").is_file()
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
        after_failure = samples / "after.jpg"
        shutil.copyfile(first, after_failure)
        failed = run(binary, "batch", invalid, after_failure, "--optimize", "--json")
        assert failed.returncode == 1, (
            failed.returncode, failed.stdout, failed.stderr)
        failed_report = json.loads(failed.stdout)
        assert (failed_report["failed"], failed_report["succeeded"]) == (1, 1)
        assert any(item["exit_code"] == 3 for item in failed_report["items"])
        assert (samples / "JPEGTool_Output" / after_failure.name).is_file()

        info = run(binary, "batch", copied_first, "--info", "--json")
        assert info.returncode == 0, info.stderr
        assert json.loads(info.stdout)["items"][0]["status"] == "succeeded"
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

        converted = samples / "already-420.jpg"
        converted_result = run(binary, copied_first, "--subsampling", "420",
                               "--output", converted, "--chroma-quality", "100",
                               "--json")
        assert converted_result.returncode == 0, converted_result.stderr
        already_420 = run(binary, "batch", converted, "--subsampling", "420",
                          "--json")
        assert already_420.returncode == 0, already_420.stderr
        assert json.loads(already_420.stdout)["skipped"] == 1
        combined = run(binary, "batch", converted, "--subsampling", "420",
                       "--optimize", "--json")
        assert combined.returncode == 0, combined.stderr
        assert json.loads(combined.stdout)["succeeded"] == 1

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
                       "--optimize", "--json")
        assert conflict.returncode == 1
        conflict_report = json.loads(conflict.stdout)
        assert conflict_report["failed"] == 2
        assert not (output / "same.jpg").exists()

        invalid_output = run(binary, "batch", copied_first, "--optimize",
                             "--output", root / "single-output.jpg", "--json")
        assert invalid_output.returncode == 2
        assert json.loads(invalid_output.stdout)["status"] == "error"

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


if __name__ == "__main__":
    main()
