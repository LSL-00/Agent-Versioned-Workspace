param(
    [Parameter(Mandatory)][string] $Baseline,
    [Parameter(Mandatory)][string] $OutputDirectory,
    [string] $Mount
)

$ErrorActionPreference = 'Stop'
$baselinePath = (Resolve-Path -LiteralPath $Baseline).Path
$outputPath = (New-Item -ItemType Directory -Force -Path $OutputDirectory).FullName
$cases = [ordered]@{
    'a3' = 'two_process_io.py'
    'a4' = 'attribution_ground_truth.py'
    'a5' = 'version_transition_truth.py'
    'a6' = 'windows_concurrency_truth.py'
    'a7' = 'git_and_termination_truth.py'
}

function Invoke-PythonTest {
    & python -B @args
    if ($LASTEXITCODE -ne 0) { throw "Experiment failed: $($args[0])" }
}

$benchArguments = @('--baseline', $baselinePath, '--output', (Join-Path $outputPath 'benchmark.json'))
$groups = [ordered]@{ baseline = $baselinePath }
if ($Mount) {
    $mountPath = (Resolve-Path -LiteralPath $Mount).Path
    $groups['mount'] = $mountPath
    $benchArguments += @('--mount', $mountPath)
}
foreach ($group in $groups.Keys) {
    $root = $groups[$group]
    & (Join-Path $PSScriptRoot 'windows_file_smoke.ps1') -Root $root
    foreach ($case in $cases.Keys) {
        Invoke-PythonTest (Join-Path $PSScriptRoot $cases[$case]) --root $root --output (Join-Path $outputPath "$group-$case.json")
    }
}
Invoke-PythonTest (Join-Path $PSScriptRoot 'workspace_benchmark.py') @benchArguments
