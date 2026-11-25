param(
    [ValidatePattern('^[D-Zd-z]:$')][string] $Drive = 'W:',
    [string] $WinFspBin,
    [switch] $Attribution,
    [string] $GitExecutable,
    [switch] $TrackJob,
    [switch] $InheritedHandle,
    [switch] $MappedRead,
    [switch] $CrossSession,
    [switch] $Maintenance,
    [switch] $FailureAudit,
    [switch] $AgentRepair,
    [switch] $AgentPair,
    [switch] $CLauncher,
    [string] $AgentExecutable,
    [switch] $AgentFixtureTools,
    [switch] $ClientTermination,
    [switch] $MountRestart,
    [switch] $RootCreation,
    [switch] $RootNamespace,
    [switch] $NamespaceRace,
    [switch] $DeleteEvidence,
    [switch] $DirectoryWorkflow,
    [switch] $GitWorkflow,
    [switch] $InTreeGit,
    [switch] $Benchmark,
    [int] $BenchmarkFiles = 1000,
    [int] $BenchmarkSize = 4096,
    [int] $BenchmarkRepeats = 5,
    [switch] $BenchmarkFlush,
    [switch] $BenchmarkSplit,
    [switch] $BenchmarkNoLog,
    [switch] $BenchmarkLegacyLookup,
    [string] $PersistentDb,
    [string] $Branch = 'main',
    [string] $PipeName,
    [string] $CoreCli
)

$ErrorActionPreference = 'Stop'
if (@($Attribution, $InheritedHandle, $MappedRead, $CrossSession, $Maintenance, $FailureAudit, $AgentRepair, $AgentPair, $CLauncher, $ClientTermination, $MountRestart, $RootCreation, $RootNamespace, $NamespaceRace, $DeleteEvidence, $DirectoryWorkflow, $GitWorkflow, $Benchmark).Where({ $_ }).Count -gt 1) { throw 'Choose one workload per mount.' }
if (($BenchmarkSplit -or $BenchmarkNoLog) -and -not $Benchmark) { throw 'Benchmark diagnostics require Benchmark.' }
if ($BenchmarkLegacyLookup -and -not $BenchmarkSplit) { throw 'Legacy lookup requires split benchmark diagnostics.' }
if ($InTreeGit -and -not $GitWorkflow) { throw 'InTreeGit requires GitWorkflow.' }
if (($AgentFixtureTools -or $AgentExecutable) -and -not ($AgentRepair -or $AgentPair)) { throw 'Agent options require AgentRepair or AgentPair.' }
if ($AgentPair -and -not $AgentFixtureTools) { throw 'AgentPair currently requires AgentFixtureTools.' }
if ($PipeName -and -not $PersistentDb) { throw 'PipeName requires PersistentDb.' }
$project = Split-Path -Parent $PSScriptRoot
if ($CLauncher -and $PersistentDb -and -not $PipeName) {
    $PipeName = 'proj62-c-mounted-' + $PID + '-' + [guid]::NewGuid().ToString('N').Substring(0,8)
}
if ($PipeName -and -not $CoreCli) {
    $CoreCli = Join-Path $project 'build\core-mingw\proj62_core.exe'
}
if ($PipeName -and -not (Test-Path -LiteralPath $CoreCli -PathType Leaf)) {
    throw "B core CLI missing: $CoreCli"
}
$root = $Drive + '\'
if ([IO.DriveInfo]::GetDrives().Name -contains $root -or
    (Get-PSDrive -Name $Drive.Substring(0,1) -ErrorAction SilentlyContinue)) {
    throw "Choose a free drive letter. $Drive is already in use."
}
if (-not $WinFspBin) {
    $install = Get-ItemPropertyValue 'HKLM:\SOFTWARE\WOW6432Node\WinFsp','HKLM:\SOFTWARE\WinFsp' -Name InstallDir -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $install) { $install = Join-Path ${env:ProgramFiles(x86)} 'WinFsp' }
    $WinFspBin = Join-Path $install 'bin'
}
$runtime = Join-Path $WinFspBin 'winfsp-x64.dll'
if (-not (Test-Path -LiteralPath $runtime -PathType Leaf)) {
    throw "WinFsp runtime DLL missing: $runtime"
}
$exe = Join-Path $project 'build\windows-fs\proj62_mount.exe'
if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
    throw 'Build the x64 mount prototype first.'
}
$run = Join-Path $project ('results\m1-mount-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N').Substring(0,8))
New-Item -ItemType Directory -Path $run | Out-Null
$callbacks = Join-Path $run 'callbacks.tsv'
$truth = Join-Path $run 'application-truth.json'
$coverage = Join-Path $run 'callback-coverage.json'
$registration = Join-Path $run 'registration.json'
$agent = if ($AgentRepair -or $AgentPair) {
    if ($AgentExecutable) { (Resolve-Path -LiteralPath $AgentExecutable).Path }
    else { (Get-Command codex.exe -CommandType Application -ErrorAction Stop).Source }
}

$phases = if ($MountRestart) { 'before-restart', 'after-restart' } else { 'normal' }
foreach ($phase in $phases) {
    $phaseDir = $run
    if ($phase -ne 'normal') {
        $phaseDir = Join-Path $run $phase
        New-Item -ItemType Directory -Path $phaseDir | Out-Null
    }
    $config = [Diagnostics.ProcessStartInfo]::new($exe)
    $config.UseShellExecute = $false
    $config.CreateNoWindow = $true
    $config.RedirectStandardInput = $true
    $config.RedirectStandardOutput = $true
    $config.RedirectStandardError = $true
    $config.WorkingDirectory = $project
    $config.ArgumentList.Add($Drive)
    if ($BenchmarkNoLog) {
        $config.ArgumentList.Add('-')
    } else {
        $config.ArgumentList.Add((Join-Path $phaseDir "callbacks.tsv"))
    }
    if ($BenchmarkSplit) { $config.ArgumentList.Add((Join-Path $phaseDir 'profile.json')) }
    if ($BenchmarkLegacyLookup) { $config.ArgumentList.Add('--legacy-directory') }
    if ($PersistentDb) {
        $config.ArgumentList.Add('--db')
        $config.ArgumentList.Add($PersistentDb)
        $config.ArgumentList.Add('--branch')
        $config.ArgumentList.Add($Branch)
        $config.ArgumentList.Add('--seed-sample')
        if ($PipeName) {
            $config.ArgumentList.Add('--pipe')
            $config.ArgumentList.Add($PipeName)
        }
    }
    $config.Environment['Path'] = $WinFspBin + ';' + $env:Path
    $process = [Diagnostics.Process]::Start($config)
    $stdout = $process.StandardOutput.ReadToEndAsync()
    $stderr = $process.StandardError.ReadToEndAsync()

    try {
        $deadline = [Diagnostics.Stopwatch]::StartNew()
        $sample = [IO.Path]::Combine($root, 'sample.bin')
        while (-not [IO.File]::Exists($sample)) {
            if ($process.HasExited -or $deadline.Elapsed.TotalSeconds -ge 15) {
                $visible = [IO.DriveInfo]::GetDrives().Name -join ', '
                try { $stream = [IO.File]::OpenRead($sample); $stream.Dispose(); $diagnosis = 'OpenRead succeeded' }
                catch { $diagnosis = $_.Exception.GetBaseException().Message }
                throw "Mount failed to expose sample.bin. Drives: $visible. $diagnosis. See $run"
            }
            Start-Sleep -Milliseconds 150
        }
        if ($phase -ne 'normal') {
            $before = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($sample))
            $payload = if ($phase -eq 'before-restart') { 'WXYZ' } else { 'QRST' }
            $bytes = [Text.Encoding]::ASCII.GetBytes($payload)
            $stream = [IO.File]::Open($sample, [IO.FileMode]::Open, [IO.FileAccess]::Write)
            try {
                $stream.Write($bytes, 0, $bytes.Length)
                $stream.Flush($true)
            } finally {
                $stream.Dispose()
            }
            $after = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($sample))
            $observation = [ordered]@{
                phase = $phase
                mount_pid = $process.Id
                initial_bytes = $before
                bytes_after_flush = $after
            }
            $expectedBefore = if ($PersistentDb -and $phase -eq 'after-restart') { 'WXYZ' } else { 'ABCD' }
            if ($before -ne $expectedBefore -or $after -ne $payload) {
                $observation | ConvertTo-Json | Set-Content (Join-Path $phaseDir 'observation.json') -Encoding utf8
                throw "Unexpected mounted sample content in $phase (got '$before' expected '$expectedBefore'). See $phaseDir"
            }
            if ($phase -eq 'before-restart') {
                $restartTimer = [Diagnostics.Stopwatch]::StartNew()
                $process.Kill()
                if (-not $process.WaitForExit(5000)) {
                    throw "Forced termination timed out. See $phaseDir"
                }
            } else {
                $observation['kill_to_verified_read_write_ms'] = $restartTimer.Elapsed.TotalMilliseconds
            }
            $coverageExit = 0
        } elseif ($Benchmark) {
            $benchArguments = @('--baseline', $run, '--mount', $root, '--output', $truth,
                                '--files', $BenchmarkFiles, '--size', $BenchmarkSize,
                                '--repeats', $BenchmarkRepeats)
            if ($BenchmarkFlush) { $benchArguments += '--sync' }
            if ($BenchmarkSplit) { $benchArguments += '--split-write' }
            $logging = if ($BenchmarkNoLog) { 'off' } else { 'on' }
            $benchArguments += @('--mount-logging', $logging)
            & python -B (Join-Path $PSScriptRoot 'workspace_benchmark.py') @benchArguments
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Workspace benchmark failed. See $run" }
        } elseif ($GitWorkflow) {
            $gitArguments = @('--root', $root, '--git-only', '--mounted-worktree', '--output', $truth)
            if ($InTreeGit) { $gitArguments += '--in-tree-git' }
            & python -B (Join-Path $PSScriptRoot 'git_and_termination_truth.py') @gitArguments
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Git workflow failed. See $run" }
        } elseif ($DirectoryWorkflow) {
            & python -B (Join-Path $PSScriptRoot 'directory_workflow_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Directory workflow failed. See $run" }
        } elseif ($DeleteEvidence) {
            & python -B (Join-Path $PSScriptRoot 'delete_evidence_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Delete evidence experiment failed. See $run" }
        } elseif ($NamespaceRace) {
            & python -B (Join-Path $PSScriptRoot 'namespace_race_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Namespace race experiment failed. See $run" }
        } elseif ($RootNamespace) {
            & python -B (Join-Path $PSScriptRoot 'root_namespace_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Root namespace experiment failed. See $run" }
        } elseif ($RootCreation) {
            & python -B (Join-Path $PSScriptRoot 'root_creation_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Root creation experiment failed. See $run" }
        } elseif ($ClientTermination) {
            & python -B (Join-Path $PSScriptRoot 'git_and_termination_truth.py') --root $root --termination-only --existing-sample --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Client termination experiment failed. See $run" }
        } elseif ($FailureAudit) {
            & python -B (Join-Path $PSScriptRoot 'failure_audit_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Failure audit workload failed. See $run" }
        } elseif ($Maintenance) {
            $clientConfig = [Diagnostics.ProcessStartInfo]::new((Get-Command python -CommandType Application | Select-Object -First 1).Source)
            $clientConfig.UseShellExecute = $false
            $clientConfig.CreateNoWindow = $true
            $clientConfig.RedirectStandardInput = $true
            $clientConfig.RedirectStandardOutput = $true
            $clientConfig.RedirectStandardError = $true
            foreach ($arg in @('-B', (Join-Path $PSScriptRoot 'maintenance_truth.py'), '--root', $root,
                               '--callbacks', $callbacks, '--output', $truth)) { $clientConfig.ArgumentList.Add($arg) }
            $client = [Diagnostics.Process]::Start($clientConfig)
            $clientError = $client.StandardError.ReadToEndAsync()
            try {
                while ($true) {
                    $lineTask = $client.StandardOutput.ReadLineAsync()
                    if (-not $lineTask.Wait(15000)) { throw 'Maintenance client response timed out.' }
                    $line = $lineTask.GetAwaiter().GetResult()
                    if ($null -eq $line) { break }
                    $message = $line | ConvertFrom-Json
                    if ($message.mount_control) {
                        $process.StandardInput.WriteLine($message.mount_control)
                        $process.StandardInput.Flush()
                        $client.StandardInput.WriteLine('ack')
                        $client.StandardInput.Flush()
                    }
                }
                if (-not $client.WaitForExit(5000) -or $client.ExitCode -ne 0) {
                    throw ('Maintenance client failed: ' + $clientError.GetAwaiter().GetResult())
                }
            } finally {
                if (-not $client.HasExited) { $client.Kill(); $client.WaitForExit() }
                $client.Dispose()
            }
            $coverageExit = 0
        } elseif ($AgentPair) {
            $clients = @()
            try {
                foreach ($label in @('alpha', 'beta')) {
                    $folder = New-Item -ItemType Directory -Path (Join-Path $run $label)
                    $clientConfig = [Diagnostics.ProcessStartInfo]::new((Get-Command python -CommandType Application | Select-Object -First 1).Source)
                    $clientConfig.UseShellExecute = $false
                    $clientConfig.CreateNoWindow = $true
                    $clientConfig.RedirectStandardOutput = $true
                    $clientConfig.RedirectStandardError = $true
                    foreach ($arg in @('-B', (Join-Path $PSScriptRoot 'agent_repair_truth.py'), '--root', $root,
                        '--callbacks', $callbacks, '--output', (Join-Path $folder.FullName 'application-truth.json'),
                        '--codex', $agent, '--use-fixture-tools', '--project-name', ('agent-' + $label))) {
                        $clientConfig.ArgumentList.Add($arg)
                    }
                    $client = [Diagnostics.Process]::Start($clientConfig)
                    $clients += [pscustomobject]@{Process=$client; Output=$client.StandardOutput.ReadToEndAsync();
                        Error=$client.StandardError.ReadToEndAsync(); Folder=$folder.FullName}
                }
                foreach ($client in $clients) {
                    if (-not $client.Process.WaitForExit(220000)) { throw 'Agent pair timed out.' }
                    [IO.File]::WriteAllText((Join-Path $client.Folder 'controller-output.txt'), $client.Output.GetAwaiter().GetResult())
                    [IO.File]::WriteAllText((Join-Path $client.Folder 'controller-error.txt'), $client.Error.GetAwaiter().GetResult())
                    if ($client.Process.ExitCode -ne 0) { throw ('Agent pair member failed. See ' + $client.Folder) }
                }
                & python -B (Join-Path $PSScriptRoot 'check_agent_pair.py') --run $run --output $truth
                $coverageExit = $LASTEXITCODE
                if ($coverageExit -ne 0) { throw 'Agent pair evidence check failed.' }
            } finally {
                foreach ($client in $clients) {
                    if (-not $client.Process.HasExited) { $client.Process.Kill(); $client.Process.WaitForExit() }
                    $client.Process.Dispose()
                }
            }
        } elseif ($AgentRepair) {
            $truthArguments = @('--root', $root, '--callbacks', $callbacks, '--output', $truth, '--codex', $agent)
            if ($AgentFixtureTools) { $truthArguments += '--use-fixture-tools' }
            & python -B (Join-Path $PSScriptRoot 'agent_repair_truth.py') @truthArguments
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -notin @(0, 2)) { throw "Agent repair workload failed. See $run" }
        } elseif ($CLauncher) {
            $cLauncherArgs = @('--root', $root, '--events', (Join-Path $run 'c-events.jsonl'), '--output', $truth)
            if ($PipeName) { $cLauncherArgs += @('--pipe', $PipeName, '--core-cli', $CoreCli) }
            & python -B (Join-Path $PSScriptRoot 'c_launcher_truth.py') @cLauncherArgs
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "C launcher workload failed. See $run" }
        } elseif ($CrossSession) {
            $truthArguments = @('--root', $root, '--callbacks', $callbacks, '--output', $truth, '--registration', $registration)
            if ($GitExecutable) { $truthArguments += @('--git-executable', $GitExecutable) }
            & python -B (Join-Path $PSScriptRoot 'cross_session_truth.py') @truthArguments
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Cross-session workload failed. See $run" }
        } elseif ($MappedRead) {
            & python -B (Join-Path $PSScriptRoot 'mapped_read_truth.py') --root $root --callbacks $callbacks --output $truth
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -ne 0) { throw "Mapped read workload failed. See $run" }
        } elseif ($InheritedHandle) {
            & python -B (Join-Path $PSScriptRoot 'inherited_handle_truth.py') --root $root --output $truth --callbacks $callbacks --coverage $coverage
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -notin @(0, 2) -or -not (Test-Path -LiteralPath $coverage)) { throw "Inherited handle experiment failed. See $run" }
        } elseif ($Attribution) {
            $truthArguments = @('--root', $root, '--existing-sample', '--output', $truth)
            if ($TrackJob) { $truthArguments += '--track-job' }
            if ($GitExecutable) { $truthArguments += @('--git-executable', $GitExecutable) }
            & python -B (Join-Path $PSScriptRoot 'attribution_ground_truth.py') @truthArguments
            if ($LASTEXITCODE -ne 0) { throw "Mounted attribution workload failed. See $run" }
            & python -B (Join-Path $PSScriptRoot 'check_mount_attribution.py') --truth $truth --callbacks $callbacks --output $coverage
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -notin @(0, 2) -or -not (Test-Path -LiteralPath $coverage)) { throw "Attribution comparison failed. See $run" }
        } else {
            & python -B (Join-Path $PSScriptRoot 'version_transition_truth.py') --root $root --existing-sample --output $truth
            if ($LASTEXITCODE -ne 0) { throw "Mounted read test failed. See $run" }
            & python -B (Join-Path $PSScriptRoot 'check_m1_callbacks.py') --truth $truth --callbacks $callbacks --output $coverage
            $coverageExit = $LASTEXITCODE
            if ($coverageExit -notin @(0, 2)) { throw "Callback check failed. See $run" }
        }
    }
    finally {
        if (-not $process.HasExited) {
            try { $process.StandardInput.WriteLine() } catch [IO.IOException] {}
            if (-not $process.WaitForExit(5000)) {
                $process.Kill()
                $process.WaitForExit()
            }
        }
        [IO.File]::WriteAllText((Join-Path $phaseDir 'stdout.txt'), $stdout.GetAwaiter().GetResult())
        [IO.File]::WriteAllText((Join-Path $phaseDir 'stderr.txt'), $stderr.GetAwaiter().GetResult())
        $exitCode = $process.ExitCode
        $process.Dispose()
    }
    $release = [Diagnostics.Stopwatch]::StartNew()
    while ([IO.DriveInfo]::GetDrives().Name -contains $root -and $release.Elapsed.TotalSeconds -lt 5) {
        Start-Sleep -Milliseconds 25
    }
    $released = [IO.DriveInfo]::GetDrives().Name -notcontains $root
    if ($phase -ne 'normal') {
        $observation['exit_code'] = $exitCode
        $observation['drive_released'] = $released
        $observation | ConvertTo-Json | Set-Content (Join-Path $phaseDir 'observation.json') -Encoding utf8
    }
    $expectedExit = if ($phase -eq 'before-restart') { $exitCode -ne 0 } else { $exitCode -eq 0 }
    if (-not $expectedExit -or -not $released) {
        throw "Unexpected exit code or drive still attached. See $phaseDir"
    }
}
"Evidence directory: $run"
if ($MappedRead) {
    & python -B (Join-Path $PSScriptRoot 'mapped_read_truth.py') --compare $truth --callbacks $callbacks --output $coverage
    $coverageExit = $LASTEXITCODE
}
if ($CrossSession) {
    & python -B (Join-Path $PSScriptRoot 'check_cross_session_attribution.py') --truth $truth --registration $registration --callbacks $callbacks --output $coverage
    $coverageExit = $LASTEXITCODE
}
if ($CLauncher) {
    & python -B (Join-Path $PSScriptRoot 'check_c_launcher_attribution.py') --truth $truth --callbacks $callbacks --output $coverage
    $coverageExit = $LASTEXITCODE
}
if (-not $MountRestart -and -not $BenchmarkNoLog) {
    $auditArgs = @('--callbacks', $callbacks, '--branch', $Branch, '--output', (Join-Path $run 'audit-check.json'))
    if ($PersistentDb) { $auditArgs += @('--db', $PersistentDb) }
    & python -B (Join-Path $PSScriptRoot 'check_audit_log.py') @auditArgs
    if ($LASTEXITCODE -ne 0) { throw "Audit log check failed. See $run" }
}
exit $coverageExit
