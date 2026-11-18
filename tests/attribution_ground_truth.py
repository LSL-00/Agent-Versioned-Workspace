"""Ground truth for two independent PowerShell sessions and their tools."""
import argparse
import base64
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
    $process = Start-Process -FilePath $exe -ArgumentList $command -PassThru -Wait -NoNewWindow -RedirectStandardOutput $out -RedirectStandardError $err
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


def run(root):
    content = b"ABCD"
    git_hash = hashlib.sha1(b"blob 4\0" + content).hexdigest()
    git = shutil.which("git")
    shell = shutil.which("pwsh") or shutil.which("powershell")
    if not git or not shell:
        raise RuntimeError("Git and PowerShell must be available on PATH")
    encoded = base64.b64encode(SESSION_COMMAND.encode("utf-16-le")).decode("ascii")
    with tempfile.TemporaryDirectory(prefix="proj62-a4-", dir=root) as fixture:
        with tempfile.TemporaryDirectory(prefix="proj62-truth-") as logs:
            (Path(fixture) / "sample.bin").write_bytes(content)
            env = dict(os.environ, PROJ62_ROOT=fixture, PROJ62_LOG=logs,
                       PROJ62_SCRIPT=str(Path(__file__).resolve()),
                       PROJ62_PYTHON=sys.executable, PROJ62_GIT=git)
            sessions = []
            for name in ("alpha", "beta"):
                result = subprocess.check_output(
                    [shell, "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded],
                    cwd=logs, env=dict(env, PROJ62_SESSION=name), timeout=30,
                    encoding="utf-8-sig",
                )
                session = json.loads(result)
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
    args = parser.parse_args()
    report = run(args.root.resolve(strict=True))
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS: 2 PowerShell roots, 2 Python tools, 1 Git tool, 4 checked reads")


if __name__ == "__main__":
    main()
