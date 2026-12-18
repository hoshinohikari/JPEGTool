[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $BuildDirectory,
    [string] $OutputDirectory = "out/release",
    [string] $ConanGeneratorsDirectory = "build/Windows/build/generators",
    [string] $CMakePath
)

$ErrorActionPreference = "Stop"
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$buildPath = (Resolve-Path -LiteralPath $BuildDirectory).Path
$cachePath = Join-Path $buildPath "CMakeCache.txt"
if (-not (Test-Path -LiteralPath $cachePath -PathType Leaf)) {
    throw "BuildDirectory must be a configured CMake build tree: $buildPath"
}

function Get-CMakeCacheValue([string] $Name) {
    $line = Get-Content -LiteralPath $cachePath |
        Where-Object { $_.StartsWith("${Name}:") } |
        Select-Object -First 1
    if (-not $line) { return $null }
    return $line.Substring($line.IndexOf("=") + 1)
}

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

$tests = Get-CMakeCacheValue "JPEGTOOL_BUILD_TESTS"
if ($tests -ne "OFF") {
    throw "Use a runtime-only build with JPEGTOOL_BUILD_TESTS=OFF; found '$tests'."
}
$platform = Get-CMakeCacheValue "CMAKE_GENERATOR_PLATFORM"
if ($platform -ne "x64") {
    throw "Portable packaging requires a Windows x64 generator; found '$platform'."
}

$exe = Join-Path $buildPath "Release/jpegtool.exe"
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
    throw "Release executable not found: $exe"
}
$versionLine = & $exe --version
if ($LASTEXITCODE -ne 0 -or $versionLine -notmatch '^JPEGTool ([0-9][^ ]*)$') {
    throw "Could not read the JPEGTool release version from '$exe'."
}
$version = $Matches[1]

$generatorsPath = (Resolve-Path -LiteralPath $ConanGeneratorsDirectory).Path
$conanManifest = Join-Path $generatorsPath "jpegtool-conan-packages.json"
if (-not (Test-Path -LiteralPath $conanManifest -PathType Leaf)) {
    throw "Conan package manifest missing. Run conan install with the current conanfile.py: $conanManifest"
}
$manifest = Get-Content -Raw -LiteralPath $conanManifest | ConvertFrom-Json
if ($manifest.build_type -ne "Release") {
    throw "Portable packaging requires a Conan Release install."
}
$toolchain = Get-CMakeCacheValue "CMAKE_TOOLCHAIN_FILE"
$expectedToolchain = Join-Path $generatorsPath "conan_toolchain.cmake"
if (-not $toolchain -or
    (Get-FullPath $toolchain) -ine (Get-FullPath $expectedToolchain)) {
    throw "The build tree must use the Conan toolchain matching ConanGeneratorsDirectory."
}

$compiler = Get-CMakeCacheValue "CMAKE_CXX_COMPILER"
if (-not $compiler) {
    $compilerFile = Get-ChildItem -LiteralPath (Join-Path $buildPath "CMakeFiles") `
        -Filter "CMakeCXXCompiler.cmake" -File -Recurse |
        Select-Object -First 1
    if ($compilerFile) {
        $compilerLine = Get-Content -LiteralPath $compilerFile.FullName |
            Where-Object { $_ -match '^set\(CMAKE_CXX_COMPILER "(.+)"\)$' } |
            Select-Object -First 1
        if ($compilerLine -match '^set\(CMAKE_CXX_COMPILER "(.+)"\)$') {
            $compiler = $Matches[1]
        }
    }
}
if (-not $compiler -or -not (Test-Path -LiteralPath $compiler -PathType Leaf)) {
    throw "Could not locate the MSVC compiler recorded in CMakeCache.txt."
}
$compilerDirectory = Split-Path -Parent $compiler
$dumpbin = Join-Path $compilerDirectory "dumpbin.exe"
if (-not (Test-Path -LiteralPath $dumpbin -PathType Leaf)) {
    throw "dumpbin.exe was not found beside the configured MSVC compiler: $dumpbin"
}
$msvcVersionDirectory = $compilerDirectory
for ($index = 0; $index -lt 3; $index++) {
    $msvcVersionDirectory = Split-Path -Parent $msvcVersionDirectory
}
$msvcVersion = Split-Path -Leaf $msvcVersionDirectory
$vcRoot = $msvcVersionDirectory
for ($index = 0; $index -lt 3; $index++) {
    $vcRoot = Split-Path -Parent $vcRoot
}
$msvcRedistX64 = Join-Path (Join-Path (Join-Path $vcRoot "Redist/MSVC") $msvcVersion) "x64"
if (-not (Test-Path -LiteralPath $msvcRedistX64 -PathType Container)) {
    throw "Matching x64 MSVC CRT/OpenMP redistributables were not found: $msvcRedistX64"
}

$outputPath = if ([System.IO.Path]::IsPathRooted($OutputDirectory)) {
    Get-FullPath $OutputDirectory
} else {
    Get-FullPath (Join-Path $repoRoot $OutputDirectory)
}
$repoOut = Get-FullPath (Join-Path $repoRoot "out")
$repoOutPrefix = $repoOut + [System.IO.Path]::DirectorySeparatorChar
if (-not $outputPath.StartsWith($repoOutPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "OutputDirectory must stay under the ignored repository out/ directory: $outputPath"
}
$stagePath = Get-FullPath (Join-Path $outputPath "staging")
$outputPrefix = $outputPath + [System.IO.Path]::DirectorySeparatorChar
if (-not $stagePath.StartsWith($outputPrefix, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "Refusing to use an unsafe staging directory: $stagePath"
}

New-Item -ItemType Directory -Path $outputPath -Force | Out-Null
if (Test-Path -LiteralPath $stagePath) {
    Remove-Item -LiteralPath $stagePath -Recurse -Force
}
New-Item -ItemType Directory -Path $stagePath -Force | Out-Null

if (-not $CMakePath) {
    $CMakePath = Get-CMakeCacheValue "CMAKE_COMMAND"
}
if (-not $CMakePath) {
    $cmakeCommand = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmakeCommand) { $CMakePath = $cmakeCommand.Source }
}
if (-not $CMakePath -or -not (Test-Path -LiteralPath $CMakePath -PathType Leaf)) {
    throw "Pass -CMakePath with the CMake executable used for this build."
}
$packageScript = Join-Path $repoRoot "cmake/package-portable-windows.cmake"
$packageReadme = Join-Path $repoRoot "packaging/windows/README.txt"
$cmakeArguments = @(
    "-DJPEGTOOL_EXE=$exe",
    "-DCONAN_MANIFEST=$conanManifest",
    "-DMSVC_REDIST_X64=$msvcRedistX64",
    "-DMSVC_REDIST_VERSION=$msvcVersion",
    "-DPACKAGE_STAGE=$stagePath",
    "-DPACKAGING_README=$packageReadme",
    "-DRELEASE_VERSION=$version",
    "-DDUMPBIN_PATH=$dumpbin",
    "-P",
    $packageScript
)
& $CMakePath @cmakeArguments
if ($LASTEXITCODE -ne 0) {
    throw "CMake runtime dependency collection failed with exit code $LASTEXITCODE."
}

$hashLines = foreach ($file in Get-ChildItem -LiteralPath $stagePath -File -Recurse |
        Sort-Object FullName) {
    $relativePath = $file.FullName.Substring($stagePath.Length + 1).Replace('\', '/')
    $hash = Get-Sha256Hex $file.FullName
    "$hash  $relativePath"
}
Set-Content -LiteralPath (Join-Path $stagePath "SHA256SUMS.txt") -Value $hashLines -Encoding ascii

$zipPath = Join-Path $outputPath "JPEGTool-$version-windows-x64.zip"
if (Test-Path -LiteralPath $zipPath) {
    Remove-Item -LiteralPath $zipPath -Force
}
Compress-Archive -Path (Join-Path $stagePath "*") -DestinationPath $zipPath -CompressionLevel Optimal
$zipHash = Get-Sha256Hex $zipPath
Write-Output "Portable ZIP: $zipPath"
Write-Output "SHA-256: $zipHash"
