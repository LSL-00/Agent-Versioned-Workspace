"""Run three registered actors and a negative control against one file."""
import argparse
import base64
from contextlib import ExitStack, contextmanager
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
import os
from pathlib import Path
from queue import Queue
import shutil
import subprocess
import sys
import tempfile
from threading import Thread
import time

from mapped_read_truth import log_end
from two_process_io import record
from version_transition_truth import write_version
from windows_process_job import ProcessJob, api, close, open_process, require

SHELL = r"""
$ErrorActionPreference = 'Stop'
if ([Console]::ReadLine() -ne 'start') { exit 2 }
& $env:PROJ62_PYTHON -B $env:PROJ62_TEST --worker $env:PROJ62_TARGET
exit $LASTEXITCODE
"""

FILETIME_PTR = C.POINTER(W.FILETIME)
get_process_times = api("GetProcessTimes", W.BOOL, W.HANDLE, FILETIME_PTR,
                        FILETIME_PTR, FILETIME_PTR, FILETIME_PTR)


def process_identity(pid):
    process = require(open_process(0x1000, False, pid))  # QUERY_LIMITED_INFORMATION
    try:
        created, exited, kernel_time, user_time = (W.FILETIME() for _ in range(4))
        require(get_process_times(process, C.byref(created), C.byref(exited),
                                  C.byref(kernel_time), C.byref(user_time)))
        return {"pid": pid, "created_filetime": str((created.dwHighDateTime << 32) | created.dwLowDateTime)}
    finally:
        close(process)


def emit(message):
    print(json.dumps(message), flush=True)


def worker(path):
    emit({"pid": os.getpid()})
    with ExitStack() as handles:
        stream = None
        for command in sys.stdin:
            command = command.strip()
            if command == "read":
                if stream is None:
                    stream = handles.enter_context(path.open("rb", buffering=0))
                stream.seek(1)
                emit(record("read", stream, stream.read(2), 1))
            elif command == "git":
                result = subprocess.run(
                    [os.environ["PROJ62_GIT"], "hash-object", "--no-filters", "--", path.name],
                    cwd=path.parent, check=True, stdout=subprocess.PIPE, text=True, timeout=10,
                )
                info = path.stat()
                emit({"operation": "read", "file_id": info.st_ino, "volume_id": info.st_dev,
                      "offset": 0, "length": info.st_size, "git_blob_sha1": result.stdout.strip(),
                      "time_ns": time.time_ns()})
            else:
                raise ValueError("unknown test command: " + command)


def request(process, replies, command=None):
    if command:
        process.stdin.write(command + "\n")
        process.stdin.flush()
    reply = replies.get(timeout=20)
    if reply is None:
        raise RuntimeError("test worker exited before replying")
    return json.loads(reply)


@contextmanager
def session(job, shell, path, extra_environment):
    env = dict(os.environ, PROJ62_TARGET=str(path), PROJ62_PYTHON=sys.executable,
               PROJ62_TEST=str(Path(__file__).resolve()), **extra_environment)
    encoded = base64.b64encode(SHELL.encode("utf-16-le")).decode("ascii")
    command = [shell, "-NoProfile", "-NonInteractive", "-EncodedCommand", encoded]
    with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          encoding="utf-8", text=True, env=env) as process:
        replies = Queue()

        def relay():
            for line in process.stdout:
                replies.put(line.lstrip("\ufeff"))
            replies.put(None)

        thread = Thread(target=relay, daemon=True)
        thread.start()
        try:
            job.add_root(process.pid)
            root = process_identity(process.pid)
            tool = process_identity(request(process, replies, "start")["pid"])
            yield process, replies, {"root": root, "python": tool}
        finally:
            process.stdin.close()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            thread.join(timeout=5)
        if process.returncode:
            raise RuntimeError("PowerShell test session exited with {}".format(process.returncode))


def negative_reader(path):
    command = [sys.executable, "-B", str(Path(__file__).resolve()), "--worker", str(path)]
    result = subprocess.run(command, input="read\n", stdout=subprocess.PIPE,
                            text=True, timeout=15, check=True)
    ready, event = map(json.loads, result.stdout.splitlines())
    if ready["pid"] != event["pid"]:
        raise AssertionError("negative control changed PID")
    return event


def run(root, callbacks, evidence_dir, git):
    shell = shutil.which("pwsh") or shutil.which("powershell")
    if not shell or not git:
        raise RuntimeError("PowerShell and Git must be available")
    events = []
    user = process_identity(os.getpid())

    def observe(label, actor, tool, action):
        start = time.time_ns()
        before = log_end(callbacks)
        event = action()
        after = log_end(callbacks)
        events.append(dict(event, step=label, actor=actor, tool=tool,
                           window_ns=[start, time.time_ns()], log_window=[before, after]))

    with tempfile.TemporaryDirectory(prefix="proj62-cross-", dir=root) as fixture, \
            tempfile.TemporaryDirectory(prefix="trace-", dir=evidence_dir) as trace_dir, \
            ProcessJob() as alpha_job, ProcessJob() as beta_job:
        path = Path(fixture) / "sample.bin"
        trace = Path(trace_dir) / "git-trace.json"
        with session(alpha_job, shell, path, {}) as (alpha, alpha_replies, alpha_id), \
                session(beta_job, shell, path, {"PROJ62_GIT": str(git), "GIT_TRACE2_EVENT": str(trace)}) as (
                    beta, beta_replies, beta_id):
            observe("initial_write", "user", "python", lambda: write_version(path, "xb", b"ABCD"))
            observe("alpha_first", "alpha", "python", lambda: request(alpha, alpha_replies, "read"))
            observe("overwrite", "user", "python", lambda: write_version(path, "r+b", b"WXYZ"))
            observe("beta_python", "beta", "python", lambda: request(beta, beta_replies, "read"))
            observe("beta_git", "beta", "git", lambda: request(beta, beta_replies, "git"))
            observe("alpha_again", "alpha", "python", lambda: request(alpha, alpha_replies, "read"))
            observe("unregistered", None, "python", lambda: negative_reader(path))
            if alpha.poll() is not None or beta.poll() is not None:
                raise AssertionError("both PowerShell sessions must remain alive through the workload")
        alpha_id["job_notifications"] = alpha_job.notifications()
        beta_id["job_notifications"] = beta_job.notifications()
        beta_id["git_trace"] = [json.loads(line) for line in trace.read_text(encoding="utf-8").splitlines()]

    blob = hashlib.sha1(b"blob 4\0WXYZ").hexdigest()
    expected = [b"ABCD", b"BC", b"WXYZ", b"XY", None, b"XY", b"XY"]
    if ([event.get("bytes_hex") for event in events] != [data.hex() if data else None for data in expected]
            or events[4]["git_blob_sha1"] != blob):
        raise AssertionError("application bytes or Git blob differ from the fixture")
    if not events[0]["file_id"] or len({(e["volume_id"], e["file_id"]) for e in events}) != 1:
        raise AssertionError("cross-session operations must share one file identity")
    if [e.get("pid") for e in events[:4] + events[5:6]] != [
        user["pid"], alpha_id["python"]["pid"], user["pid"],
        beta_id["python"]["pid"], alpha_id["python"]["pid"],
    ]:
        raise AssertionError("application process IDs differ from launched tool processes")
    truth = {"result": "PASS", "root": str(root), "events": events}
    registration = {"user": user, "sessions": {"alpha": alpha_id, "beta": beta_id}}
    return truth, registration


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--root", type=Path)
    mode.add_argument("--worker", type=Path)
    parser.add_argument("--callbacks", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--registration", type=Path)
    parser.add_argument("--git-executable", type=Path)
    args = parser.parse_args()
    if args.worker:
        worker(args.worker)
        return
    if not args.output or not args.registration:
        parser.error("supply --output and --registration")
    git = args.git_executable.resolve(strict=True) if args.git_executable else shutil.which("git")
    truth, registration = run(Path(os.path.abspath(args.root)), args.callbacks, args.output.parent.resolve(), git)
    for path, report in ((args.output, truth), (args.registration, registration)):
        path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS: three actors, two versions, repeated read on one open, and an unregistered control")


if __name__ == "__main__":
    main()
