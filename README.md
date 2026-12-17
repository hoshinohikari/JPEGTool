# JPEGTool

JPEGTool is a Windows x64 JPEG coefficient processing project. The current build establishes the C++23 core library, command-line shell, vcpkg dependency manifest and test entry points.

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

## Optional quality analysis

Quality analysis is off by default and runs after a successful publish. It reports ICC-aware Delta E 00, RGB and Y/Cb/Cr PSNR, chroma overshoot, worst local regions, a Q100 reference, and separate chroma quantization metrics. It does not affect table selection or publication.

```powershell
jpegtool input.jpg -o output.jpg --subsampling 420 --analyze-quality --json
jpegtool input-444.jpg --filter-experiment --json
```

`--filter-experiment` is a standalone no-output mode for 4:4:4 JPEGs. It compares six Q100 filters plus Lanczos3 mirror-edge and anti-ringing variants. The reproducible synthetic and read-only photo harness is `reference/benchmarks/chroma_filter_experiment.py`.
