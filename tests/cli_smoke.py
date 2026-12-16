import json
import subprocess
import sys


def run(binary, *arguments):
    return subprocess.run(
        [binary, *arguments],
        check=False,
        capture_output=True,
        text=True,
    )


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: cli_smoke.py JPEGTOOL_EXECUTABLE")

    binary = sys.argv[1]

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
    assert "--version" in help_result.stdout, help_result.stdout
    assert "--json" in help_result.stdout, help_result.stdout


if __name__ == "__main__":
    main()
