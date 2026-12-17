[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $ZipPath,
    [Parameter(Mandatory = $true)]
    [string] $CjpegPath,
    [Parameter(Mandatory = $true)]
    [string] $VcpkgBin,
    [string] $OutputDirectory = "out/release"
)

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$zipFullPath = (Resolve-Path -LiteralPath $ZipPath).Path
$cjpegFullPath = (Resolve-Path -LiteralPath $CjpegPath).Path
$vcpkgBinFullPath = (Resolve-Path -LiteralPath $VcpkgBin).Path

function Get-FullPath([string] $Path) {
    return [System.IO.Path]::GetFullPath($Path).TrimEnd('\', '/')
}

function Get-Sha256Hex([string] $Path) {
    $stream = [System.IO.File]::OpenRead($Path)
    $sha256 = [System.Security.Cryptography.SHA256]::Create()
    try {
        return [System.BitConverter]::ToString($sha256.ComputeHash($stream)).Replace("-", "").ToLowerInvariant()
    } finally {
        $sha256.Dispose()
        $stream.Dispose()
    }
}

$outputPath = if ([System.IO.Path]::IsPathRooted($OutputDirectory)) {
    Get-FullPath $OutputDirectory
} else {
    Get-FullPath (Join-Path $repoRoot $OutputDirectory)
}
$repoOutPrefix = (Get-FullPath (Join-Path $repoRoot "out")) +
    [System.IO.Path]::DirectorySeparatorChar
if (-not $outputPath.StartsWith($repoOutPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "OutputDirectory must stay under the ignored repository out/ directory: $outputPath"
}
$smokePath = Get-FullPath (Join-Path $outputPath "portable-smoke")
$outputPrefix = $outputPath + [System.IO.Path]::DirectorySeparatorChar
if (-not $smokePath.StartsWith($outputPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to use an unsafe smoke-test directory: $smokePath"
}
if (Test-Path -LiteralPath $smokePath) {
    Remove-Item -LiteralPath $smokePath -Recurse -Force
}
$extractPath = Join-Path $smokePath "extracted"
$fixturePath = Join-Path $smokePath "fixtures"
New-Item -ItemType Directory -Path $extractPath -Force | Out-Null
New-Item -ItemType Directory -Path $fixturePath -Force | Out-Null
Expand-Archive -LiteralPath $zipFullPath -DestinationPath $extractPath -Force

$exe = Join-Path $extractPath "jpegtool.exe"
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
    throw "The ZIP does not contain jpegtool.exe at its root."
}
foreach ($requiredFile in @("README.txt", "DEPENDENCIES.md", "SHA256SUMS.txt")) {
    if (-not (Test-Path -LiteralPath (Join-Path $extractPath $requiredFile) -PathType Leaf)) {
        throw "The ZIP is missing $requiredFile."
    }
}
$packagedFiles = Get-ChildItem -LiteralPath $extractPath -File -Recurse |
    ForEach-Object { $_.FullName.Substring($extractPath.Length + 1).Replace('\', '/') }
if ($packagedFiles -match '(^|/)(cjpeg|jpegtran|gtest(_main)?|python[^/]*)(\.exe|\.dll)?$' -or
    $packagedFiles -match '\.(jpg|jpeg|ppm|png)$') {
    throw "The ZIP contains a test tool, Python, or fixture image."
}

$width = 64
$height = 48
$pixels = New-Object byte[] ($width * $height * 3)
$cursor = 0
for ($y = 0; $y -lt $height; $y++) {
    for ($x = 0; $x -lt $width; $x++) {
        $pixels[$cursor++] = [byte](($x * 7 + $y * 3) % 256)
        $pixels[$cursor++] = [byte](($x * 11 + $y * 5) % 256)
        $pixels[$cursor++] = [byte](($x * 13 + $y * 17) % 256)
    }
}
$ppmPath = Join-Path $fixturePath "generated-64x48.ppm"
$ppmHeader = [System.Text.Encoding]::ASCII.GetBytes("P6`n$width $height`n255`n")
$ppm = New-Object byte[] ($ppmHeader.Length + $pixels.Length)
[System.Buffer]::BlockCopy($ppmHeader, 0, $ppm, 0, $ppmHeader.Length)
[System.Buffer]::BlockCopy($pixels, 0, $ppm, $ppmHeader.Length, $pixels.Length)
[System.IO.File]::WriteAllBytes($ppmPath, $ppm)

$previousPath = $env:PATH
try {
    $env:PATH = "$vcpkgBinFullPath;$previousPath"
    foreach ($sampling in @(
        @{ Name = "444"; Value = "1x1,1x1,1x1" },
        @{ Name = "420"; Value = "2x2,1x1,1x1" }
    )) {
        $generatedPath = Join-Path $fixturePath "generated-$($sampling.Name).jpg"
        & $cjpegFullPath -quality 90 -sample $sampling.Value `
            -outfile $generatedPath $ppmPath
        if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $generatedPath -PathType Leaf)) {
            throw "cjpeg could not create the synthetic $($sampling.Name) fixture."
        }
    }
} finally {
    $env:PATH = $previousPath
}

function Invoke-Portable([string[]] $Arguments) {
    $startInfo = New-Object System.Diagnostics.ProcessStartInfo
    $startInfo.FileName = $script:exe
    $startInfo.WorkingDirectory = Split-Path -Parent $script:exe
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    $quotedArguments = foreach ($argument in $Arguments) {
        '"' + $argument.Replace('"', '\"') + '"'
    }
    $startInfo.Arguments = $quotedArguments -join ' '
    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $startInfo
    if (-not $process.Start()) {
        throw "Could not start the portable executable."
    }
    $stdout = $process.StandardOutput.ReadToEnd()
    $stderr = $process.StandardError.ReadToEnd()
    $process.WaitForExit()
    return [PSCustomObject]@{
        ExitCode = $process.ExitCode
        Stdout = $stdout
        Stderr = $stderr
    }
}

function Assert-JsonSuccess($Result, [string] $ExpectedMode) {
    if ($Result.ExitCode -ne 0) {
        throw "Expected exit code 0, got $($Result.ExitCode): $($Result.Stderr)"
    }
    try { $report = $Result.Stdout | ConvertFrom-Json } catch {
        throw "Expected JSON output, got: $($Result.Stdout)"
    }
    if ($ExpectedMode -and $report.mode -ne $ExpectedMode) {
        throw "Expected mode '$ExpectedMode', got '$($report.mode)'."
    }
    return $report
}

$oldPath = $env:PATH
$savedEnvironment = @{}
try {
    foreach ($item in Get-ChildItem Env:) {
        if ($item.Name -match '^(VCPKG|VSINSTALLDIR$|VCINSTALLDIR$|VSCMD_|VisualStudio|MSBUILD_EXE_PATH$|CMAKE_|INCLUDE$|LIB$|LIBPATH$|OPENMP)') {
            $savedEnvironment[$item.Name] = $item.Value
            Remove-Item "Env:$($item.Name)"
        }
    }
    $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
    if ($env:PATH -match 'Visual Studio|vcpkg|Python') {
        throw "PATH was not sanitized for the portable smoke run: $env:PATH"
    }
    if (Test-Path Env:VCPKG_ROOT) {
        throw "VCPKG_ROOT was not removed for the portable smoke run."
    }
    $info = Invoke-Portable @("--version")
    if ($info.ExitCode -ne 0 -or $info.Stdout -notmatch '^JPEGTool 1\.1\.0') {
        throw "Version command failed in the clean environment: $($info.Stderr)"
    }

    $source420 = Join-Path $fixturePath "generated-420.jpg"
    $source444 = Join-Path $fixturePath "generated-444.jpg"
    $info = Invoke-Portable @($source420, "--info", "--json")
    $infoReport = Assert-JsonSuccess $info "info"
    if ($infoReport.sampling -ne "420" -or
        $infoReport.stored_size.width -ne $width -or
        $infoReport.stored_size.height -ne $height) {
        throw "Info command returned an unexpected result: $($info.Stdout)"
    }
    Write-Output "PASS info (generated 4:2:0 JPEG)"

    $compare = Invoke-Portable @($source420, "--compare", $source420, "--json")
    $compareReport = Assert-JsonSuccess $compare "compare"
    if ($compareReport.components | Where-Object {
        $_.differing_coefficient_count -ne 0 -or
        $_.quantization_table.differing_entry_count -ne 0
    }) {
        throw "Comparing a fixture with itself reported differences."
    }
    Write-Output "PASS compare (self-comparison reports zero coefficient/table differences)"

    $optimizedPath = Join-Path $fixturePath "optimized.jpg"
    $optimized = Invoke-Portable @($source420, "--optimize", "-o", $optimizedPath, "--json")
    $optimizedReport = Assert-JsonSuccess $optimized "process"
    if ($optimizedReport.verification -ne "verified" -or
        -not (Test-Path -LiteralPath $optimizedPath -PathType Leaf)) {
        throw "Default readback verification was not reported for optimization."
    }
    Write-Output "PASS optimize with default readback verification"

    $rotatedPath = Join-Path $fixturePath "rotated.jpg"
    $rotated = Invoke-Portable @($source420, "--rotate", "90", "-o", $rotatedPath, "--json")
    $rotatedReport = Assert-JsonSuccess $rotated "process"
    if ($rotatedReport.direction_transform -ne "rotate_90" -or
        $rotatedReport.verification -ne "verified" -or
        -not (Test-Path -LiteralPath $rotatedPath -PathType Leaf)) {
        throw "Direction transform/default verification was not reported."
    }
    Write-Output "PASS clockwise direction transform with default readback verification"

    $downsampledPath = Join-Path $fixturePath "downsampled-420.jpg"
    $downsampled = Invoke-Portable @($source444, "--subsampling", "420", "-o", $downsampledPath, "--json")
    $downsampledReport = Assert-JsonSuccess $downsampled "process"
    if ($downsampledReport.verification -ne "verified" -or
        $downsampledReport.chroma_quality_mode -ne "auto" -or
        -not (Test-Path -LiteralPath $downsampledPath -PathType Leaf)) {
        throw "Default 4:2:0 conversion/readback verification was not reported."
    }
    Write-Output "PASS 4:4:4 to 4:2:0 conversion with auto quality and default verification"

    $badArgument = Invoke-Portable @($source420, "--memory-limit", "0")
    if ($badArgument.ExitCode -ne 2) {
        throw "Invalid memory limit should return exit code 2, got $($badArgument.ExitCode)."
    }
    $brokenPath = Join-Path $fixturePath "not-a-jpeg.jpg"
    [System.IO.File]::WriteAllBytes($brokenPath, [System.Text.Encoding]::ASCII.GetBytes("not a JPEG"))
    $broken = Invoke-Portable @($brokenPath, "--info", "--json")
    if ($broken.ExitCode -ne 3) {
        throw "Unsupported input should return exit code 3, got $($broken.ExitCode)."
    }
    Write-Output "PASS failure exit codes (invalid arguments 2, unsupported input 3)"

    $outputHashes = @(
        "optimized.jpg  $(Get-Sha256Hex $optimizedPath)",
        "rotated.jpg  $(Get-Sha256Hex $rotatedPath)",
        "downsampled-420.jpg  $(Get-Sha256Hex $downsampledPath)"
    )
    Set-Content -LiteralPath (Join-Path $smokePath "output-hashes.txt") -Value $outputHashes -Encoding ascii
    Write-Output "Sanitized PATH: $env:PATH"
    Write-Output "Output hashes: $($outputHashes -join '; ')"
} finally {
    $env:PATH = $oldPath
    foreach ($name in $savedEnvironment.Keys) {
        Set-Item "Env:$name" $savedEnvironment[$name]
    }
}
