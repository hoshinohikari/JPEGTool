# JPEGTool

[简体中文](README.zh-CN.md)

JPEGTool is a Windows x64 command-line tool for JPEG coefficient-preserving transforms, optimization, and chroma subsampling.

## Usage

Extract the Windows x64 portable package and open PowerShell in that directory. Running JPEGTool requires a CPU with AVX2 support. Keep `jpegtool.exe` and the packaged DLLs in the same directory.

Inspect a JPEG without creating an output file:

```powershell
.\jpegtool.exe "D:\Photos\photo.jpg" --info
```

Convert a 4:4:4 JPEG to 4:2:0. The default uses the Lanczos3 filter and automatic chroma quantization:

```powershell
.\jpegtool.exe "D:\Photos\photo.jpg" --subsampling 420
```

When `-o` is omitted, the output is saved beside the input with a name such as `photo_420.jpg`. The output may be larger than the original. Conversion preserves the effective luminance quantized coefficients and their quantization table. Chroma subsampling loses some color information.

Specify an output path, fixed chroma quality, and filter:

```powershell
.\jpegtool.exe "D:\Photos\photo.jpg" --subsampling 420 --chroma-quality 100 --filter box -o "D:\Photos\photo_420.jpg"
```

`--chroma-quality` accepts `auto` or a value from 1 to 100. Quality 100 uses an all-ones chroma quantization table. The available filters are `lanczos3` and `box`.

Apply a direction transform or optimize the JPEG:

```powershell
# Rotate 90 degrees clockwise; 180 and 270 are also supported
.\jpegtool.exe "D:\Photos\photo.jpg" --rotate 90

# Apply the EXIF display orientation
.\jpegtool.exe "D:\Photos\photo.jpg" --auto-orient

# Rotate and convert chroma in one operation
.\jpegtool.exe "D:\Photos\photo.jpg" --rotate 90 --subsampling 420

# Optimize entropy coding while preserving sampling and effective coefficients
.\jpegtool.exe "D:\Photos\photo.jpg" --optimize
```

Direction operations use the display orientation by default. Specify `--orientation stored` to use the stored image orientation. Use `--flip horizontal` or `--flip vertical` to mirror the image. JPEGTool reports an error if the image dimensions do not permit a perfect transform.

Process multiple photos with one command:

```powershell
# Scan one directory level and write results under JPEGTool_Output
.\jpegtool.exe batch "D:\Photos" --subsampling 420

# Include subdirectories and preserve their relative paths
.\jpegtool.exe batch "D:\Photos" --recursive --optimize

# Mix directories and individual files, select an output root, and get JSON
.\jpegtool.exe batch "D:\Photos" "E:\Other\photo.jpg" --output-dir "F:\Processed" --optimize --json

# Inspect a whole folder without creating image outputs
.\jpegtool.exe batch "D:\Photos" --info
```

Batch scanning recognizes `.jpg`, `.jpeg`, `.jpe`, and `.jfif` without regard to case. Explicit file paths are read regardless of extension. The default output root is a `JPEGTool_Output` folder next to each input root. Existing output files are skipped. Use `--overwrite` to replace them. Batch originals remain protected, including when an output path or hard link refers to an input. A failed file is reported and later files continue. The command returns 1 if any file failed, 2 for invalid arguments or an empty scan, and 5 when batch initialization fails. JSON progress is written to standard error and one summary document is written to standard output.

When only `--subsampling 420` is requested, files that already use 4:2:0 are skipped. When another operation is also requested, JPEGTool performs that operation without attempting a second chroma downsampling.

Batch mode processes one photo at a time by default. Set `--jobs` to a positive integer to allow multiple photos to run at once. In batch mode, `--memory-limit` sets the total estimated image processing budget in MiB.

```powershell
.\jpegtool.exe batch "D:\Photos" --recursive --subsampling 420 --jobs 4 --memory-limit 8192
```

With `--jobs` greater than 1 and no explicit limit, JPEGTool uses half of the available physical memory at startup, rounded down to whole MiB. The budget applies to JPEG processing estimates. Actual process memory also includes overhead such as worker threads, logs, and reports.

JPEGTool divides the budget evenly among the workers it starts. For example, four workers share an 8192 MiB budget at 2048 MiB each. The effective worker count is capped by the number of actionable photos, available logical CPUs, and whole MiB in the budget. If a photo exceeds its worker's share, that photo fails and the batch continues. Lower `--jobs` or raise the total budget to give large photos more room. The JSON summary includes `requested_jobs`, `effective_jobs`, `batch_memory_budget_bytes`, and `per_worker_memory_limit_bytes`.

Compare images and inspect diagnostics:

```powershell
# Compare effective coefficients, quantization tables, and ICC profiles
.\jpegtool.exe "D:\Photos\original.jpg" --compare "D:\Photos\result.jpg"

# Include quality analysis after conversion
.\jpegtool.exe "D:\Photos\photo.jpg" --subsampling 420 --analyze-quality

# Produce a machine-readable report and detailed diagnostics
.\jpegtool.exe "D:\Photos\photo.jpg" --info --json --verbose

.\jpegtool.exe --help
```

`--json` writes JSON to standard output, and `--verbose` writes detailed diagnostics to standard error. Use `--memory-limit 2048` to set a 2048 MiB memory budget.

Output is read back and verified by default. Existing targets are protected unless `--overwrite` is specified, and the input file remains protected. Use `--no-verify` to skip readback verification. JPEGTool preserves photo metadata where possible, so output may still contain GPS and other personal information.

Supported inputs are 8-bit, three-component YCbCr, Huffman-encoded baseline or progressive JPEGs with 4:4:4 or 4:2:0 sampling. Only 4:4:4 inputs can be converted to 4:2:0. MPF multi-picture containers and other unsupported formats are rejected. Use `--verbose` for detailed diagnostics.

## Requirements

- Windows x64
- Visual Studio 2022 or Visual Studio 2026 with the MSVC C++ workload
- CMake 3.21 or newer for the Visual Studio 2022 presets. The Visual Studio 2026 presets require a CMake release that supports that generator.
- vcpkg, with `VCPKG_ROOT` set
- Python 3 for the test suite and independent reference work
- A CPU that supports AVX2

## Configure, build and test

List available presets with `cmake --list-presets`. The presets ending in `-vs17` use Visual Studio 2022. The default presets use Visual Studio 2026.

```powershell
cmake --preset windows-tests-vs18
cmake --build --preset debug
ctest --preset debug

cmake --build --preset release
ctest --preset release
```

The test configuration enables the vcpkg `tests` feature, which installs GoogleTest and the libjpeg-turbo tools used as a reference. A runtime-only preset installs neither:

```powershell
cmake --preset windows-runtime-vs18
cmake --build --preset runtime-release
```

Replace `vs18` with `vs17` to use the Visual Studio 2022 presets.

Build output and the manifest-mode vcpkg installation live under `out/`, which is ignored by Git.

## Package a Conan Release build

Install the Release dependencies with the current `conanfile.py` to generate
`jpegtool-conan-packages.json`, then configure and build with the matching
Conan toolchain. The default generators directory is
`build/Windows/build/generators`.

```powershell
conan install . --output-folder=build/Windows --build=missing --settings=build_type=Release
cmake -S . -B build/conan-release -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$PWD/build/Windows/build/generators/conan_toolchain.cmake" `
  -DJPEGTOOL_BUILD_TESTS=OFF
cmake --build build/conan-release --config Release
./tools/package-portable.ps1 -BuildDirectory build/conan-release
```

If Conan used a different output folder, pass its generators directory with
`-ConanGeneratorsDirectory`. The script scans the executable's runtime
dependencies, collects the matching MSVC/OpenMP redistributables and Conan
package licenses, and writes the ZIP and checksums under `out/release/`.

## Optional quality analysis

Quality analysis is off by default and runs after a successful publish. It reports ICC-aware Delta E 00, RGB and Y/Cb/Cr PSNR, chroma overshoot, worst local regions, a Q100 reference, and separate chroma quantization metrics. It does not affect table selection or publication.

```powershell
jpegtool input.jpg -o output.jpg --subsampling 420 --analyze-quality --json
jpegtool input-444.jpg --filter-experiment --json
```

`--filter-experiment` is a standalone no-output mode for 4:4:4 JPEGs. It compares six Q100 filters plus Lanczos3 mirror-edge and anti-ringing variants. The reproducible synthetic and read-only photo harness is `reference/benchmarks/chroma_filter_experiment.py`.
