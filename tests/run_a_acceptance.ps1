param(
    [string] $Drive = 'W:',
    [Parameter(Mandatory)][string] $AgentExecutable
)

$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$run = Join-Path $project ('results/a-acceptance-' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
New-Item -ItemType Directory -Path $run | Out-Null
$reportPath = Join-Path $run 'acceptance.json'
$report = [ordered]@{
    scope = 'A independent Windows adapter delivery with memory backend'
    source_commit = (& git -C $project rev-parse HEAD)
    local_changes = @(& git -C $project -c core.quotePath=false status --short)
    started_utc = [DateTime]::UtcNow.ToString('o')
    windows_build = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion').CurrentBuild
    python = (& python --version)
    agent = (& $AgentExecutable --version)
    cases = @()
    pending_integration = @('B persistent backend and restore transaction', 'C production session launcher',
                            'Second Windows machine reproduction')
    known_limits = @('Native Codex sandbox write denied; fixture MCP tools tested',
                      'Kernel-rejected requests can precede filesystem callbacks')
    result = 'RUNNING'
}
try {
    Push-Location $project
    try {
        & (Join-Path $project 'src/windows-fs/build.ps1') | Out-Host
        if ($LASTEXITCODE -ne 0) { throw 'Mount build failed.' }
        $report['mount_sha256'] = (Get-FileHash (Join-Path $project 'build/windows-fs/proj62_mount.exe')).Hash
        & g++ -std=c++20 -Wall -Wextra -Werror (Join-Path $PSScriptRoot 'workspace_io_contract.cpp') -o (Join-Path $run 'workspace_io_contract.exe')
        if ($LASTEXITCODE -ne 0) { throw 'Backend contract build failed.' }
        & (Join-Path $run 'workspace_io_contract.exe') | Tee-Object -FilePath (Join-Path $run 'contract.txt') | Out-Host
        if ($LASTEXITCODE -ne 0) { throw 'Backend contract failed.' }
        $cases = @(
            @{Name='version_transition'; Args=@(); Repeats=1},
            @{Name='root_creation'; Args=@('-RootCreation'); Repeats=1},
            @{Name='root_namespace'; Args=@('-RootNamespace'); Repeats=1},
            @{Name='namespace_race'; Args=@('-NamespaceRace'); Repeats=1},
            @{Name='delete_evidence'; Args=@('-DeleteEvidence'); Repeats=1},
            @{Name='directory_toolchain'; Args=@('-DirectoryWorkflow'); Repeats=1},
            @{Name='git_external'; Args=@('-GitWorkflow'); Repeats=1},
            @{Name='git_internal'; Args=@('-GitWorkflow','-InTreeGit'); Repeats=1},
            @{Name='tool_attribution'; Args=@('-Attribution','-TrackJob'); Repeats=1},
            @{Name='inherited_handle'; Args=@('-InheritedHandle'); Repeats=1},
            @{Name='mapped_read'; Args=@('-MappedRead'); Repeats=1},
            @{Name='client_termination'; Args=@('-ClientTermination'); Repeats=1},
            @{Name='mount_restart'; Args=@('-MountRestart'); Repeats=1},
            @{Name='cross_session'; Args=@('-CrossSession'); Repeats=3},
            @{Name='maintenance'; Args=@('-Maintenance'); Repeats=3},
            @{Name='failure_audit'; Args=@('-FailureAudit'); Repeats=3},
            @{Name='benchmark'; Args=@('-Benchmark','-BenchmarkFiles','1000','-BenchmarkRepeats','3'); Repeats=1},
            @{Name='real_agent_pair'; Args=@('-AgentPair','-AgentFixtureTools','-AgentExecutable',$AgentExecutable); Repeats=1}
        )
        foreach ($case in $cases) {
            foreach ($iteration in 1..$case.Repeats) {
                $timer = [Diagnostics.Stopwatch]::StartNew()
                $log = Join-Path $run ($case.Name + '-' + $iteration + '.txt')
                & pwsh -NoProfile -File (Join-Path $PSScriptRoot 'run_m1_mount.ps1') -Drive $Drive @($case.Args) 2>&1 |
                    Tee-Object -FilePath $log | Out-Host
                $exitCode = $LASTEXITCODE
                $evidenceLine = Get-Content -LiteralPath $log | Where-Object { $_ -like 'Evidence directory: *' } | Select-Object -Last 1
                $evidence = if ($evidenceLine) { $evidenceLine.Substring('Evidence directory: '.Length) } else { $null }
                $report.cases += [ordered]@{name=$case.Name; iteration=$iteration; exit_code=$exitCode;
                    evidence=$evidence; duration_ms=$timer.Elapsed.TotalMilliseconds}
                $report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
                if ($exitCode -ne 0 -or -not $evidence) { throw ('Acceptance failed: ' + $case.Name) }
            }
        }
        if ([IO.DriveInfo]::GetDrives().Name -contains ($Drive + '\')) { throw 'Test drive still attached.' }
        $report.result = 'PASS'
    } finally {
        Pop-Location
    }
} catch {
    $report.result = 'FAIL'
    $report['error'] = $_.ToString()
    throw
} finally {
    $report['finished_utc'] = [DateTime]::UtcNow.ToString('o')
    $report['source_files'] = @(Get-ChildItem (Join-Path $project 'src'), (Join-Path $project 'contracts'), $PSScriptRoot -Recurse -File |
        Where-Object { $_.Extension -in @('.cpp', '.hpp', '.py', '.ps1') } |
        ForEach-Object { [ordered]@{path=$_.FullName.Substring($project.Length + 1); sha256=(Get-FileHash $_.FullName).Hash} })
    $report | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $reportPath -Encoding utf8
    Write-Output ('Acceptance report: ' + $reportPath)
}
