"""Verify session registration, real Agent repair, ReadSet, and restore in one WinFsp task."""

import argparse
from importlib.metadata import version
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile
import uuid

from ab_persistent_mount_truth import MountedService, sha256_bytes
from agent_repair_truth import (
    FIXTURE_PROMPT, SOURCE, TEST, agent_test, analyze_callbacks, fixture_tools, run_tests, save_json,
)
from mapped_read_truth import log_end

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from src.cli.proj62c import pipe_rpc


def worker_command(role, control_file):
    return [sys.executable, "-B", str(Path(__file__).resolve()), "--fixture-worker", role, str(control_file)]


def run_worker(role, control_file):
    from src.cli.windows_job import process_identity

    if role not in {"script", "python-test", "codex-fixture", "aider"}:
        raise ValueError(f"Unknown fixture worker: {role}")
    control = json.loads(control_file.read_text(encoding="utf-8"))
    if role != "script":  # Register the executing process, including virtualenv child processes.
        identity = process_identity(os.getpid())
        response = pipe_rpc(control["cli"], control["pipe"], {
            "op": "register_session", "pid": identity["pid"],
            "created_filetime": int(identity["created_filetime"]),
            "session": control["session"], "task_id": control["task"], "tool": role,
        })
        save_json(control_file.with_name(role + "-registration.json"), response)

    if role == "python-test":
        sys.path.insert(0, str(Path.cwd()))
        sys.argv[:] = ["test_totals.py"]
        runpy.run_path("test_totals.py", run_name="__main__")
        return

    test_command = worker_command("python-test", control_file)
    if role == "codex-fixture":
        def registered_tests(project):
            result = subprocess.run(test_command, cwd=project, capture_output=True, text=True, timeout=15)
            return {"exit": result.returncode, "stdout": result.stdout, "stderr": result.stderr}

        fixture_tools(Path.cwd(), test_runner=registered_tests)
        return

    if role == "aider":
        from aider.main import main as aider_main

        save_json(control_file.with_name("path-resolution.json"), {
            "result": "PASS", "resolved_source": str(Path("totals.py").resolve(strict=True)),
            "network_prefix": control.get("network_prefix"),
        })

        args = [
            "--model", control["aider_model"], "--edit-format", "whole",
            "--no-git", "--no-auto-commits", "--no-auto-test", "--no-auto-lint",
            "--no-check-update", "--no-show-model-warnings", "--no-stream", "--no-analytics",
            "--yes-always", "--map-tokens", "0", "--read", "test_totals.py",
            "--message", "Fix totals.py so test_totals.py passes. Read the tests. "
            "Apply the smallest correct change to totals.py. Do not modify tests.",
            "totals.py",
        ]
        result = aider_main(args)
        if result:
            raise RuntimeError(f"Aider exited with {result}")
        subprocess.run(test_command, check=True, timeout=15)
        return

    source = Path("totals.py")
    source.write_bytes(source.read_bytes().replace(b"subtotal_cents +", b"subtotal_cents -"))
    subprocess.run(test_command, check=True, timeout=15)


def repair_command(codex, control_file, aider_model=None):
    if aider_model:
        return worker_command("aider", control_file)
    if codex is None:
        return worker_command("script", control_file)
    _, *fixture_args = worker_command("codex-fixture", control_file)
    return [str(codex), "exec", "--skip-git-repo-check", "--ignore-user-config", "--ephemeral",
            "--sandbox", "read-only", "--json", "--config", 'windows.sandbox="unelevated"',
            "--config", "mcp_servers.repair.command=" + json.dumps(sys.executable),
            "--config", "mcp_servers.repair.args=" + json.dumps(fixture_args),
            "--config", 'mcp_servers.repair.default_tools_approval_mode="approve"', FIXTURE_PROMPT]


def repair_test_pid(codex, stdout, stderr):
    if codex is not None:
        events = [json.loads(line) for line in stdout.splitlines()]
        test = agent_test(events)
        assert test is not None, "Codex did not report a successful fixture test"
        return test["pid"]
    marker = re.search(r"(?m)^PROJ62_TEST_PID=(\d+)\s*$", stdout)
    assert marker and "Ran 2 tests" in stderr and re.search(r"(?m)^OK\s*$", stderr)
    return int(marker.group(1))


def run(drive, codex, timeout, evidence, aider_model=None):
    cli = ROOT / "build/core-mingw/proj62_core.exe"
    mount_exe = ROOT / "build/windows-fs/proj62_mount.exe"
    token = uuid.uuid4().hex
    pipe = "proj62-repair-" + token
    task, session = "repair-" + token, "repair-session-" + token
    tool = "aider" if aider_model else ("codex" if codex else "python-script")
    db = evidence / "workspace.db"
    log = evidence / "callbacks.tsv"
    mount = MountedService(mount_exe, cli, drive, log, db, "main", pipe)
    restarted = MountedService(mount_exe, cli, drive, evidence / "callbacks-remount.tsv",
                               db, "main", pipe + "-remount")
    if aider_model:
        mount.network_prefix = "\\proj62\\repair-" + token
        restarted.network_prefix = "\\proj62\\remount-" + token
    control_file = evidence / "fixture-control.json"
    save_json(control_file, {"cli": str(cli), "pipe": pipe, "session": session, "task": task, "aider_model": aider_model,
                              "network_prefix": mount.network_prefix})

    def rpc(op, **fields):
        return pipe_rpc(str(cli), pipe, {"op": op, **fields})

    try:
        mount.start()
        project = mount.root / "repair-fixture"
        project.mkdir()
        source, tests = project / "totals.py", project / "test_totals.py"
        save_json(evidence / "environment.json", {"python": sys.version, "agent": tool,
                  "aider_model": aider_model, "network_prefix": mount.network_prefix})
        (evidence / "source-before.py").write_bytes(SOURCE)
        (evidence / "test_totals.py").write_bytes(TEST)
        source.write_bytes(SOURCE)
        tests.write_bytes(TEST)
        original_id = source.stat().st_ino
        baseline = run_tests(project)
        assert baseline["exit"] == 1 and "AssertionError: 1150 != 850" in baseline["stderr"]
        checkpoint = rpc("checkpoint", name="before-repair", request_id=uuid.uuid4().hex)
        assert checkpoint["committed"] and checkpoint["checkpoint"]["durable"]

        registration_file = evidence / "registration.json"
        launch = [sys.executable, "-B", "-m", "src.cli.proj62c", "session", "run",
                  "--session", session, "--task", task, "--actor", "agent", "--tool", tool,
                  "--pipe", pipe, "--core-cli", str(cli), "--cwd", str(project),
                  "--timeout", str(timeout), "--events", str(evidence / "launcher.jsonl"),
                  "--registration", str(registration_file), "--", *repair_command(codex, control_file, aider_model)]
        start = log_end(log)
        with (evidence / "repair.stdout").open("wb") as stdout, (evidence / "repair.stderr").open("wb") as stderr:
            completed = subprocess.run(launch, cwd=ROOT, stdout=stdout, stderr=stderr, timeout=timeout + 30)
        end = log_end(log)
        completed.check_returncode()
        registration = json.loads(registration_file.read_text(encoding="utf-8"))
        assert registration["control_plane"]["response"]["status"] == "ok"
        assert registration["session_id"] == session and registration["task_id"] == task

        stdout = (evidence / "repair.stdout").read_text(encoding="utf-8-sig", errors="replace")
        stderr = (evidence / "repair.stderr").read_text(encoding="utf-8-sig", errors="replace")
        test_pid = repair_test_pid(codex, stdout, stderr)
        test_registration = json.loads((evidence / "python-test-registration.json").read_text(encoding="utf-8"))
        assert test_registration["pid"] == test_pid and test_registration["session"] == session
        assert test_registration["task_id"] == task
        coverage = analyze_callbacks(log, original_id, source.stat().st_ino, (start, end),
                                     registration, {"pid": test_pid})
        save_json(evidence / "callback-coverage.json", coverage)
        assert all(coverage.values()), "missing repair or test process callback evidence"
        fixed = source.read_bytes()
        (evidence / "source-after.py").write_bytes(fixed)
        verification = run_tests(project)
        assert fixed != SOURCE and tests.read_bytes() == TEST and verification["exit"] == 0

        rows = rpc("readset", session=session, task_id=task)["readset"]
        reads = [row for row in rows if row["path"].replace("\\", "/").lstrip("/").casefold() == "repair-fixture/totals.py"
                 and row["observation_level"] == "winfsp_callback" and row["length"] > 0]
        assert any(row["content_sha256"] == sha256_bytes(SOURCE) for row in reads), reads
        assert any(row["content_sha256"] == sha256_bytes(fixed) and row["pid"] == test_pid
                   for row in reads), reads
        record = rpc("knowledge_record", knowledge_id="repair-result", session=session, task_id=task,
                     command="python -B test_totals.py", exit_code=0, coverage_complete=False)
        before = rpc("knowledge_eval", knowledge_id="repair-result")
        assert before["state"] == "mixed_versions", before

        rpc("prepare")
        try:
            restore = rpc("restore", target="before-repair", request_id=uuid.uuid4().hex)["result"]
            assert restore["committed"] and restore["durable"] and restore["file_transitions"]
        finally:
            rpc("resume")
        assert source.read_bytes() == SOURCE and tests.read_bytes() == TEST
        after = rpc("knowledge_eval", knowledge_id="repair-result")
        assert after["state"] == "stale", after
        mount.stop()

        restarted.start()
        assert source.read_bytes() == SOURCE and tests.read_bytes() == TEST
        final = pipe_rpc(str(cli), restarted.pipe_name, {"op": "knowledge_eval", "knowledge_id": "repair-result"})
        assert final["state"] == "stale" and final["target_revision"] == after["target_revision"]
        integrity = pipe_rpc(str(cli), restarted.pipe_name, {"op": "verify"})
        assert integrity["ok"]
        restarted.stop()
    finally:
        for service in (mount, restarted):
            if service.proc is not None:
                service.kill()

    save_json(evidence / "summary.json", {
        "result": "PASS", "mode": "real_aider" if aider_model else ("real_codex" if codex else "deterministic_script"),
        "model": aider_model,
        "agent_version": version("aider-chat") if aider_model else None,
        "network_prefix": mount.network_prefix,
        "session": session, "task": task, "root_pid": registration["root"]["pid"], "test_pid": test_pid,
        "baseline_exit": baseline["exit"], "independent_test_exit": verification["exit"],
        "original_sha256": sha256_bytes(SOURCE), "fixed_sha256": sha256_bytes(fixed),
        "source_readset": reads, "knowledge_record": record["record"],
        "knowledge_before_restore": before["state"], "knowledge_after_restore": after["state"],
        "knowledge_after_remount": final["state"], "checkpoint": checkpoint, "restore": restore,
        "integrity": integrity,
    })


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--scripted", action="store_true", help="exercise the same chain without a model")
    mode.add_argument("--aider-model", help="run installed Aider in this Python environment with the selected model")
    mode.add_argument("--codex", type=Path, help="path to a signed-in Windows Codex executable")
    mode.add_argument("--fixture-worker", nargs=2, help=argparse.SUPPRESS)
    parser.add_argument("--drive", default="W:")
    parser.add_argument("--timeout", type=float, default=180)
    args = parser.parse_args()
    if args.fixture_worker:
        role, control_file = args.fixture_worker
        run_worker(role, Path(control_file))
        return
    compiler = shutil.which("g++.exe")
    if compiler:
        # Prefer the build toolchain's runtime over other MinGW DLLs on PATH.
        os.environ["PATH"] = str(Path(compiler).parent) + os.pathsep + os.environ.get("PATH", "")
    codex = args.codex.resolve(strict=True) if args.codex else None
    if codex:
        subprocess.run([str(codex), "login", "status"], check=True, timeout=15)
    results = ROOT / "results"
    results.mkdir(exist_ok=True)
    evidence = Path(tempfile.mkdtemp(prefix="registered-repair-", dir=results))
    print(f"Evidence: {evidence}", flush=True)
    run(args.drive, codex, args.timeout, evidence, args.aider_model)


if __name__ == "__main__":
    main()
