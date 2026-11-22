param(
    [ValidateSet('Auto', 'MSVC', 'MinGW')][string] $Toolchain = 'Auto',
    [string] $OutputDirectory
)

$ErrorActionPreference = 'Stop'
$project = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$resolvedToolchain = $Toolchain
if ($resolvedToolchain -eq 'Auto') {
    if (Get-Command g++ -ErrorAction SilentlyContinue) { $resolvedToolchain = 'MinGW' }
    else { $resolvedToolchain = 'MSVC' }
}
$buildDir = Join-Path $project ('build\core-' + $resolvedToolchain.ToLowerInvariant())
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $project ('results\b-acceptance-' + $resolvedToolchain.ToLowerInvariant() + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
$outDir = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName

Write-Host "=== [1/4] Building Member B core ($resolvedToolchain C++20 + SQLite 3.54.1) ==="
& (Join-Path $project 'src\core\build.ps1') -Toolchain $resolvedToolchain -OutputDirectory $buildDir | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Core build failed.' }

Write-Host '=== [2/4] Running C++ unit & WorkspaceBackend contract suite ==='
& (Join-Path $buildDir 'core_unit_tests.exe') | Tee-Object -FilePath (Join-Path $outDir 'unit_tests.txt') | Out-Host
if ($LASTEXITCODE -ne 0) { throw 'Core unit tests failed.' }

Write-Host '=== [3/4] Running external TerminateProcess crash-recovery & Named Pipe suite ==='
& python -B (Join-Path $PSScriptRoot 'b_fault_recovery_truth.py') --cli (Join-Path $buildDir 'proj62_core.exe') --output (Join-Path $outDir 'fault_recovery.json')
if ($LASTEXITCODE -ne 0) { throw 'Fault recovery tests failed.' }

Write-Host '=== [4/4] Running NTFS vs SqliteWorkspace storage, performance & scaling benchmark ==='
& python -B (Join-Path $PSScriptRoot 'b_storage_and_perf_bench.py') --root $project --build-dir $buildDir --toolchain $resolvedToolchain.ToLowerInvariant() --files 1000 --size 4096 --repeats 3 --output (Join-Path $outDir 'benchmark.json')
if ($LASTEXITCODE -ne 0) { throw 'Storage and perf benchmark failed.' }

Write-Host "=== Member B acceptance ($resolvedToolchain) complete: $outDir ==="
