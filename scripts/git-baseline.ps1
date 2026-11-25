[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$caseRoot = Join-Path $root 'artifacts/git-baseline/repo'
$resultPath = Join-Path $root 'artifacts/git-baseline/result.json'

Push-Location $root
try {
    if (Test-Path -LiteralPath $caseRoot) { Remove-Item -LiteralPath $caseRoot -Recurse -Force }
    New-Item -ItemType Directory -Path $caseRoot -Force | Out-Null
    Copy-Item -LiteralPath 'fixtures/repair-task/parser.py' -Destination $caseRoot
    Copy-Item -LiteralPath 'fixtures/repair-task/test_parser.py' -Destination $caseRoot

    git -C $caseRoot init -q
    git -C $caseRoot config user.name 'proj62-evaluator'
    git -C $caseRoot config user.email 'proj62@example.invalid'
    git -C $caseRoot add --all
    git -C $caseRoot commit -qm 'fixture baseline'
    $headBefore = git -C $caseRoot rev-parse HEAD

    Push-Location $caseRoot
    try {
        python (Join-Path $root 'tests/helpers/deterministic_repair.py')
        if ($LASTEXITCODE -ne 0) { throw "repair helper failed: $LASTEXITCODE" }
    }
    finally { Pop-Location }

    $status = @(git -C $caseRoot status --porcelain=v1)
    $fsckOutput = @(git -C $caseRoot fsck --full)
    if ($LASTEXITCODE -ne 0) { throw "git fsck failed: $LASTEXITCODE" }
    $headAfter = git -C $caseRoot rev-parse HEAD
    $result = [ordered]@{
        schema = 'proj62.git-baseline/v1'
        utc = [DateTimeOffset]::UtcNow.ToString('o')
        repository = $caseRoot
        head_before = $headBefore
        head_after = $headAfter
        head_unchanged = ($headBefore -eq $headAfter)
        status = $status
        fsck_ok = $true
        fsck_output = $fsckOutput
    }
    New-Item -ItemType Directory -Path (Split-Path -Parent $resultPath) -Force | Out-Null
    $result | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $resultPath -Encoding utf8
    $result | ConvertTo-Json -Depth 4
}
finally {
    Pop-Location
}
