[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    python -m compileall -q src tests
    if ($LASTEXITCODE -ne 0) { throw "Python compile check failed: $LASTEXITCODE" }
    python -m src.cli.proj62c environment --output artifacts/environment.json
    if ($LASTEXITCODE -ne 0) { throw "Environment capture failed: $LASTEXITCODE" }
    Write-Host 'Build checks passed.'
}
finally {
    Pop-Location
}
