"""End-to-end check for C's suspended launch and B's trusted session registry."""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import time
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]


def wait_for(path: Path, process: subprocess.Popen[str], timeout: float = 15) -> None:
    deadline = time.monotonic() + timeout
    while not path.exists():
        if process.poll() is not None:
            raise RuntimeError(f"B pipe server exited early: {process.returncode}")
        if time.monotonic() >= deadline:
            raise TimeoutError(f"timed out waiting for {path}")
        time.sleep(0.02)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core-cli", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    work = output.parent / "c-b-pipe-work"
    work.mkdir(parents=True, exist_ok=True)
    ready, stop = work / "ready.json", work / "stop.flag"
    for marker in (ready, stop):
        marker.unlink(missing_ok=True)
    pipe = f"proj62-c-integration-{os.getpid()}"
    server = subprocess.Popen(
        [
            str(args.core_cli.resolve()),
            "pipe-serve",
            "--db",
            str(work / "workspace.db"),
            "--pipe",
            pipe,
            "--ready-file",
            str(ready),
            "--stop-file",
            str(stop),
            "--duration-ms",
            "60000",
        ],
        cwd=ROOT,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    try:
        wait_for(ready, server)
        events, registration = work / "events.jsonl", work / "registration.json"
        command = [
            sys.executable,
            "-m",
            "src.cli.proj62c",
            "session",
            "run",
            "--session",
            "c-pipe-session",
            "--actor",
            "agent",
            "--task",
            "c-pipe-task",
            "--tool",
            "python-integration",
            "--pipe",
            pipe,
            "--core-cli",
            str(args.core_cli.resolve()),
            "--events",
            str(events),
            "--registration",
            str(registration),
            "--",
            sys.executable,
            "-c",
            "print('c-b-registered-child-ok')",
        ]
        completed = subprocess.run(command, cwd=ROOT, check=False, capture_output=True, text=True)
        if completed.returncode != 0:
            raise RuntimeError(f"C registered launch failed: {completed.stderr}")
        status_call = subprocess.run(
            [
                sys.executable,
                "-m",
                "src.cli.proj62c",
                "workspace",
                "call",
                "--core-cli",
                str(args.core_cli.resolve()),
                "--pipe",
                pipe,
                "--op",
                "status",
                "--events",
                str(events),
            ],
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if status_call.returncode != 0:
            raise RuntimeError(f"C workspace call failed: {status_call.stderr}")
        status_response = json.loads(status_call.stdout)
        rejected_call = subprocess.run(
            [
                sys.executable,
                "-m",
                "src.cli.proj62c",
                "workspace",
                "call",
                "--core-cli",
                str(args.core_cli.resolve()),
                "--pipe",
                pipe,
                "--op",
                "checkpoint",
                "--field",
                "name=missing-request-id",
                "--events",
                str(events),
            ],
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        rejected_response = json.loads(rejected_call.stdout)
        record = json.loads(registration.read_text(encoding="utf-8"))
        response = record["control_plane"]["response"]
        assertions = {
            "launch_exit_zero": completed.returncode == 0,
            "registered_before_resume": response.get("status") == "ok",
            "pid_matches": response.get("pid") == record["root"]["pid"],
            "created_filetime_matches": str(response.get("created_filetime"))
            == record["root"]["created_filetime"],
            "session_matches": response.get("session") == "c-pipe-session",
            "task_matches": response.get("task_id") == "c-pipe-task",
            "real_command_is_root": record["root"] == record["command_process"],
            "workspace_status_ok": status_response.get("status") == "ok",
            "workspace_branch_main": status_response.get("branch") == "main",
            "rejected_rpc_is_preserved": rejected_call.returncode == 1
            and rejected_response.get("status") == "access_denied",
        }
        result = {
            "schema": "proj62.c-b-pipe-integration/v1",
            "result": "PASS" if all(assertions.values()) else "FAIL",
            "pipe": pipe,
            "assertions": assertions,
            "registration": record,
        }
        output.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        if result["result"] != "PASS":
            raise AssertionError(assertions)
        print(f"PASS: C suspended launch registered with B -> {output}")
    finally:
        stop.write_text("stop\n", encoding="ascii")
        try:
            stdout, stderr = server.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
            stdout, stderr = server.communicate()
        (work / "server-stdout.txt").write_text(stdout, encoding="utf-8")
        (work / "server-stderr.txt").write_text(stderr, encoding="utf-8")
        if server.returncode != 0:
            raise RuntimeError(f"B pipe server exit was {server.returncode}: {stderr}")


if __name__ == "__main__":
    main()
