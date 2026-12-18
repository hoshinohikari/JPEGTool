# JPEGTool

[English](README.md)

JPEGTool 是一个 Windows x64 命令行工具，支持在 JPEG 系数层面进行方向变换、优化编码和色度降采样。

## 使用说明

解压 Windows x64 便携包后，在该目录打开 PowerShell。运行时需要支持 AVX2 的 CPU，`jpegtool.exe` 和包内 DLL 应放在同一目录。

查看 JPEG 信息，不生成新文件：

```powershell
.\jpegtool.exe "D:\Photos\photo.jpg" --info
```

将 4:4:4 JPEG 转换为 4:2:0，默认使用 Lanczos3 滤波和自动色度量化：

```powershell
.\jpegtool.exe "D:\Photos\photo.jpg" --subsampling 420
```

省略 `-o` 时，输出保存在输入文件所在目录，文件名例如 `photo_420.jpg`。输出可能比原图大。转换时保留亮度的有效量化系数和量化表，色度降采样会损失部分色彩信息。

指定输出路径、固定色度质量及滤波器：

```powershell
.\jpegtool.exe "D:\Photos\photo.jpg" --subsampling 420 --chroma-quality 100 --filter box -o "D:\Photos\photo_420.jpg"
```

`--chroma-quality` 支持 `auto` 或 1–100。100 使用全 1 色度量化表。可用滤波器为 `lanczos3` 和 `box`。

方向变换和无损优化：

```powershell
# 顺时针旋转 90°，也可使用 180 或 270
.\jpegtool.exe "D:\Photos\photo.jpg" --rotate 90

# 根据 EXIF 显示方向自动纠正
.\jpegtool.exe "D:\Photos\photo.jpg" --auto-orient

# 同时旋转并转换色度
.\jpegtool.exe "D:\Photos\photo.jpg" --rotate 90 --subsampling 420

# 优化熵编码，保持采样与有效量化系数
.\jpegtool.exe "D:\Photos\photo.jpg" --optimize
```

方向操作默认以显示方向为参考。需要以文件存储方向为参考时，可指定 `--orientation stored`。水平或垂直镜像使用 `--flip horizontal` 或 `--flip vertical`。不能完美变换的尺寸会报错。

比较和诊断：

```powershell
# 比较有效系数、量化表和 ICC
.\jpegtool.exe "D:\Photos\original.jpg" --compare "D:\Photos\result.jpg"

# 转换后附加画质分析
.\jpegtool.exe "D:\Photos\photo.jpg" --subsampling 420 --analyze-quality

# 机器可读报告与详细诊断
.\jpegtool.exe "D:\Photos\photo.jpg" --info --json --verbose

.\jpegtool.exe --help
```

`--json` 将 JSON 写入标准输出，`--verbose` 将详细诊断写入标准错误。可用 `--memory-limit 2048` 指定 2048 MiB 的内存预算。

输出默认经过回读验证，已有目标默认不会被覆盖。可显式使用 `--overwrite` 替换已有目标，输入文件始终受保护。`--no-verify` 可跳过回读验证。照片元数据尽可能保留，结果可能仍包含 GPS 等个人信息。

当前支持 8 位、三分量 YCbCr、Huffman 编码的基线或渐进式 4:4:4 和 4:2:0 JPEG。只有 4:4:4 可请求转换为 4:2:0；MPF 多图容器等不受支持。有关错误原因可运行 `--verbose`。

## 构建要求

- Windows x64
- 安装 MSVC C++ 工作负载的 Visual Studio 2022 或 Visual Studio 2026
- Visual Studio 2022 预设需要 CMake 3.21 或更高版本；Visual Studio 2026 预设需要支持该生成器的 CMake 版本
- vcpkg，并设置 `VCPKG_ROOT`
- 用于测试套件和独立参考计算的 Python 3
- 支持 AVX2 的 CPU

## 配置、构建和测试

使用 `cmake --list-presets` 查看可用预设。以 `-vs17` 结尾的预设使用 Visual Studio 2022，默认预设使用 Visual Studio 2026。

```powershell
cmake --preset windows-tests-vs18
cmake --build --preset debug
ctest --preset debug

cmake --build --preset release
ctest --preset release
```

测试配置启用 vcpkg 的 `tests` 功能，安装 GoogleTest 和作为参考工具的 libjpeg-turbo 工具。仅运行时预设不安装这两项：

```powershell
cmake --preset windows-runtime-vs18
cmake --build --preset runtime-release
```

使用 Visual Studio 2022 时，将 `vs18` 替换为 `vs17`。构建输出和 vcpkg 清单模式安装目录位于 Git 忽略的 `out/` 下。

## 打包 Conan Release 构建

使用当前 `conanfile.py` 安装 Release 依赖，生成 `jpegtool-conan-packages.json`，然后使用对应的 Conan 工具链配置和构建。默认生成器目录是 `build/Windows/build/generators`。

```powershell
conan install . --output-folder=build/Windows --build=missing --settings=build_type=Release
cmake -S . -B build/conan-release -G "Visual Studio 18 2026" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$PWD/build/Windows/build/generators/conan_toolchain.cmake" `
  -DJPEGTOOL_BUILD_TESTS=OFF
cmake --build build/conan-release --config Release
./tools/package-portable.ps1 -BuildDirectory build/conan-release
```

如果 Conan 使用了其他输出目录，可通过 `-ConanGeneratorsDirectory` 指定其生成器目录。脚本会扫描可执行文件的运行依赖，收集匹配的 MSVC/OpenMP 可再分发文件和 Conan 包许可证，并将 ZIP 与校验值写入 `out/release/`。

## 可选画质分析

画质分析默认关闭，在成功发布后运行。它报告考虑 ICC 的 ΔE00、RGB 和 Y/Cb/Cr PSNR、色度过冲、最差局部区域、Q100 参考及单独的色度量化误差。分析不影响选表或发布。

```powershell
jpegtool input.jpg -o output.jpg --subsampling 420 --analyze-quality --json
jpegtool input-444.jpg --filter-experiment --json
```

`--filter-experiment` 是针对 4:4:4 JPEG 的独立无输出模式。它比较六种 Q100 滤波器，以及 Lanczos3 镜像边界和抗振铃变体。可复现的合成样片与只读照片实验脚本位于 `reference/benchmarks/chroma_filter_experiment.py`。
