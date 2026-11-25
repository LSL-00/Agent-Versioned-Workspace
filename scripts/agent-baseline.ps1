[CmdletBinding()]
param(
    [string]$AgentExecutable,
    [int]$Timeout = 180
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$agent = if ($AgentExecutable) {
    (Resolve-Path -LiteralPath $AgentExecutable).Path
} else {
    (Get-Command codex.exe -CommandType Application -ErrorAction Stop | Select-Object -First 1).Source
}
$run = Join-Path $root ('artifacts/agent-baseline-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
$workspace = Join-Path $run 'workspace'
New-Item -ItemType Directory -Path $workspace -Force | Out-Null

Push-Location $root
try {
    python -B ./tests/agent_repair_truth.py --root $workspace --output (Join-Path $run 'application-truth.json') --codex $agent --timeout $Timeout --use-fixture-tools --native-baseline
    if ($LASTEXITCODE -ne 0) { throw "Real Agent baseline failed: $LASTEXITCODE. See $run" }
    Write-Host "Real Agent baseline: $run"
}
finally {
    Pop-Location
}
