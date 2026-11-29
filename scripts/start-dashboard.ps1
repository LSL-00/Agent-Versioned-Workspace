param(
    [string] $Directory,
    [string] $Drive = 'W:',
    [int] $Port = 8765,
    [string] $Branch = 'main',
    [string] $Python = 'python'
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
Push-Location -LiteralPath $projectRoot
try {
    $arguments = @('-B', '-m', 'src.dashboard.launch', '--drive', $Drive,
        '--port', "$Port", '--branch', $Branch)
    if ($Directory) { $arguments += @('--directory', $Directory) }
    & $Python @arguments
    if ($LASTEXITCODE -ne 0) { throw "Dashboard exited: $LASTEXITCODE" }
} finally {
    Pop-Location
}
