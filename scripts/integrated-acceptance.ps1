param([string]$Python = 'python')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$compiler = Get-Command g++ -ErrorAction SilentlyContinue
$winFspInstall = Get-ItemPropertyValue 'HKLM:\SOFTWARE\WOW6432Node\WinFsp','HKLM:\SOFTWARE\WinFsp' -Name InstallDir -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $winFspInstall) { $winFspInstall = Join-Path ${env:ProgramFiles(x86)} 'WinFsp' }
$runtimePaths = @((Join-Path $winFspInstall 'bin'))
if ($compiler) { $runtimePaths += Split-Path $compiler.Source }
$originalPath = $env:Path
$env:Path = ($runtimePaths -join ';') + ';' + $env:Path
Push-Location $root
$folder = Join-Path $root ('results/integrated-' + (Get-Date -Format yyyyMMdd-HHmmss))
New-Item -ItemType Directory -Force $folder | Out-Null
$rows = [Collections.Generic.List[object]]::new()
function Run-Step($Name, [scriptblock]$Action) {
    & $Action *>&1 | Tee-Object (Join-Path $folder ($Name + '.log'))
    $code = $LASTEXITCODE
    $rows.Add(@{name=$Name;exit_code=$code})
    if ($code -ne 0) { throw "$Name failed: $code" }
}
try {
    Run-Step 'core' { & ./build/core-mingw/core_unit_tests.exe }
    Run-Step 'cli' { & $Python -B -m unittest discover -s tests -p test_cli.py }
    Run-Step 'dashboard' { & $Python -B tests/dashboard_truth.py }
    Run-Step 'persistent' { & $Python -B tests/ab_persistent_mount_truth.py --mount-exe build/windows-fs/proj62_mount.exe --core-cli build/core-mingw/proj62_core.exe --output (Join-Path $folder 'persistent.json') }
    Run-Step 'fault' { & $Python -B tests/b_fault_recovery_truth.py --cli (Join-Path $root 'build/core-mingw/proj62_core.exe') --output (Join-Path $folder 'fault.json') }
    if (Test-Path -LiteralPath (Join-Path $root '.git')) {
        Run-Step 'git-integrity' { & git fsck --full --no-dangling }
    } else {
        Run-Step 'archive-integrity' { & $Python -B tests/check_release_manifest.py }
    }
} finally {
    $rows | ConvertTo-Json -Depth 5 | Set-Content (Join-Path $folder 'summary.json') -Encoding utf8
    Write-Host "Evidence: $folder"
    $env:Path = $originalPath
    Pop-Location
}
