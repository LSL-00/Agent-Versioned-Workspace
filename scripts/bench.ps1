[CmdletBinding()]
param(
    [ValidateRange(1, 100)]
    [int]$Iterations = 3,
    [ValidateRange(1, 1073741824)]
    [int]$Bytes = 1048576
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    python -m src.cli.proj62c benchmark --output artifacts/bench/native --condition native-ntfs --iterations $Iterations --bytes $Bytes
    if ($LASTEXITCODE -ne 0) { throw "Benchmark failed: $LASTEXITCODE" }
}
finally {
    Pop-Location
}
