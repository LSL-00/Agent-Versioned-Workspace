"""Ground truth for two independent PowerShell sessions and their tools."""
import argparse
import base64
from contextlib import nullcontext
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

SESSION_COMMAND = r"""
$ErrorActionPreference = 'Stop'
Set-Location -LiteralPath $env:PROJ62_ROOT
$sessionProcess = Get-Process -Id $PID
$tools = @('python')
if ($env:PROJ62_SESSION -eq 'beta') { $tools += 'git' }
$results = foreach ($tool in $tools) {
    $start = [DateTime]::UtcNow.ToString('o')
    $out = Join-Path $env:PROJ62_LOG ($env:PROJ62_SESSION + '-' + $tool + '.out')
    $err = $out + '.err'
    if ($tool -eq 'python') {
        $exe = $env:PROJ62_PYTHON
        $command = '"' + $env:PROJ62_SCRIPT + '" --read-child'
    } else {
        $exe = $env:PROJ62_GIT
        $command = 'hash-object --no-filters -- sample.bin'
    }
    $process = Start-Process -FilePath $exe -ArgumentList $command -WorkingDirectory $env:PROJ62_ROOT -PassThru -Wait -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err
    [ordered]@{tool=$tool; executable=$exe; pid=$process.Id; parent_pid=$PID; launch_utc=$start; exit_code=$process.ExitCode; stdout=[IO.File]::ReadAllText($out).Trim(); stderr=[IO.File]::ReadAllText($err).Trim()}
}
[ordered]@{session=$env:PROJ62_SESSION; shell_pid=$PID; shell_created_filetime=$sessionProcess.StartTime.ToFileTimeUtc().ToString(); tools=@($results)} | ConvertTo-Json -Depth 6 -Compress
"""


def read_child():
    with open("sample.bin", "rb", buffering=0) as stream:
        reads = []
        for attempt in range(1, 3):
            stream.seek(1)
            data = stream.read(2)
            reads.append({"attempt": attempt, "offset": 1, "length": len(data),
                          "bytes_hex": data.hex(), "time_ns": time.time_ns()})
        print(json.dumps({"pid": os.getpid(), "parent_pid": os.getppid(),
                          "reads": reads}))


def run(root, existing_sample=False, git_executable=None, track_job=False):
    content = b"ABCD"
    git_hash = hashlib.sha1(b"blob 4\0" + content).hexdigest()
    git = str(git_executable.resolve(strict=True)) if git_executable else shutil.which("git")
    shell = shutil.which("pwsh") or shutil.which("powershell")
    if not git or not shell:
        raise RuntimeError("Git and PowerShell must be available on PATH")
    encoded = base64.b64encode(SESSION_COMMAND.encode("utf-16-le")).decode("ascii")
    fixture_dir = nullcontext(str(root)) if existing_sample else tempfile.TemporaryDirectory(
        prefix="proj62-a4-", dir=root
    )
    with fixture_dir as fixture:
        with tempfile.TemporaryDirectory(prefix="proj62-truth-") as logs:
            if not existing_sample:
                (Path(fixture) / "sample.bin").write_bytes(content)
            env = dict(os.environ, PROJ62_ROOT=fixture, PROJ62_LOG=logs,
                       PROJ62_SCRIPT=str(Path(__file__).resolve()),
                       PROJ62_PYTHON=sys.executable, PROJ62_GIT=git)
            sessions = []
            for name in ("alpha", "beta"):
                command = [shell, "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded]
                tool_env = dict(env, PROJ62_SESSION=name, PROJ62_TRACK_JOB=str(int(track_job)))
                git_trace = Path(logs) / (name + "-git-trace.json")
                if track_job:
                    from windows_process_job import ProcessJob
                    tool_env["GIT_TRACE2_EVENT"] = str(git_trace)
                    with ProcessJob() as job:
                        with subprocess.Popen(command, cwd=logs, env=tool_env,
                                              stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                              encoding="utf-8") as process:
                            try:
                                job.add_root(process.pid)
                                result, _ = process.communicate("start\n", timeout=30)
                                if process.returncode:
                                    raise subprocess.CalledProcessError(process.returncode, command)
                            finally:
                                if process.poll() is None:
                                    process.kill()
                                    process.wait()
                        job_events = job.notifications()
                else:
                    result = subprocess.check_output(command, cwd=logs, env=tool_env,
                                                     timeout=30, encoding="utf-8-sig")
                session = json.loads(result.lstrip("\ufeff"))
                if session["session"] != name:
                    raise AssertionError("wrong session")
                for tool in session["tools"]:
                    if tool["exit_code"]:
                        raise RuntimeError(tool["stderr"])
                    if tool["tool"] == "python":
                        observed = json.loads(tool["stdout"])
                        if (observed["pid"], observed["parent_pid"]) != (
                            tool["pid"], session["shell_pid"]
                        ):
                            raise AssertionError("process evidence mismatch")
                        if [(r["offset"], r["bytes_hex"]) for r in observed["reads"]] != [
                            (1, "4243"), (1, "4243")
                        ]:
                            raise AssertionError("unexpected Python read")
                        tool["observed"] = observed
                    elif tool["stdout"] != git_hash:
                        raise AssertionError("unexpected Git blob hash")
                if track_job:
                    session["job_notifications"] = job_events
                    if git_trace.is_file():
                        session["git_trace"] = [json.loads(line) for line in
                                                git_trace.read_text(encoding="utf-8").splitlines()]
                sessions.append(session)
    if sessions[0]["shell_pid"] == sessions[1]["shell_pid"]:
        raise AssertionError("expected separate PowerShell processes")
    return {"result": "PASS", "root": str(root), "fixture": fixture,
            "file_sha256": hashlib.sha256(content).hexdigest(),
            "expected_git_blob": git_hash, "sessions": sessions}


def main():
    if sys.argv[1:] == ["--read-child"]:
        read_child()
        return
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument('--existing-sample', action='store_true')
    parser.add_argument('--git-executable', type=Path)
    parser.add_argument('--track-job', action='store_true')
    args = parser.parse_args()
    root = Path(os.path.abspath(args.root)) if args.existing_sample else args.root.resolve(strict=True)
    report = run(root, args.existing_sample, args.git_executable, args.track_job)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS: 2 PowerShell roots, 2 Python tools, 1 Git tool, 4 checked reads")


if __name__ == "__main__":
    main()
