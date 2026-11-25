[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$demoRoot = Join-Path $root 'artifacts/demo/workspace'
$events = Join-Path $root 'artifacts/demo/events.jsonl'
$truth = Join-Path $root 'artifacts/demo/truth.jsonl'
$runId = [guid]::NewGuid().ToString()

Push-Location $root
try {
    if (Test-Path -LiteralPath $demoRoot) { Remove-Item -LiteralPath $demoRoot -Recurse -Force }
    New-Item -ItemType Directory -Path $demoRoot -Force | Out-Null
    Copy-Item -LiteralPath 'fixtures/repair-task/parser.py' -Destination $demoRoot
    Copy-Item -LiteralPath 'fixtures/repair-task/test_parser.py' -Destination $demoRoot
    Remove-Item -LiteralPath $events,$truth -Force -ErrorAction SilentlyContinue

    python -m src.cli.proj62c truth --output $truth --run-id $runId --case before --operation observe --path (Join-Path $demoRoot 'parser.py') --session alpha --tool python
    python -m src.cli.proj62c session run --run-id $runId --session alpha --actor agent --branch main --events $events --cwd $demoRoot -- python (Join-Path $root 'tests/helpers/deterministic_repair.py')
    if ($LASTEXITCODE -ne 0) { throw "Repair worker failed: $LASTEXITCODE" }
    python -m src.cli.proj62c session run --run-id $runId --session beta --actor agent --branch main --events $events --cwd $demoRoot -- python -m unittest -v test_parser.py
    if ($LASTEXITCODE -ne 0) { throw "Fixture test failed: $LASTEXITCODE" }
    python -m src.cli.proj62c truth --output $truth --run-id $runId --case after --operation observe --path (Join-Path $demoRoot 'parser.py') --session beta --tool python
    python -m src.cli.proj62c summarize --events $events
    Write-Host "Demo completed. Evidence: $($events)"
}
finally {
    Pop-Location
}
