# SPDX-License-Identifier: GPL-3.0-or-later
# Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path
from typing import Any, Sequence

from .windows_job import ProcessJob, process_identity, resume_suspended_process


def utc_now() -> str:
    from datetime import datetime, timezone

    return datetime.now(timezone.utc).isoformat(timespec="milliseconds").replace("+00:00", "Z")


def append_jsonl(path: Path, record: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = (json.dumps(record, ensure_ascii=False, sort_keys=True) + "\n").encode("utf-8")
    with path.open("ab", buffering=0) as stream:
        stream.write(payload)
        os.fsync(stream.fileno())


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def base_event(kind: str, run_id: str) -> dict[str, Any]:
    return {"schema": "proj62.c-event/v1", "kind": kind, "run_id": run_id, "utc": utc_now()}


def wait_for(path: Path, process: subprocess.Popen[Any], timeout: float) -> None:
    deadline = time.monotonic() + timeout
    while not path.exists():
        if process.poll() is not None:
            raise RuntimeError(f"gate process exited before readiness: {process.returncode}")
        if time.monotonic() >= deadline:
            process.kill()
            raise TimeoutError(f"timed out waiting for {path}")
        time.sleep(0.01)


def pipe_rpc(
    core_cli: str,
    pipe: str,
    request: dict[str, Any],
    timeout: float = 10,
    require_ok: bool = True,
) -> dict[str, Any]:
    completed = subprocess.run(
        [core_cli, "pipe-call", "--pipe", pipe, "--json", json.dumps(request, separators=(",", ":"))],
        check=False,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    stream = completed.stdout.strip() or completed.stderr.strip()
    try:
        response = json.loads(stream)
    except json.JSONDecodeError as error:
        raise RuntimeError(f"invalid response from B control plane: {stream}") from error
    if require_ok and (completed.returncode != 0 or response.get("status") != "ok"):
        raise RuntimeError(f"B control plane rejected request: {response}")
    return response


def run_registered_process(args: argparse.Namespace, command: list[str], events: Path, run_id: str) -> int:
    """Create the real command suspended, register its OS identity with B, then release it."""
    if os.name != "nt":
        raise RuntimeError("online process registration currently requires Windows")
    creationflags = getattr(subprocess, "CREATE_SUSPENDED", 0x00000004)
    child: subprocess.Popen[Any] | None = None
    started = time.perf_counter_ns()
    with ProcessJob() as job:
        try:
            child = subprocess.Popen(command, cwd=os.path.abspath(args.cwd), creationflags=creationflags)
            job.add_root(child.pid)
            identity = process_identity(child.pid)
            task_id = args.task or run_id
            tool = args.tool or Path(command[0]).name
            response = pipe_rpc(
                args.core_cli,
                args.pipe,
                {
                    "protocol_version": 1,
                    "op": "register_session",
                    "pid": child.pid,
                    "created_filetime": int(identity["created_filetime"]),
                    "session": args.session,
                    "task_id": task_id,
                    "tool": tool,
                },
                timeout=args.gate_timeout,
            )
            registration = base_event("session_registered", run_id)
            registration.update(
                {
                    "session_id": args.session,
                    "task_id": task_id,
                    "actor": args.actor,
                    "branch_id": args.branch,
                    "root": identity,
                    "root_pid": child.pid,
                    "root_process_start_ns": None,
                    "launcher": identity["executable"],
                    "command": command,
                    "cwd": os.path.abspath(args.cwd),
                    "evidence": "b_named_pipe_verified_process_registration",
                    "control_plane": {"pipe": args.pipe, "response": response},
                }
            )
            append_jsonl(events, registration)
            resumed_threads = resume_suspended_process(child.pid)
            try:
                exit_code = child.wait(timeout=args.timeout)
                timed_out = False
            except subprocess.TimeoutExpired:
                child.kill()
                exit_code = child.wait()
                timed_out = True
            notifications = job.notifications()
        except Exception:
            if child is not None and child.poll() is None:
                child.kill()
                child.wait()
            raise

    finished = base_event("session_finished", run_id)
    finished.update(
        {
            "session_id": args.session,
            "root_pid": identity["pid"],
            "exit_code": exit_code,
            "timed_out": timed_out,
            "elapsed_ms": round((time.perf_counter_ns() - started) / 1_000_000, 3),
            "job_notifications": notifications,
            "command_process": identity,
            "resumed_threads": resumed_threads,
        }
    )
    append_jsonl(events, finished)
    if args.registration:
        path = Path(args.registration).resolve()
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            json.dumps(
                {
                    "schema": "proj62.session-registration/v1",
                    "run_id": run_id,
                    "session_id": args.session,
                    "task_id": task_id,
                    "branch_id": args.branch,
                    "actor": args.actor,
                    "root": identity,
                    "command_process": identity,
                    "job_notifications": notifications,
                    "command": command,
                    "cwd": os.path.abspath(args.cwd),
                    "exit_code": exit_code,
                    "timed_out": timed_out,
                    "control_plane": {"pipe": args.pipe, "response": response},
                },
                ensure_ascii=False,
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
    return 124 if timed_out else exit_code


def run_session(args: argparse.Namespace) -> int:
    command: list[str] = list(args.command)
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        raise ValueError("a command is required after --")

    events = Path(args.events).resolve()
    run_id = args.run_id or str(uuid.uuid4())
    if args.pipe:
        if not args.core_cli:
            raise ValueError("--core-cli is required with --pipe")
        return run_registered_process(args, command, events, run_id)
    with tempfile.TemporaryDirectory(prefix="proj62-gate-") as temp_dir:
        gate_dir = Path(temp_dir)
        ready = gate_dir / "ready.json"
        release = gate_dir / "release"
        child_record = gate_dir / "child.json"
        gate_cmd = [
            sys.executable,
            "-m",
            "src.cli.proj62c",
            "_gate",
            "--ready",
            str(ready),
            "--release",
            str(release),
            "--cwd",
            os.path.abspath(args.cwd),
            "--child-record",
            str(child_record),
            "--",
            *command,
        ]
        with ProcessJob() as job:
            gate = subprocess.Popen(gate_cmd)
            wait_for(ready, gate, args.gate_timeout)
            ready_data = json.loads(ready.read_text(encoding="utf-8"))
            job.add_root(gate.pid)
            root = process_identity(gate.pid)
            registration = base_event("session_registered", run_id)
            registration.update(
                {
                    "session_id": args.session,
                    "actor": args.actor,
                    "branch_id": args.branch,
                    "root": root,
                    "root_pid": root["pid"],
                    "root_process_start_ns": ready_data["process_start_ns"],
                    "launcher": root["executable"],
                    "command": command,
                    "cwd": os.path.abspath(args.cwd),
                    "evidence": "c_launcher_gate_and_job",
                }
            )
            append_jsonl(events, registration)
            release.write_text(run_id, encoding="ascii")
            started = time.perf_counter_ns()
            try:
                exit_code = gate.wait(timeout=args.timeout)
                timed_out = False
            except subprocess.TimeoutExpired:
                gate.kill()
                exit_code = gate.wait()
                timed_out = True
            job_notifications = job.notifications()
            command_process = (
                json.loads(child_record.read_text(encoding="utf-8")) if child_record.exists() else None
            )
        finished = base_event("session_finished", run_id)
        finished.update(
            {
                "session_id": args.session,
                "root_pid": ready_data["pid"],
                "exit_code": exit_code,
                "timed_out": timed_out,
                "elapsed_ms": round((time.perf_counter_ns() - started) / 1_000_000, 3),
                "job_notifications": job_notifications,
                "command_process": command_process,
            }
        )
        append_jsonl(events, finished)
        if args.registration:
            registration_path = Path(args.registration).resolve()
            registration_path.parent.mkdir(parents=True, exist_ok=True)
            report = {
                "schema": "proj62.session-registration/v1",
                "run_id": run_id,
                "session_id": args.session,
                "branch_id": args.branch,
                "actor": args.actor,
                "root": root,
                "command_process": command_process,
                "job_notifications": job_notifications,
                "command": command,
                "cwd": os.path.abspath(args.cwd),
                "exit_code": exit_code,
                "timed_out": timed_out,
            }
            registration_path.write_text(
                json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8"
            )
        return 124 if timed_out else exit_code


def gate_main(args: argparse.Namespace) -> int:
    command: list[str] = list(args.command)
    if command and command[0] == "--":
        command = command[1:]
    ready = Path(args.ready)
    release = Path(args.release)
    ready.write_text(
        json.dumps(
            {
                "pid": os.getpid(),
                "process_start_ns": time.time_ns(),
                "executable": sys.executable,
            }
        ),
        encoding="utf-8",
    )
    deadline = time.monotonic() + 30
    while not release.exists():
        if time.monotonic() >= deadline:
            return 125
        time.sleep(0.01)
    child = subprocess.Popen(command, cwd=args.cwd)
    child_identity = process_identity(child.pid)
    Path(args.child_record).write_text(
        json.dumps(child_identity, ensure_ascii=False), encoding="utf-8"
    )
    return child.wait()


def record_truth(args: argparse.Namespace) -> int:
    path = Path(args.path).resolve()
    record = base_event("truth_observation", args.run_id)
    record.update(
        {
            "case_id": args.case,
            "operation": args.operation,
            "path": str(path),
            "exists": path.exists(),
            "sha256": sha256_file(path) if path.is_file() else None,
            "size": path.stat().st_size if path.is_file() else None,
            "expected_session": args.session,
            "expected_tool": args.tool,
        }
    )
    append_jsonl(Path(args.output).resolve(), record)
    print(json.dumps(record, ensure_ascii=False, indent=2))
    return 0


def summarize(args: argparse.Namespace) -> int:
    path = Path(args.events)
    records = [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]
    by_kind: dict[str, int] = {}
    for record in records:
        by_kind[record.get("kind", "unknown")] = by_kind.get(record.get("kind", "unknown"), 0) + 1
    output = {"file": str(path.resolve()), "records": len(records), "by_kind": by_kind}
    print(json.dumps(output, ensure_ascii=False, indent=2, sort_keys=True))
    return 0


def workspace_call(args: argparse.Namespace) -> int:
    if args.request:
        request = json.loads(args.request)
        if not isinstance(request, dict):
            raise ValueError("--request must be a JSON object")
    else:
        if not args.op:
            raise ValueError("supply --op or --request")
        request = {"protocol_version": 1, "op": args.op}
    for item in args.field:
        if "=" not in item:
            raise ValueError(f"--field must use key=value syntax: {item}")
        key, raw = item.split("=", 1)
        if not key:
            raise ValueError("--field key cannot be empty")
        try:
            request[key] = json.loads(raw)
        except json.JSONDecodeError:
            request[key] = raw
    response = pipe_rpc(args.core_cli, args.pipe, request, timeout=args.timeout, require_ok=False)
    if args.events:
        event = base_event("workspace_rpc", args.run_id or str(uuid.uuid4()))
        event.update({"pipe": args.pipe, "request": request, "response": response})
        append_jsonl(Path(args.events).resolve(), event)
    print(json.dumps(response, ensure_ascii=False, indent=2))
    return 0 if response.get("status") == "ok" else 1


def benchmark(args: argparse.Namespace) -> int:
    root = Path(args.output).resolve()
    root.mkdir(parents=True, exist_ok=True)
    samples: list[float] = []
    payload = bytes((i % 251 for i in range(args.bytes)))
    for index in range(args.iterations):
        target = root / f"sample-{index}.bin"
        started = time.perf_counter_ns()
        target.write_bytes(payload)
        with target.open("rb") as stream:
            while stream.read(1024 * 1024):
                pass
        samples.append((time.perf_counter_ns() - started) / 1_000_000)
    result = {
        "schema": "proj62.benchmark/v1",
        "condition": args.condition,
        "iterations": args.iterations,
        "bytes_per_iteration": args.bytes,
        "elapsed_ms": samples,
        "median_ms": statistics.median(samples),
        "min_ms": min(samples),
        "max_ms": max(samples),
        "environment": {
            "platform": platform.platform(),
            "python": platform.python_version(),
        },
        "utc": utc_now(),
    }
    result_path = root / f"benchmark-{args.condition}.json"
    result_path.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


def environment(args: argparse.Namespace) -> int:
    commands = {name: shutil.which(name) for name in ("git", "python", "pwsh", "powershell", "codex")}
    result = {
        "schema": "proj62.environment/v1",
        "utc": utc_now(),
        "platform": platform.platform(),
        "python": sys.version,
        "commands": commands,
    }
    path = Path(args.output)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(result, ensure_ascii=False, indent=2))
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="proj62c", description="proj62 C-side launcher and evaluator")
    sub = parser.add_subparsers(dest="action", required=True)

    session = sub.add_parser("session", help="session operations")
    session_sub = session.add_subparsers(dest="session_action", required=True)
    run = session_sub.add_parser("run", help="register, release and run one session")
    run.add_argument("--session", required=True)
    run.add_argument("--actor", choices=("user", "agent"), required=True)
    run.add_argument("--branch", default="main")
    run.add_argument("--task", help="task id recorded in B's ReadSet")
    run.add_argument("--tool", help="tool label recorded by B")
    run.add_argument("--pipe", help="B/mount Named Pipe name for verified online registration")
    run.add_argument("--core-cli", help="path to proj62_core.exe used as the authenticated pipe client")
    run.add_argument("--run-id")
    run.add_argument("--events", default="artifacts/events.jsonl")
    run.add_argument("--registration", help="write one structured registration report")
    run.add_argument("--cwd", default=".")
    run.add_argument("--timeout", type=float, default=300)
    run.add_argument("--gate-timeout", type=float, default=10)
    run.add_argument("command", nargs=argparse.REMAINDER)
    run.set_defaults(func=run_session)

    truth = sub.add_parser("truth", help="record an independent file observation")
    truth.add_argument("--output", default="artifacts/truth.jsonl")
    truth.add_argument("--run-id", required=True)
    truth.add_argument("--case", required=True)
    truth.add_argument("--operation", required=True)
    truth.add_argument("--path", required=True)
    truth.add_argument("--session")
    truth.add_argument("--tool")
    truth.set_defaults(func=record_truth)

    summary = sub.add_parser("summarize", help="summarize a JSONL evidence file")
    summary.add_argument("--events", required=True)
    summary.set_defaults(func=summarize)

    workspace = sub.add_parser("workspace", help="B workspace management and query operations")
    workspace_sub = workspace.add_subparsers(dest="workspace_action", required=True)
    call = workspace_sub.add_parser("call", help="send one JSON RPC to the mounted B control plane")
    call.add_argument("--core-cli", required=True, help="path to proj62_core.exe")
    call.add_argument("--pipe", required=True, help="mounted workspace Named Pipe name")
    call.add_argument("--op", help="operation such as status, checkpoint, history, diff or verify")
    call.add_argument("--request", help="complete JSON request object; overrides --op")
    call.add_argument(
        "--field",
        action="append",
        default=[],
        metavar="KEY=VALUE",
        help="add a JSON field; VALUE is parsed as JSON when possible",
    )
    call.add_argument("--timeout", type=float, default=10)
    call.add_argument("--events", help="append the request/response to C's JSONL evidence")
    call.add_argument("--run-id")
    call.set_defaults(func=workspace_call)

    bench = sub.add_parser("benchmark", help="run an NTFS I/O baseline")
    bench.add_argument("--output", default="artifacts/bench")
    bench.add_argument("--condition", default="native-ntfs")
    bench.add_argument("--iterations", type=int, default=3)
    bench.add_argument("--bytes", type=int, default=1024 * 1024)
    bench.set_defaults(func=benchmark)

    env = sub.add_parser("environment", help="capture reproducibility metadata")
    env.add_argument("--output", default="artifacts/environment.json")
    env.set_defaults(func=environment)

    gate = sub.add_parser("_gate")
    gate.add_argument("--ready", required=True)
    gate.add_argument("--release", required=True)
    gate.add_argument("--cwd", required=True)
    gate.add_argument("--child-record", required=True)
    gate.add_argument("command", nargs=argparse.REMAINDER)
    gate.set_defaults(func=gate_main)
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    try:
        return int(args.func(args))
    except (OSError, ValueError, RuntimeError, TimeoutError) as error:
        print(f"proj62c: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
