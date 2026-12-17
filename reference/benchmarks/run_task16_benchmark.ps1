[CmdletBinding()]
param(
    [string]$CliPath,
    [string]$CjpegPath,
    [string]$JpegtranPath,
    [string]$CmakePath,
    [string]$PythonPath = "python",
    [string[]]$Sizes = @("1920x1080", "6000x4000", "7952x5304", "9504x6336", "11648x8736"),
    [string[]]$Operations = @("transpose", "fixed_q100", "auto", "combined_transpose_auto"),
    [int]$Runs = 3,
    [int]$Warmups = 1,
    [int]$MemoryLimitMiB = 0,
    [long]$MaxPixels = 50000000,
    [string]$SamplePath,
    [string]$ReportDirectory,
    [switch]$SkipFailureProbes,
    [switch]$SkipCompatibility,
    [switch]$AllowLargeInput
)

$ErrorActionPreference = "Stop"

$freePhysicalMemoryMiBAtStart = $null
try {
    $operatingSystem = Get-CimInstance Win32_OperatingSystem
    $freePhysicalMemoryMiBAtStart = [Math]::Round($operatingSystem.FreePhysicalMemory / 1024, 0)
} catch { }

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "../..")).Path
if (-not $CliPath) { $CliPath = Join-Path $repoRoot "out/build/tests-vs18/Release/jpegtool.exe" }
if (-not $CjpegPath) { $CjpegPath = "E:/Code/vcpkg/packages/libjpeg-turbo_x64-windows/tools/libjpeg-turbo/cjpeg.exe" }
if (-not $JpegtranPath) { $JpegtranPath = "E:/Code/vcpkg/packages/libjpeg-turbo_x64-windows/tools/libjpeg-turbo/jpegtran.exe" }
if (-not $CmakePath) { $CmakePath = "D:/Program Files/Microsoft Visual Studio/18/Insiders/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe" }
if (-not $ReportDirectory) { $ReportDirectory = Join-Path $repoRoot "reference/benchmarks/results/task16" }
$CliPath = (Resolve-Path $CliPath).Path
$CjpegPath = (Resolve-Path $CjpegPath).Path
$JpegtranPath = (Resolve-Path $JpegtranPath).Path
$CmakePath = if (Test-Path $CmakePath) { (Resolve-Path $CmakePath).Path } else { $null }
$ReportDirectory = [IO.Path]::GetFullPath($ReportDirectory)

if ($Runs -lt 1) { throw "Runs must be at least 1." }
if ($Warmups -lt 0) { throw "Warmups cannot be negative." }
if ($MemoryLimitMiB -lt 0) { throw "MemoryLimitMiB cannot be negative." }
if ($MaxPixels -lt 0) { throw "MaxPixels cannot be negative." }
if ($AllowLargeInput -and $MemoryLimitMiB -le 0) {
    throw "AllowLargeInput requires a positive MemoryLimitMiB safety budget."
}

function Get-Sha256Hex([string]$Path) {
    $hashStream = [System.IO.File]::OpenRead($Path)
    $shaAlgorithm = [System.Security.Cryptography.SHA256]::Create()
    try {
        $hashBytes = $shaAlgorithm.ComputeHash($hashStream)
        return [System.BitConverter]::ToString($hashBytes).Replace("-", "")
    } finally {
        $hashStream.Dispose()
        $shaAlgorithm.Dispose()
    }
}

$pythonCommand = Get-Command $PythonPath -ErrorAction Stop
$pythonExe = $pythonCommand.Source
$generatorPath = Join-Path $PSScriptRoot "generate_task16_ppm.py"
$runId = [Guid]::NewGuid().ToString("N")
$tempRoot = Join-Path ([IO.Path]::GetTempPath()) "jpegtool-task16-$runId"
New-Item -ItemType Directory -Path $tempRoot | Out-Null
New-Item -ItemType Directory -Force -Path $ReportDirectory | Out-Null

function ConvertTo-WindowsArgument([string]$Value) {
    if ($Value.Length -gt 0 -and $Value -notmatch '[\s"]') { return $Value }
    $builder = [Text.StringBuilder]::new('"')
    $slashes = 0
    foreach ($character in $Value.ToCharArray()) {
        if ($character -eq '\') { $slashes++; continue }
        if ($character -eq '"') {
            [void]$builder.Append(('\' * (2 * $slashes + 1)))
            [void]$builder.Append('"')
            $slashes = 0
            continue
        }
        if ($slashes -gt 0) { [void]$builder.Append(('\' * $slashes)); $slashes = 0 }
        [void]$builder.Append($character)
    }
    if ($slashes -gt 0) { [void]$builder.Append(('\' * (2 * $slashes))) }
    [void]$builder.Append('"')
    return $builder.ToString()
}

function Invoke-CapturedProcess {
    param(
        [string]$FilePath,
        [string[]]$ArgumentList,
        [hashtable]$Environment = @{},
        [int]$PollMilliseconds = 10
    )
    $startInfo = [Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $FilePath
    $startInfo.Arguments = (($ArgumentList | ForEach-Object { ConvertTo-WindowsArgument ([string]$_) }) -join ' ')
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    foreach ($name in $Environment.Keys) {
        if ($null -eq $Environment[$name]) { $startInfo.EnvironmentVariables.Remove([string]$name) | Out-Null }
        else { $startInfo.EnvironmentVariables[[string]$name] = [string]$Environment[$name] }
    }

    $process = [Diagnostics.Process]::new()
    $process.StartInfo = $startInfo
    if (-not $process.Start()) { throw "Failed to start $FilePath" }
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $peakWorkingSet = [long]0
    $peakThreadCount = 0
    $startCpu = [double]0
    try {
        $process.Refresh()
        $startCpu = $process.TotalProcessorTime.TotalMilliseconds
        $peakWorkingSet = [long]$process.WorkingSet64
        $peakThreadCount = $process.Threads.Count
    } catch { }
    while (-not $process.WaitForExit($PollMilliseconds)) {
        try {
            $process.Refresh()
            $workingSet = [long]$process.WorkingSet64
            if ($workingSet -gt $peakWorkingSet) { $peakWorkingSet = $workingSet }
            $threadCount = $process.Threads.Count
            if ($threadCount -gt $peakThreadCount) { $peakThreadCount = $threadCount }
        } catch { }
    }
    $process.WaitForExit()
    $clock.Stop()
    try {
        $process.Refresh()
        if ([long]$process.WorkingSet64 -gt $peakWorkingSet) { $peakWorkingSet = [long]$process.WorkingSet64 }
        if ($process.Threads.Count -gt $peakThreadCount) { $peakThreadCount = $process.Threads.Count }
        $cpuMilliseconds = [Math]::Max(0, $process.TotalProcessorTime.TotalMilliseconds - $startCpu)
    } catch { $cpuMilliseconds = $null }
    $exitCode = $process.ExitCode
    $stdout = $stdoutTask.GetAwaiter().GetResult()
    $stderr = $stderrTask.GetAwaiter().GetResult()
    $process.Dispose()
    [pscustomobject]@{
        exit_code = $exitCode
        elapsed_ms = [Math]::Round($clock.Elapsed.TotalMilliseconds, 3)
        process_cpu_ms = if ($null -eq $cpuMilliseconds) { $null } else { [Math]::Round($cpuMilliseconds, 3) }
        cpu_percent_one_core = if ($null -eq $cpuMilliseconds -or $clock.Elapsed.TotalMilliseconds -le 0) { $null } else { [Math]::Round(100 * $cpuMilliseconds / $clock.Elapsed.TotalMilliseconds, 2) }
        peak_working_set_bytes = $peakWorkingSet
        peak_process_thread_count = $peakThreadCount
        poll_interval_ms = $PollMilliseconds
        stdout = $stdout
        stderr = $stderr
    }
}

function Add-CliMemoryLimit([System.Collections.Generic.List[string]]$Arguments) {
    if ($MemoryLimitMiB -gt 0) {
        $Arguments.Add("--memory-limit")
        $Arguments.Add([string]$MemoryLimitMiB)
    }
}

function Try-ParseJson([string]$Text) {
    if ([string]::IsNullOrWhiteSpace($Text)) { return $null }
    try { return ($Text | ConvertFrom-Json) } catch { return $null }
}

function Parse-StageTimings([string]$Text) {
    $timings = [ordered]@{}
    foreach ($match in [regex]::Matches($Text, 'Stage timing: (?<stage>.*?) = (?<milliseconds>[0-9]+(?:\.[0-9]+)?) ms')) {
        $timings[$match.Groups['stage'].Value] = [double]$match.Groups['milliseconds'].Value
    }
    return $timings
}

function Redact-Diagnostics([string]$Text, [string]$InputPath = $null) {
    if ($null -eq $Text) { return $Text }
    $redacted = $Text.Replace($tempRoot, "<benchmark-temp>")
    if ($InputPath) { $redacted = $redacted.Replace($InputPath, "<local-read-only-sample>") }
    return $redacted
}

function Redact-CliReport($Report, [string]$InputPlaceholder = "<input>") {
    if ($null -eq $Report) { return $null }
    if ($Report.PSObject.Properties.Name -contains "input") { $Report.input = $InputPlaceholder }
    if ($Report.PSObject.Properties.Name -contains "output") { $Report.output = "<temp-output>" }
    return $Report
}

function Format-StageTimings($Timings) {
    if ($null -eq $Timings -or $Timings.Count -eq 0) { return "unavailable" }
    $parts = [System.Collections.Generic.List[string]]::new()
    foreach ($key in $Timings.Keys) { $parts.Add("$key=$($Timings[$key])") }
    return ($parts -join "; ")
}

function Get-WicDimensions([string]$Path) {
    try {
        Add-Type -AssemblyName PresentationCore, WindowsBase -ErrorAction Stop
        $uri = [Uri]::new((Resolve-Path $Path).Path)
        $decoder = [System.Windows.Media.Imaging.BitmapDecoder]::Create(
            $uri,
            [System.Windows.Media.Imaging.BitmapCreateOptions]::PreservePixelFormat,
            [System.Windows.Media.Imaging.BitmapCacheOption]::OnLoad)
        $frame = $decoder.Frames[0]
        return [pscustomobject]@{ width = [int]$frame.PixelWidth; height = [int]$frame.PixelHeight; decoder = "Windows Imaging Component" }
    } catch {
        return [pscustomobject]@{ width = $null; height = $null; decoder = "Windows Imaging Component"; error = $_.Exception.Message }
    }
}

function Add-Record($Record) { $script:records.Add($Record) }

$records = [System.Collections.Generic.List[object]]::new()
$fixtures = [System.Collections.Generic.List[object]]::new()
$skippedSizes = [System.Collections.Generic.List[object]]::new()
$compatibility = [System.Collections.Generic.List[object]]::new()
$failures = [System.Collections.Generic.List[object]]::new()
$threadComparisons = [System.Collections.Generic.List[object]]::new()
$results = [System.Collections.Generic.List[object]]::new()
$logicalProcessors = [Environment]::ProcessorCount
$osVersion = [Environment]::OSVersion.VersionString
$cpuName = $null
$totalMemoryMiB = $null
try {
    $computer = Get-CimInstance Win32_ComputerSystem
    $cpuName = (Get-CimInstance Win32_Processor | Select-Object -First 1 -ExpandProperty Name)
    $totalMemoryMiB = [Math]::Round($computer.TotalPhysicalMemory / 1MB, 0)
} catch { }

try {
    $cjpegVersion = Invoke-CapturedProcess -FilePath $CjpegPath -ArgumentList @("-version")
    $jpegtranVersion = Invoke-CapturedProcess -FilePath $JpegtranPath -ArgumentList @("-version")
    $cliVersion = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList @("--version")
    $cmakeVersion = if ($CmakePath) {
        $cmakeRun = Invoke-CapturedProcess -FilePath $CmakePath -ArgumentList @("--version")
        ($cmakeRun.stdout + $cmakeRun.stderr).Trim() -split '\r?\n' | Select-Object -First 1
    } else { "unavailable" }
    $cachePath = Join-Path $repoRoot "out/build/tests-vs18/CMakeCache.txt"
    $generator = "unavailable"
    if (Test-Path $cachePath) {
        $cacheText = Get-Content -Raw $cachePath
        if ($cacheText -match '(?m)^CMAKE_GENERATOR:INTERNAL=(.+)$') { $generator = $Matches[1].Trim() }
    }
    $compilerId = "unavailable"
    $compilerVersion = "unavailable"
    $compilerConfig = Get-ChildItem -Path (Join-Path $repoRoot "out/build/tests-vs18/CMakeFiles") -Recurse -File -Filter "CMakeCXXCompiler.cmake" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($compilerConfig) {
        $compilerText = Get-Content -Raw $compilerConfig.FullName
        if ($compilerText -match 'set\(CMAKE_CXX_COMPILER_ID "([^"]+)"\)') { $compilerId = $Matches[1] }
        if ($compilerText -match 'set\(CMAKE_CXX_COMPILER_VERSION "([^"]+)"\)') { $compilerVersion = $Matches[1] }
    }
    $versionInfo = [ordered]@{
        jpegtool = (($cliVersion.stdout + $cliVersion.stderr).Trim())
        cjpeg = (($cjpegVersion.stdout + $cjpegVersion.stderr).Trim())
        jpegtran = (($jpegtranVersion.stdout + $jpegtranVersion.stderr).Trim())
        cmake = $cmakeVersion
        compiler_id = $compilerId
        compiler_version = $compilerVersion
        generator = $generator
    }

    foreach ($size in $Sizes) {
        if ($size -notmatch '^(\d+)x(\d+)$') { throw "Invalid size '$size'; expected WIDTHxHEIGHT." }
        $width = [int]$Matches[1]
        $height = [int]$Matches[2]
        $pixels = [long]$width * $height
        if (-not $AllowLargeInput -and $MaxPixels -gt 0 -and $pixels -gt $MaxPixels) {
            $skippedSizes.Add([ordered]@{ size = $size; pixels = $pixels; reason = "exceeds safety cap MaxPixels=$MaxPixels; pass -AllowLargeInput with a positive -MemoryLimitMiB to include" })
            continue
        }

        $ppmPath = Join-Path $tempRoot "synthetic-$size.ppm"
        $jpegPath = Join-Path $tempRoot "synthetic-$size-444.jpg"
        $generated = Invoke-CapturedProcess -FilePath $pythonExe -ArgumentList @("-X", "utf8", $generatorPath, $ppmPath, [string]$width, [string]$height)
        if ($generated.exit_code -ne 0) { throw "PPM generation failed for ${size}: $($generated.stderr)" }
        $encoded = Invoke-CapturedProcess -FilePath $CjpegPath -ArgumentList @("-quality", "90", "-sample", "1x1,1x1,1x1", "-outfile", $jpegPath, $ppmPath)
        if ($encoded.exit_code -ne 0 -or -not (Test-Path $jpegPath)) { throw "cjpeg failed for ${size}: $($encoded.stderr)" }
        $fixtures.Add([ordered]@{ size = $size; width = $width; height = $height; pixels = $pixels; ppm_bytes = (Get-Item $ppmPath).Length; jpeg_bytes = (Get-Item $jpegPath).Length; input = "deterministic P6 PPM -> cjpeg Q90 4:4:4; row-wise NumPy formula; no random seed" })

        $infoArgs = [System.Collections.Generic.List[string]]::new()
        @($jpegPath, "--info", "--json") | ForEach-Object { $infoArgs.Add($_) }
        $infoRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList $infoArgs.ToArray()
        Add-Record ([ordered]@{
            size = $size; operation = "info"; repeat = 1; thread_setting = "default"; exit_code = $infoRun.exit_code
            command = @("jpegtool", "<input>", "--info", "--json"); elapsed_ms = $infoRun.elapsed_ms; process_cpu_ms = $infoRun.process_cpu_ms
            cpu_percent_one_core = $infoRun.cpu_percent_one_core; peak_working_set_bytes = $infoRun.peak_working_set_bytes
            peak_process_thread_count = $infoRun.peak_process_thread_count
            report = Redact-CliReport (Try-ParseJson $infoRun.stdout)
            diagnostics = Redact-Diagnostics $infoRun.stderr
        })

        $operationMatrix = @(
            [ordered]@{ name = "transpose"; arguments = @("--transpose") },
            [ordered]@{ name = "fixed_q100"; arguments = @("--subsampling", "420", "--chroma-quality", "100", "--filter", "lanczos3") },
            [ordered]@{ name = "auto"; arguments = @("--subsampling", "420", "--filter", "lanczos3") },
            [ordered]@{ name = "combined_transpose_auto"; arguments = @("--transpose", "--subsampling", "420", "--filter", "lanczos3") }
        )
        $operationMatrix = @($operationMatrix | Where-Object { $Operations -contains $_.name })
        if ($operationMatrix.Count -eq 0) { throw "No benchmark operation selected. Allowed: transpose, fixed_q100, auto, combined_transpose_auto." }
        $threadSettings = @(
            [ordered]@{ name = "default"; environment = @{ OMP_NUM_THREADS = $null } },
            [ordered]@{ name = "omp_1"; environment = @{ OMP_NUM_THREADS = "1" } }
        )
        foreach ($operation in $operationMatrix) {
            $autoThreadOutputs = @{}
            foreach ($threadSetting in $threadSettings) {
                $totalInvocations = $Warmups + $Runs
                for ($iteration = 1; $iteration -le $totalInvocations; $iteration++) {
                    $isWarmup = $iteration -le $Warmups
                    $repeatNumber = if ($isWarmup) { -$iteration } else { $iteration - $Warmups }
                    $outputPath = Join-Path $tempRoot "$size-$($operation.name)-$($threadSetting.name)-$iteration.jpg"
                    $arguments = [System.Collections.Generic.List[string]]::new()
                    $arguments.Add($jpegPath)
                    $arguments.Add("--output"); $arguments.Add($outputPath)
                    $arguments.Add("--json"); $arguments.Add("--verbose")
                    Add-CliMemoryLimit $arguments
                    foreach ($argument in $operation.arguments) { $arguments.Add([string]$argument) }
                    $run = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList $arguments.ToArray() -Environment $threadSetting.environment
                    $record = [ordered]@{
                        size = $size; operation = $operation.name; repeat = $repeatNumber; warmup = [bool]$isWarmup
                        thread_setting = $threadSetting.name; exit_code = $run.exit_code
                        command = @("jpegtool", "<input>", "--output", "<temp-output>", "--json", "--verbose") + $(if ($MemoryLimitMiB -gt 0) { @("--memory-limit", [string]$MemoryLimitMiB) } else { @() }) + $operation.arguments
                        environment = [ordered]@{ OMP_NUM_THREADS = if ($threadSetting.name -eq "omp_1") { "1" } else { "unset" } }
                        elapsed_ms = $run.elapsed_ms; process_cpu_ms = $run.process_cpu_ms; cpu_percent_one_core = $run.cpu_percent_one_core
                        peak_working_set_bytes = $run.peak_working_set_bytes; peak_process_thread_count = $run.peak_process_thread_count
                        report = Redact-CliReport (Try-ParseJson $run.stdout)
                        stage_timings_ms = Parse-StageTimings $run.stderr
                        diagnostics = Redact-Diagnostics $run.stderr; output_exists = (Test-Path $outputPath)
                    }
                    if (Test-Path $outputPath) {
                        $record.output_bytes = (Get-Item $outputPath).Length
                        $record.output_sha256 = Get-Sha256Hex $outputPath
                    }
                    Add-Record $record
                    $keepForThreadCompare = $operation.name -eq "auto" -and -not $isWarmup -and $repeatNumber -eq 1 -and $run.exit_code -eq 0 -and (Test-Path $outputPath)
                    if ($keepForThreadCompare) { $autoThreadOutputs[$threadSetting.name] = $outputPath }
                    if (-not $isWarmup -and $repeatNumber -eq 1 -and $run.exit_code -eq 0 -and (Test-Path $outputPath) -and -not $SkipCompatibility -and $operation.name -eq "fixed_q100" -and $threadSetting.name -eq "default") {
                        $wic = Get-WicDimensions $outputPath
                        $jpegtranOutput = Join-Path $tempRoot "$size-jpegtran-check-$iteration.jpg"
                        $jpegtranRun = Invoke-CapturedProcess -FilePath $JpegtranPath -ArgumentList @("-copy", "none", "-outfile", $jpegtranOutput, $outputPath)
                        $expectedWidth = if ($operation.name -like "combined*") { $height } else { $width }
                        $expectedHeight = if ($operation.name -like "combined*") { $width } else { $height }
                        $compatibility.Add([ordered]@{
                            size = $size; operation = $operation.name; repeat = $repeatNumber
                            wic = $wic; expected_width = $expectedWidth; expected_height = $expectedHeight
                            wic_dimensions_match = ($wic.width -eq $expectedWidth -and $wic.height -eq $expectedHeight)
                            jpegtran_success = ($jpegtranRun.exit_code -eq 0)
                            jpegtran_exit_code = $jpegtranRun.exit_code; jpegtran_diagnostics = $jpegtranRun.stderr
                            jpegtran_output_bytes = if (Test-Path $jpegtranOutput) { (Get-Item $jpegtranOutput).Length } else { $null }
                            jpegtran_command = @("jpegtran", "-copy", "none", "-outfile", "<temp-output>", "<temp-input>")
                        })
                        if (Test-Path $jpegtranOutput) { Remove-Item -LiteralPath $jpegtranOutput -Force }
                    }
                    if ((Test-Path $outputPath) -and -not $keepForThreadCompare) { Remove-Item -LiteralPath $outputPath -Force }
                }
            }
            if ($operation.name -eq "auto") {
                if ($autoThreadOutputs.ContainsKey("default") -and $autoThreadOutputs.ContainsKey("omp_1")) {
                    $defaultHash = Get-Sha256Hex $autoThreadOutputs["default"]
                    $singleHash = Get-Sha256Hex $autoThreadOutputs["omp_1"]
                    $compareArgs = @($autoThreadOutputs["default"], "--compare", $autoThreadOutputs["omp_1"], "--json")
                    $compareRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList $compareArgs
                    $compareReport = Try-ParseJson $compareRun.stdout
                    if ($compareReport) {
                        if ($compareReport.PSObject.Properties.Name -contains "left") { $compareReport.left = "<default-thread-output>" }
                        if ($compareReport.PSObject.Properties.Name -contains "right") { $compareReport.right = "<single-thread-output>" }
                    }
                    $threadComparisons.Add([ordered]@{
                        size = $size; operation = "auto"; compared_repeats = 1; exit_code = $compareRun.exit_code
                        default_output_sha256 = $defaultHash; omp_1_output_sha256 = $singleHash
                        byte_identical = ($defaultHash -eq $singleHash)
                        command = @("jpegtool", "<default-thread-output>", "--compare", "<single-thread-output>", "--json")
                        compare_report = $compareReport; diagnostics = $compareRun.stderr
                    })
                }
                foreach ($savedOutput in $autoThreadOutputs.Values) {
                    if (Test-Path $savedOutput) { Remove-Item -LiteralPath $savedOutput -Force }
                }
            }
        }

        if (-not $SkipFailureProbes -and $size -eq $Sizes[0]) {
            $sentinel = Join-Path $tempRoot "existing-output-sentinel.jpg"
            $conflictOut = Join-Path $tempRoot "conflict-target.jpg"
            [IO.File]::WriteAllBytes($conflictOut, [Text.Encoding]::ASCII.GetBytes("task16-sentinel"))
            $beforeHash = Get-Sha256Hex $conflictOut
            $conflictRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList @($jpegPath, "--output", $conflictOut, "--optimize", "--json")
            $afterHash = Get-Sha256Hex $conflictOut
            $failures.Add([ordered]@{ name = "existing_target_without_overwrite"; exit_code = $conflictRun.exit_code; expected_exit_code = 5; output_path = "<temp-existing-target>"; target_before_sha256 = $beforeHash; target_after_sha256 = $afterHash; unchanged = ($beforeHash -eq $afterHash); diagnostics = Redact-Diagnostics $conflictRun.stderr; stdout = $conflictRun.stdout })

            $memoryOut = Join-Path $tempRoot "memory-limited-output.jpg"
            $memoryArgs = @($jpegPath, "--output", $memoryOut, "--subsampling", "420", "--chroma-quality", "100", "--memory-limit", "1", "--json")
            $memoryRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList $memoryArgs
            $failures.Add([ordered]@{ name = "one_mib_budget_preflight"; exit_code = $memoryRun.exit_code; expected_exit_code = 5; memory_limit_mib = 1; output_path = "<temp-output>"; output_exists = (Test-Path $memoryOut); diagnostics = Redact-Diagnostics $memoryRun.stderr; stdout = $memoryRun.stdout })

            $invalidJpeg = Join-Path $tempRoot "truncated-input.jpg"
            $sourceBytes = [IO.File]::ReadAllBytes($jpegPath)
            [IO.File]::WriteAllBytes($invalidJpeg, $sourceBytes[0..([Math]::Max(0, [Math]::Min(63, $sourceBytes.Length - 1)))])
            $invalidOut = Join-Path $tempRoot "truncated-output.jpg"
            $invalidRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList @($invalidJpeg, "--output", $invalidOut, "--optimize", "--json")
            $failures.Add([ordered]@{ name = "truncated_jpeg"; exit_code = $invalidRun.exit_code; expected_exit_code = 3; input_bytes = (Get-Item $invalidJpeg).Length; output_path = "<temp-output>"; output_exists = (Test-Path $invalidOut); diagnostics = Redact-Diagnostics $invalidRun.stderr; stdout = $invalidRun.stdout })

            $unalignedPpm = Join-Path $tempRoot "unaligned-1279x721.ppm"
            $unalignedJpeg = Join-Path $tempRoot "unaligned-1279x721.jpg"
            $unalignedGenerate = Invoke-CapturedProcess -FilePath $pythonExe -ArgumentList @("-X", "utf8", $generatorPath, $unalignedPpm, "1279", "721")
            if ($unalignedGenerate.exit_code -eq 0) {
                $unalignedEncode = Invoke-CapturedProcess -FilePath $CjpegPath -ArgumentList @("-quality", "90", "-sample", "1x1,1x1,1x1", "-outfile", $unalignedJpeg, $unalignedPpm)
                if ($unalignedEncode.exit_code -eq 0) {
                    $unalignedOut = Join-Path $tempRoot "unaligned-output.jpg"
                    $unalignedRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList @($unalignedJpeg, "--output", $unalignedOut, "--flip", "horizontal", "--json")
                    $failures.Add([ordered]@{ name = "unaligned_perfect_transform"; exit_code = $unalignedRun.exit_code; expected_exit_code = 4; output_path = "<temp-output>"; output_exists = (Test-Path $unalignedOut); diagnostics = Redact-Diagnostics $unalignedRun.stderr; stdout = $unalignedRun.stdout })
                }
            }
        }
    }

    if ($SamplePath) {
        $sampleResolved = (Resolve-Path $SamplePath).Path
        $sampleWic = Get-WicDimensions $sampleResolved
        $sampleInfoRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList @($sampleResolved, "--info", "--json")
        $sampleInfoReport = Redact-CliReport (Try-ParseJson $sampleInfoRun.stdout) "<local-read-only-sample>"
        $sampleResult = [ordered]@{
            name = "user_sample"; input = "<local-read-only-sample>"; dimensions = $sampleWic
            file_bytes = (Get-Item $sampleResolved).Length; copied_into_repository = $false
            info_exit_code = $sampleInfoRun.exit_code; info_report = $sampleInfoReport
            info_diagnostics = Redact-Diagnostics $sampleInfoRun.stderr $sampleResolved
            process_runs = @(); compatibility = @()
        }
        if ($sampleInfoRun.exit_code -eq 0 -and $sampleWic.width -and $sampleWic.height) {
            $samplePixels = [long]$sampleWic.width * $sampleWic.height
            if ($AllowLargeInput -or $MaxPixels -le 0 -or $samplePixels -le $MaxPixels) {
                $sampleSampling = [string]$sampleInfoReport.sampling
                if ($sampleSampling -eq "444") {
                    $sampleOperations = @(
                        [ordered]@{ name = "transpose"; arguments = @("--transpose") },
                        [ordered]@{ name = "fixed_q100"; arguments = @("--subsampling", "420", "--chroma-quality", "100", "--filter", "lanczos3") },
                        [ordered]@{ name = "auto"; arguments = @("--subsampling", "420", "--filter", "lanczos3") },
                        [ordered]@{ name = "combined_transpose_auto"; arguments = @("--transpose", "--subsampling", "420", "--filter", "lanczos3") }
                    )
                } else {
                    $sampleOperations = @(
                        [ordered]@{ name = "transpose"; arguments = @("--transpose") },
                        [ordered]@{ name = "optimize"; arguments = @("--optimize") }
                    )
                }
                foreach ($sampleOperation in $sampleOperations) {
                    $sampleOutput = Join-Path $tempRoot "sample-$($sampleOperation.name).jpg"
                    $sampleArgs = [System.Collections.Generic.List[string]]::new()
                    $sampleArgs.Add($sampleResolved); $sampleArgs.Add("--output"); $sampleArgs.Add($sampleOutput)
                    $sampleArgs.Add("--json"); $sampleArgs.Add("--verbose")
                    Add-CliMemoryLimit $sampleArgs
                    foreach ($argument in $sampleOperation.arguments) { $sampleArgs.Add([string]$argument) }
                    $sampleRun = Invoke-CapturedProcess -FilePath $CliPath -ArgumentList $sampleArgs.ToArray()
                    $sampleRecord = [ordered]@{
                        operation = $sampleOperation.name; exit_code = $sampleRun.exit_code
                        command = @("jpegtool", "<local-read-only-sample>", "--output", "<temp-output>", "--json", "--verbose") + $(if ($MemoryLimitMiB -gt 0) { @("--memory-limit", [string]$MemoryLimitMiB) } else { @() }) + $sampleOperation.arguments
                        elapsed_ms = $sampleRun.elapsed_ms; process_cpu_ms = $sampleRun.process_cpu_ms
                        cpu_percent_one_core = $sampleRun.cpu_percent_one_core
                        peak_working_set_bytes = $sampleRun.peak_working_set_bytes
                        peak_process_thread_count = $sampleRun.peak_process_thread_count
                        stage_timings_ms = Parse-StageTimings $sampleRun.stderr
                        report = Redact-CliReport (Try-ParseJson $sampleRun.stdout) "<local-read-only-sample>"
                        diagnostics = Redact-Diagnostics $sampleRun.stderr $sampleResolved
                        output_exists = (Test-Path $sampleOutput)
                    }
                    if (Test-Path $sampleOutput) {
                        $sampleRecord.output_bytes = (Get-Item $sampleOutput).Length
                        $sampleWicOut = Get-WicDimensions $sampleOutput
                        $sampleRecord.wic = $sampleWicOut
                        $sampleJpegtranOutput = Join-Path $tempRoot "sample-jpegtran-$($sampleOperation.name).jpg"
                        $sampleJpegtran = Invoke-CapturedProcess -FilePath $JpegtranPath -ArgumentList @("-copy", "none", "-outfile", $sampleJpegtranOutput, $sampleOutput)
                        $sampleRecord.jpegtran_exit_code = $sampleJpegtran.exit_code
                        $sampleRecord.jpegtran_diagnostics = Redact-Diagnostics $sampleJpegtran.stderr $sampleResolved
                        $sampleResult.compatibility += [ordered]@{
                            operation = $sampleOperation.name; wic = $sampleWicOut
                            jpegtran_exit_code = $sampleJpegtran.exit_code
                        }
                        if (Test-Path $sampleJpegtranOutput) { Remove-Item -LiteralPath $sampleJpegtranOutput -Force }
                    }
                    $sampleResult.process_runs += $sampleRecord
                    if (Test-Path $sampleOutput) { Remove-Item -LiteralPath $sampleOutput -Force }
                }
            } else {
                $sampleResult.skip_reason = "exceeds safety cap MaxPixels=$MaxPixels"
            }
        } else {
            $sampleResult.skip_reason = "JPEGTool --info rejected the local input; no image operation or output was attempted"
        }
        $results.Add($sampleResult)
    }

    $report = [ordered]@{
        schema = "jpegtool-task16-benchmark-v1"
        run_id = $runId
        created_utc = [DateTime]::UtcNow.ToString("o")
        host = [ordered]@{ os = $osVersion; cpu = $cpuName; logical_processors = $logicalProcessors; total_memory_mib = $totalMemoryMiB; free_physical_memory_mib_at_start = $freePhysicalMemoryMiBAtStart }
        tools = $versionInfo
        configuration = [ordered]@{
            build = "Release"
            build_preset = "release"
            architecture = "x64"
            cxx_standard = 23
            runs_per_scenario = $Runs
            warmups_per_scenario = $Warmups
        process_sampling = "Windows process CPU time, WorkingSet64 and OS thread count sampled every 10ms with an immediate post-start sample; very short-lived peaks may be missed"
            max_pixels = $MaxPixels
            allow_large_input = [bool]$AllowLargeInput
            memory_limit_mib = if ($MemoryLimitMiB -gt 0) { $MemoryLimitMiB } else { $null }
            input = "Synthetic rows generated by generate_task16_ppm.py using NumPy uint32 arithmetic, then cjpeg -quality 90 -sample 1x1,1x1,1x1; deterministic formulas and no randomness"
            operation_groups = $Operations
            validation = "JPEGTool --verify default; independent jpegtran coefficient parser and WIC decode are run for the first successful fixed Q100 output per size"
        }
        fixtures = $fixtures
        skipped_sizes = $skippedSizes
        records = $records
        compatibility = $compatibility
        failures = $failures
        thread_comparisons = $threadComparisons
        notes = @(
            "Verbose timers report source IDCT, horizontal/vertical chroma filtering, an exclusive target DCT plus block-packing/basis-bookkeeping residual, candidate/error screening, count-only trials, final encoding, readback verification, and staging/publish. Chroma phase buckets sum to the internally measured basis total; aggregate basis and final-publish timers remain.",
            "Process-wide peak thread count is an OS-level observation; it does not identify Eigen worker threads separately.",
            "CPU percentage is reported relative to one logical core; values above 100 indicate concurrent threads."
        )
        user_sample = if ($results.Count -gt 0) { $results[0] } else { $null }
    }

    $jsonPath = Join-Path $ReportDirectory "task16-$runId.json"
    $markdownPath = Join-Path $ReportDirectory "task16-$runId.md"
    $json = $report | ConvertTo-Json -Depth 100
    [IO.File]::WriteAllText($jsonPath, $json, [Text.UTF8Encoding]::new($false))

    $successRecords = @($records | Where-Object { -not $_.warmup -and $_.operation -ne "info" -and $_.exit_code -eq 0 })
    $markdown = [System.Collections.Generic.List[string]]::new()
    $markdown.Add("# JPEGTool task 16 benchmark")
    $markdown.Add("")
    $markdown.Add("- Run ID: ``$runId``")
    $markdown.Add("- Created: ``$($report.created_utc)``")
    $markdown.Add("- Host: ``$($report.host.cpu)``; $logicalProcessors logical processors; $totalMemoryMiB MiB total RAM; $freePhysicalMemoryMiBAtStart MiB free physical RAM at runner start; ``$osVersion``")
    $markdown.Add("- Tools: $($versionInfo.jpegtool); $($versionInfo.cjpeg); $($versionInfo.jpegtran); $($versionInfo.cmake); $($versionInfo.compiler_id) $($versionInfo.compiler_version)")
    $markdown.Add("- Configuration: Release, x64, C++23, ``$($versionInfo.generator)``; $Runs measured run(s) after $Warmups warmup(s); OMP_NUM_THREADS unset vs 1; memory limit $(if ($MemoryLimitMiB -gt 0) { "$MemoryLimitMiB MiB" } else { "not set" }); 10 ms process sampling.")
    $markdown.Add("- Inputs: deterministic NumPy-generated P6 PPM converted by cjpeg Q90 to 4:4:4 JPEG; user samples are accessed in place only and are never copied into this repository.")
    $markdown.Add("")
    $markdown.Add("## Measured runs")
    $markdown.Add("")
    $markdown.Add("| Size | Operation | Threads | n | Wall ms | CPU ms | CPU % of one core | Peak WorkingSet MiB | Peak process threads | Estimated MiB | candidate/trial/final | Output bytes | Stage timings (ms) | Exit |")
    $markdown.Add("|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---:|")
    foreach ($record in $successRecords) {
        $ws = [Math]::Round($record.peak_working_set_bytes / 1MB, 1)
        $estimatedMiB = if ($record.report -and $record.report.estimated_memory_bytes) { [Math]::Round($record.report.estimated_memory_bytes / 1MB, 1) } else { "-" }
        $counts = if ($record.report -and ($record.report.PSObject.Properties.Name -contains "chroma_candidate_pairs")) { "$($record.report.chroma_candidate_pairs)/$($record.report.chroma_trial_encodes)/$($record.report.final_encodes)" } else { "-" }
        $stageText = Format-StageTimings $record.stage_timings_ms
        $markdown.Add("| $($record.size) | $($record.operation) | $($record.thread_setting) | $($record.repeat) | $($record.elapsed_ms) | $($record.process_cpu_ms) | $($record.cpu_percent_one_core) | $ws | $($record.peak_process_thread_count) | $estimatedMiB | $counts | $($record.output_bytes) | $stageText | $($record.exit_code) |")
    }
    $markdown.Add("")
    $markdown.Add("## Compatibility and failure probes")
    $markdown.Add("")
    if ($compatibility.Count -eq 0) { $markdown.Add("Compatibility probes were not run or no output completed successfully.") }
    foreach ($check in $compatibility) {
        $markdown.Add("- ``$($check.size)`` WIC: ``$($check.wic.width)x$($check.wic.height)`` (expected ``$($check.expected_width)x$($check.expected_height)``, match ``$($check.wic_dimensions_match)``); jpegtran exit ``$($check.jpegtran_exit_code)`` (success ``$($check.jpegtran_success)``).")
    }
    foreach ($check in $failures) {
        $markdown.Add("- ``$($check.name)``: exit ``$($check.exit_code)``; output present: ``$($check.output_exists)``; target unchanged: ``$($check.unchanged)``.")
    }
    $markdown.Add("")
    $markdown.Add("## Eigen thread setting comparison")
    $markdown.Add("")
    if ($threadComparisons.Count -eq 0) { $markdown.Add("No paired auto outputs were available for comparison.") }
    foreach ($comparison in $threadComparisons) {
        $componentSummary = ""
        if ($comparison.compare_report -and $comparison.compare_report.components) {
            $componentSummary = ($comparison.compare_report.components | ForEach-Object { "component $($_.component_id): coeff diff=$($_.differing_coefficient_count), qtable diff=$($_.quantization_table.differing_entry_count)" }) -join "; "
        }
        $markdown.Add("- ``$($comparison.size)`` auto: byte-identical = ``$($comparison.byte_identical)``; CLI comparison exit ``$($comparison.exit_code)``; $componentSummary.")
    }
    if ($results.Count -gt 0) {
        $markdown.Add("")
        $markdown.Add("## Local sample input")
        $markdown.Add("")
        foreach ($sample in $results) {
            $status = if ($sample.info_report) { $sample.info_report.status } else { "unavailable" }
            $reason = if ($sample.info_report.message) { $sample.info_report.message } elseif ($sample.skip_reason) { $sample.skip_reason } else { "processed in temporary storage" }
            $markdown.Add("- WIC ``$($sample.dimensions.width)x$($sample.dimensions.height)``; JPEGTool info exit ``$($sample.info_exit_code)`` (status ``$status``); $reason. No source image or derived output is stored in the repository.")
        }
    }
    if ($skippedSizes.Count -gt 0) {
        $markdown.Add("")
        $markdown.Add("## Skipped sizes")
        $markdown.Add("")
        foreach ($skipped in $skippedSizes) { $markdown.Add("- ``$($skipped.size)`` ($($skipped.pixels) pixels): $($skipped.reason).") }
    }
    $markdown.Add("")
    $markdown.Add("## Availability and interpretation")
    $markdown.Add("")
    $markdown.Add("- Full per-run JSON reports, verbose diagnostics, commands, memory estimates and selected-table information are in ``$([IO.Path]::GetFileName($jsonPath))``.")
    $markdown.Add("- Verbose stage timers cover coefficient reading, transform planning/apply, source IDCT, horizontal/vertical filtering, the exclusive target DCT plus block-packing/basis-bookkeeping residual, candidate/error screening, trial encodes, final encoding, readback verification, and staging/publish. Chroma phase buckets sum to the internally measured basis total; aggregate basis and final-publish totals remain for comparison.")
    $markdown.Add("- Estimated memory comes from the CLI planner; WorkingSet and process thread counts are sampled externally every 10 ms. Peak process threads do not identify Eigen workers separately. OMP_NUM_THREADS unset vs 1 was compared by exact output and CLI coefficient/table comparison.")
    [IO.File]::WriteAllText($markdownPath, ($markdown -join [Environment]::NewLine), [Text.UTF8Encoding]::new($false))
    Write-Host "JSON: $jsonPath"
    Write-Host "Markdown: $markdownPath"
}
finally {
    $fullTemp = [IO.Path]::GetFullPath($tempRoot)
    $fullTempPrefix = [IO.Path]::GetFullPath([IO.Path]::GetTempPath())
    if ($fullTemp.StartsWith($fullTempPrefix, [StringComparison]::OrdinalIgnoreCase) -and $fullTemp -match 'jpegtool-task16-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $fullTemp -Recurse -Force -ErrorAction SilentlyContinue
    }
}
