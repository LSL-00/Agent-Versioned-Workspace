[CmdletBinding()]
param(
    [ValidatePattern('^[D-Zd-z]:$')]
    [string]$Drive = 'W:',
    [switch]$SkipMount,
    [switch]$WithAgent,
    [string]$AgentExecutable
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$run = Join-Path $root ('artifacts/c-acceptance-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Path $run -Force | Out-Null
$steps = [Collections.Generic.List[object]]::new()

function Invoke-AcceptanceStep {
    param([string]$Name, [scriptblock]$Action)
    $timer = [Diagnostics.Stopwatch]::StartNew()
    try {
        & $Action
        $steps.Add([ordered]@{ name=$Name; status='PASS'; elapsed_ms=$timer.Elapsed.TotalMilliseconds })
    }
    catch {
        $steps.Add([ordered]@{ name=$Name; status='FAIL'; elapsed_ms=$timer.Elapsed.TotalMilliseconds; error=$_.Exception.Message })
        throw
    }
}

Push-Location $root
try {
    Invoke-AcceptanceStep 'c_build' { & ./scripts/build.ps1 }
    Invoke-AcceptanceStep 'c_unit_tests' { & ./scripts/test.ps1 }
    Invoke-AcceptanceStep 'c_launcher_demo' { & ./scripts/demo.ps1 }
    Invoke-AcceptanceStep 'git_native_baseline' { & ./scripts/git-baseline.ps1 }
    $coreCli = Join-Path $root 'build\core-mingw\proj62_core.exe'
    if (Test-Path -LiteralPath $coreCli) {
        Invoke-AcceptanceStep 'c_b_named_pipe_registration' {
            & python -B ./tests/c_b_pipe_integration.py --core-cli $coreCli --output (Join-Path $run 'c-b-pipe-integration.json')
            if ($LASTEXITCODE -ne 0) { throw "C/B Named Pipe integration failed: $LASTEXITCODE" }
        }
    }

    if ($WithAgent -and $SkipMount) {
        Invoke-AcceptanceStep 'real_agent_native_baseline' {
            $nativeArgs = @{}
            if ($AgentExecutable) { $nativeArgs.AgentExecutable = $AgentExecutable }
            & ./scripts/agent-baseline.ps1 @nativeArgs
        }
    }

    if (-not $SkipMount) {
        Invoke-AcceptanceStep 'windows_mount_build' { & ./src/windows-fs/build.ps1 }
        Invoke-AcceptanceStep 'ab_contract' {
            New-Item -ItemType Directory -Path build -Force | Out-Null
            & g++ -std=c++20 -Wall -Wextra -Werror ./tests/workspace_io_contract.cpp -o ./build/workspace_io_contract.exe
            if ($LASTEXITCODE -ne 0) { throw "contract build failed: $LASTEXITCODE" }
            & ./build/workspace_io_contract.exe
            if ($LASTEXITCODE -ne 0) { throw "contract test failed: $LASTEXITCODE" }
        }
        Invoke-AcceptanceStep 'c_launcher_mounted_attribution' {
            & pwsh -NoProfile -File ./tests/run_m1_mount.ps1 -Drive $Drive -CLauncher
            if ($LASTEXITCODE -ne 0) { throw "C launcher mount case failed: $LASTEXITCODE" }
        }
        Invoke-AcceptanceStep 'mounted_cross_session' {
            & pwsh -NoProfile -File ./tests/run_m1_mount.ps1 -Drive $Drive -CrossSession
            if ($LASTEXITCODE -ne 0) { throw "cross-session mount case failed: $LASTEXITCODE" }
        }
        Invoke-AcceptanceStep 'mounted_git' {
            & pwsh -NoProfile -File ./tests/run_m1_mount.ps1 -Drive $Drive -GitWorkflow -InTreeGit
            if ($LASTEXITCODE -ne 0) { throw "mounted Git case failed: $LASTEXITCODE" }
        }
        if ($WithAgent) {
            Invoke-AcceptanceStep 'real_agent_repair' {
                $arguments = @('-NoProfile', '-File', './tests/run_m1_mount.ps1', '-Drive', $Drive,
                               '-AgentRepair', '-AgentFixtureTools')
                if ($AgentExecutable) { $arguments += @('-AgentExecutable', $AgentExecutable) }
                & pwsh @arguments
                if ($LASTEXITCODE -ne 0) { throw "mounted Agent case failed: $LASTEXITCODE" }
            }
        }
    }
}
finally {
    $failed = @($steps | Where-Object status -eq 'FAIL').Count
    $report = [ordered]@{
        schema = 'proj62.c-acceptance/v1'
        utc = [DateTimeOffset]::UtcNow.ToString('o')
        drive = $Drive
        skip_mount = [bool]$SkipMount
        with_agent = [bool]$WithAgent
        result = if ($failed) { 'FAIL' } else { 'PASS' }
        steps = $steps
    }
    $reportPath = Join-Path $run 'acceptance.json'
    $report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
    Pop-Location
    Write-Host "C acceptance report: $reportPath"
}
