$ErrorActionPreference = "Stop"

$root = Split-Path -Parent $PSScriptRoot
Set-Location -Path $root

$name = "cmake-tui-tool"
$versionLine = (Select-String -Path "CMakeLists.txt" -Pattern '^project\(cmake-tui-tool VERSION' | Select-Object -First 1).Line
if (-not $versionLine) {
    Write-Error "Could not read version from CMakeLists.txt"
}
$version = $versionLine -replace '^project\(cmake-tui-tool VERSION ([0-9.]+).*$', '$1'

$archMap = @{ AMD64 = "x86_64"; ARM64 = "aarch64"; x86 = "x86" }
$arch = $archMap[$env:PROCESSOR_ARCHITECTURE]
if (-not $arch) { $arch = $env:PROCESSOR_ARCHITECTURE.ToLower() }

Write-Host "Building $name v$version (release) for windows/$arch..." -ForegroundColor Cyan
git submodule update --init --recursive
if ($LASTEXITCODE -ne 0) { Write-Error "git submodule update failed" }
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
if ($LASTEXITCODE -ne 0) { Write-Error "cmake configure failed" }
cmake --build build --config Release --parallel
if ($LASTEXITCODE -ne 0) { Write-Error "cmake build failed" }

$exe = Join-Path $root "build\$name.exe"
if (-not (Test-Path -LiteralPath $exe)) {
    Write-Error "Build finished but executable not found: $exe"
}
Write-Host "Executable: $exe" -ForegroundColor Green

$dist = Join-Path $root "build\dist"
New-Item -ItemType Directory -Force -Path $dist | Out-Null
$archive = Join-Path $dist "$name-$version-windows-$arch.zip"
Compress-Archive -Path $exe -DestinationPath $archive -Force
Write-Host "Packaged: $archive" -ForegroundColor Green
