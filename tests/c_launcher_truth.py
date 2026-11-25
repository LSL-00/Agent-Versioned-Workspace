"""Exercise C's production launcher with two sessions against one mounted file."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import time


def save(path: Path, value: object) -> None:
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def file_event(step: str, operation: str, path: Path, payload: bytes) -> dict[str, object]:
    info = path.stat()
    return {
        "step": step,
        "operation": operation,
        "pid": os.getpid(),
        "file_id": info.st_ino,
        "volume_id": info.st_dev,
        "offset": 0,
        "length": len(payload),
        "bytes_hex": payload.hex(),
        "time_ns": time.time_ns(),
    }


def alpha_worker(path: Path, ready: Path, release: Path, output: Path) -> None:
    with path.open("rb", buffering=0) as stream:
        first = stream.read(4)
        first_event = file_event("alpha_before", "read", path, first)
        ready.write_text("ready", encoding="ascii")
        deadline = time.monotonic() + 20
        while not release.exists():
            if time.monotonic() >= deadline:
                raise TimeoutError("alpha timed out waiting for beta")
            time.sleep(0.01)
        stream.seek(0)
        second = stream.read(4)
        second_event = file_event("alpha_after", "read", path, second)
    save(output, {"events": [first_event, second_event]})


def beta_worker(path: Path, output: Path) -> None:
    payload = b"WXYZ"
    with path.open("r+b", buffering=0) as stream:
        stream.seek(0)
        transferred = stream.write(payload)
        stream.flush()
        os.fsync(stream.fileno())
    if transferred != len(payload):
        raise IOError(f"short write: {transferred}")
    save(output, {"events": [file_event("beta_write", "write", path, payload)]})


def wait_for(path: Path, process: subprocess.Popen[bytes], timeout: float = 20) -> None:
    deadline = time.monotonic() + timeout
    while not path.exists():
        if process.poll() is not None:
            raise RuntimeError(f"alpha launcher exited early: {process.returncode}")
        if time.monotonic() >= deadline:
            process.kill()
            raise TimeoutError(f"timed out waiting for {path}")
        time.sleep(0.01)


def launcher_command(
    project: Path,
    session: str,
    events: Path,
    registration: Path,
    worker_args: list[str],
    pipe: str | None = None,
    core_cli: Path | None = None,
) -> list[str]:
    command = [
        sys.executable,
        "-m",
        "src.cli.proj62c",
        "session",
        "run",
        "--session",
        session,
        "--actor",
        "agent",
        "--branch",
        "main",
        "--events",
        str(events),
        "--registration",
        str(registration),
        "--cwd",
        str(project),
    ]
    if pipe and core_cli:
        command += [
            "--task",
            f"{session}-mounted-task",
            "--tool",
            "python-mounted-worker",
            "--pipe",
            pipe,
            "--core-cli",
            str(core_cli),
        ]
    command += [
        "--",
        sys.executable,
        "-B",
        str(Path(__file__).resolve()),
        *worker_args,
    ]
    return command


def run(root: Path, output: Path, events: Path, pipe: str | None, core_cli: Path | None) -> dict[str, object]:
    project = Path(__file__).resolve().parents[1]
    target = root / "sample.bin"
    if target.read_bytes() != b"ABCD":
        raise AssertionError("mounted sample must start as ABCD")
    alpha_output, beta_output = output / "alpha.json", output / "beta.json"
    alpha_registration = output / "alpha-registration.json"
    beta_registration = output / "beta-registration.json"
    ready, release = output / "alpha.ready", output / "alpha.release"
    alpha_command = launcher_command(
        project,
        "alpha",
        events,
        alpha_registration,
        ["--alpha-worker", str(target), str(ready), str(release), str(alpha_output)],
        pipe,
        core_cli,
    )
    alpha = subprocess.Popen(alpha_command, cwd=project)
    try:
        wait_for(ready, alpha)
        beta_command = launcher_command(
            project,
            "beta",
            events,
            beta_registration,
            ["--beta-worker", str(target), str(beta_output)],
            pipe,
            core_cli,
        )
        beta = subprocess.run(beta_command, cwd=project, timeout=30, check=False)
        if beta.returncode:
            raise RuntimeError(f"beta launcher failed: {beta.returncode}")
        release.write_text("continue", encoding="ascii")
        alpha_exit = alpha.wait(timeout=30)
        if alpha_exit:
            raise RuntimeError(f"alpha launcher failed: {alpha_exit}")
    finally:
        if alpha.poll() is None:
            alpha.kill()
            alpha.wait()

    alpha_truth = json.loads(alpha_output.read_text(encoding="utf-8"))
    beta_truth = json.loads(beta_output.read_text(encoding="utf-8"))
    observed = [alpha_truth["events"][0], beta_truth["events"][0], alpha_truth["events"][1]]
    if [item["bytes_hex"] for item in observed] != [b"ABCD".hex(), b"WXYZ".hex(), b"WXYZ".hex()]:
        raise AssertionError("unexpected application-visible bytes")
    if len({(item["volume_id"], item["file_id"]) for item in observed}) != 1:
        raise AssertionError("sessions did not use one file identity")
    return {
        "schema": "proj62.c-mounted-truth/v1",
        "result": "PASS",
        "root": str(root),
        "events": observed,
        "registrations": {
            "alpha": json.loads(alpha_registration.read_text(encoding="utf-8")),
            "beta": json.loads(beta_registration.read_text(encoding="utf-8")),
        },
    }


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group(required=True)
    modes.add_argument("--root", type=Path)
    modes.add_argument("--alpha-worker", nargs=4, metavar=("PATH", "READY", "RELEASE", "OUTPUT"))
    modes.add_argument("--beta-worker", nargs=2, metavar=("PATH", "OUTPUT"))
    parser.add_argument("--output", type=Path)
    parser.add_argument("--events", type=Path)
    parser.add_argument("--pipe")
    parser.add_argument("--core-cli", type=Path)
    args = parser.parse_args()
    if args.alpha_worker:
        alpha_worker(*(Path(value) for value in args.alpha_worker))
        return
    if args.beta_worker:
        beta_worker(*(Path(value) for value in args.beta_worker))
        return
    if not args.output or not args.events:
        parser.error("--root requires --output and --events")
    if bool(args.pipe) != bool(args.core_cli):
        parser.error("--pipe and --core-cli must be supplied together")
    report = run(
        Path(os.path.abspath(args.root)),
        args.output.parent.resolve(),
        args.events.resolve(),
        args.pipe,
        args.core_cli.resolve() if args.core_cli else None,
    )
    save(args.output, report)
    print("PASS: C launcher registered two sessions and preserved application truth")


if __name__ == "__main__":
    main()
