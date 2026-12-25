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

一次处理多张照片：

```powershell
# 扫描当前目录层级，结果写入 JPEGTool_Output
.\jpegtool.exe batch "D:\Photos" --subsampling 420

# 同时扫描子目录，并保留相对目录结构
.\jpegtool.exe batch "D:\Photos" --recursive --optimize

# 混合目录和单张照片，指定输出根目录并生成 JSON
.\jpegtool.exe batch "D:\Photos" "E:\Other\photo.jpg" --output-dir "F:\Processed" --optimize --json

# 检查整个目录，不生成图像文件
.\jpegtool.exe batch "D:\Photos" --info
```

目录扫描按大小写不敏感方式识别 `.jpg`、`.jpeg`、`.jpe` 和 `.jfif`。显式指定的文件会按内容读取，不受扩展名限制。默认在每个输入根目录旁创建 `JPEGTool_Output`。已有输出会跳过，使用 `--overwrite` 可重新生成。批次中的全部原图都会受到保护，输出路径或硬链接指向原图时也会拒绝处理。单张失败后会继续处理后续照片。只要有照片失败，退出码为 1；参数错误或扫描结果为空时为 2；批次初始化失败时为 5。JSON 模式将进度写入标准错误，并在标准输出写入一份汇总文档。

只请求 `--subsampling 420` 时，已使用 4:2:0 的照片会跳过。如果还请求了其他操作，JPEGTool 会执行这些操作，并跳过重复的色度降采样。

批处理默认逐张执行。`--jobs` 接受正整数，用于指定最多同时处理多少张照片。批处理的 `--memory-limit` 以 MiB 为单位，设定整批同时处理照片的总估算内存预算。

```powershell
.\jpegtool.exe batch "D:\Photos" --recursive --subsampling 420 --jobs 4 --memory-limit 8192
```

指定 `--jobs` 大于 1 且省略内存上限时，JPEGTool 使用批处理启动时可用物理内存的一半，向下取整到 MiB。预算约束的是 JPEG 处理的估算内存。实际进程内存还包括线程、日志和报告等开销。

总预算由实际启动的工作线程均分。例如 4 个线程共享 8192 MiB 时，每个线程有 2048 MiB。实际线程数受可处理照片数量、可用逻辑 CPU 数量和总预算的整 MiB 数限制。某张照片超出工作线程的份额时，该照片标记为失败，批处理继续。可以减少 `--jobs` 或提高总预算，给大图留出更多内存。JSON 汇总字段为 `requested_jobs`、`effective_jobs`、`batch_memory_budget_bytes` 和 `per_worker_memory_limit_bytes`。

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
