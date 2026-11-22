"""Real external process kill (SIGKILL / TerminateProcess) crash-recovery & IPC truth tests for Member B.

Python 3.8+ compatible (matches teammate A's Python 3.8.3 and Windows Python 3.12).
Covers:
  1. before_commit: killed before SQLite COMMIT -> full rollback, zero partial state, unclean detected.
  2. after_commit_before_reply: killed after COMMIT before reply -> state persisted, same request_id
     retry returns idempotent_replay=true with 0 duplicate revisions.
  3. after_durable_confirm: writes & checkpoints confirmed with external manifest saved to disk BEFORE
     kill; process killed AFTER emitting real durable reply; restarted & verified byte-for-byte via
     independently recomputed SHA-256 over retrieved raw hex bytes!
  4. pending_operation_quarantine: killed while in_progress op registered -> quarantined on recovery.
  5. cross_process_branch_lock: while process 1 holds writable ownership on `main`, process 2 trying to
     write `main` MUST be rejected, while process 2 reading `status` or writing `idea-b` succeeds!
  6. atomic_truncate_failure_safety: CLI `write --truncate` with out-of-bounds offset fails with ZERO
     truncation and unchanged head_revision.
  7. windows_named_pipe_control (Windows only): tests current-user-DACL Named Pipe RPC end-to-end.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def run_cli(cli: Path, args: list[str], expect_ok: bool = True) -> tuple[int, dict]:
    proc = subprocess.run([str(cli)] + args, capture_output=True, text=True, encoding="utf-8", timeout=30)
    if expect_ok and proc.returncode != 0:
        raise RuntimeError(
            "CLI failed ({}): {}\n{}\n{}".format(proc.returncode, " ".join(args), proc.stderr, proc.stdout)
        )
    text = proc.stdout.strip() or proc.stderr.strip()
    return proc.returncode, json.loads(text)


def wait_for_file(path: Path, timeout_s: float = 10.0) -> dict:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        if path.exists() and path.stat().st_size > 0:
            return json.loads(path.read_text(encoding="utf-8"))
        time.sleep(0.01)
    raise TimeoutError("Fault ready barrier file did not appear: {}".format(path))


def force_kill(proc: subprocess.Popen) -> None:
    if os.name == "nt":
        proc.kill()
    else:
        os.kill(proc.pid, signal.SIGKILL)
    proc.wait(timeout=10)


def test_window_1_before_commit(cli: Path, workdir: Path) -> dict:
    db = workdir / "w1_before_commit.db"
    ready = workdir / "w1_ready.json"
    run_cli(cli, ["init", "--db", str(db)])
    _, w0 = run_cli(cli, ["write", "--db", str(db), "--path", "app.py", "--text", "v1_committed", "--flush"])
    expected_rev = w0["head_revision"]
    expected_sha = sha256_bytes(b"v1_committed")
    _, hist_before = run_cli(cli, ["history", "--db", str(db)])
    events_before = len(hist_before["events"])

    proc = subprocess.Popen(
        [str(cli), "fault-op", "--db", str(db), "--op", "write", "--path", "app.py",
         "--text", "UNCOMMITTED_CRASH_DATA", "--fault-point", "before_commit",
         "--fault-stage", "write", "--fault-ready", str(ready), "--fault-timeout-ms", "15000"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
    )
    barrier = wait_for_file(ready)
    t_kill = time.perf_counter_ns()
    force_kill(proc)

    t_rec_start = time.perf_counter_ns()
    _, verify = run_cli(cli, ["verify", "--db", str(db), "--recover"])
    t_rec_end = time.perf_counter_ns()

    if not verify["ok"] or verify["missing_objects"] != 0 or verify["corrupt_objects"] != 0:
        raise AssertionError("Window 1 verify failed: {}".format(verify))
    if verify["startup_recovery"]["clean_previous_shutdown"]:
        raise AssertionError("Window 1 failed to detect unclean shutdown")

    _, hist_after = run_cli(cli, ["history", "--db", str(db)])
    uncommitted_writes = [
        ev for ev in hist_after["events"][events_before:]
        if ev.get("op") != "recovery_startup"
    ]
    if uncommitted_writes:
        raise AssertionError("Window 1 found uncommitted events after rollback: {}".format(uncommitted_writes))

    _, readback = run_cli(cli, ["read", "--db", str(db), "--path", "app.py"])
    raw_bytes = bytes.fromhex(readback["hex"])
    if raw_bytes != b"v1_committed" or sha256_bytes(raw_bytes) != expected_sha:
        raise AssertionError("Window 1 did not roll back uncommitted write: {}".format(readback))

    _, status = run_cli(cli, ["status", "--db", str(db)])
    if status["head_revision"] != expected_rev:
        raise AssertionError("Window 1 head revision changed")

    _, after_w = run_cli(cli, ["write", "--db", str(db), "--path", "app.py", "--text", "post_recovery_ok", "--flush"])
    if after_w["status"] != "ok":
        raise AssertionError("Window 1 post-recovery write failed")

    return {
        "window": "before_commit",
        "result": "PASS",
        "barrier": barrier,
        "kill_exit_code": proc.returncode,
        "unclean_shutdown_detected": not verify["startup_recovery"]["clean_previous_shutdown"],
        "uncommitted_events": len(uncommitted_writes),
        "rolled_back_to_sha256": sha256_bytes(raw_bytes),
        "verify_ok": verify["ok"],
        "recovery_and_verify_ms": (t_rec_end - t_rec_start) / 1e6,
        "kill_to_recovered_ms": (t_rec_end - t_kill) / 1e6,
        "post_recovery_write_version": after_w["after_version"],
    }


def test_window_2_after_commit_before_reply(cli: Path, workdir: Path) -> dict:
    db = workdir / "w2_after_commit.db"
    ready = workdir / "w2_ready.json"
    run_cli(cli, ["init", "--db", str(db)])
    run_cli(cli, ["write", "--db", str(db), "--path", "config.py", "--text", "SAFE_CONFIG", "--flush"])
    _, cp = run_cli(cli, ["checkpoint", "--db", str(db), "--name", "cp-safe", "--request-id", "req-cp-safe"])
    run_cli(cli, ["write", "--db", str(db), "--path", "config.py", "--text", "BROKEN_CONFIG", "--truncate", "--flush"])

    req_id = "req-restore-crash-window-2"
    proc = subprocess.Popen(
        [str(cli), "fault-op", "--db", str(db), "--op", "restore", "--target", "cp-safe",
         "--request-id", req_id, "--fault-point", "after_commit_before_reply",
         "--fault-stage", "restore", "--fault-ready", str(ready), "--fault-timeout-ms", "15000"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
    )
    barrier = wait_for_file(ready)
    force_kill(proc)
    stdout_before_kill = proc.stdout.read()
    if stdout_before_kill.strip():
        raise AssertionError("Expected no reply before kill, got: {}".format(stdout_before_kill))

    _, verify = run_cli(cli, ["verify", "--db", str(db), "--recover"])
    if not verify["ok"] or verify["startup_recovery"]["clean_previous_shutdown"]:
        raise AssertionError("Window 2 recovery check failed: {}".format(verify))

    _, st_before = run_cli(cli, ["status", "--db", str(db)])
    _, revs_before = run_cli(cli, ["revisions", "--db", str(db)])

    _, retry = run_cli(cli, ["restore", "--db", str(db), "--target", "cp-safe", "--request-id", req_id])
    if retry["status"] != "ok" or not retry["idempotent_replay"]:
        raise AssertionError("Window 2 retry was not idempotent replay: {}".format(retry))

    _, st_after = run_cli(cli, ["status", "--db", str(db)])
    _, revs_after = run_cli(cli, ["revisions", "--db", str(db)])
    if st_after["head_revision"] != st_before["head_revision"] or len(revs_after["revisions"]) != len(revs_before["revisions"]):
        raise AssertionError("Window 2 retry created a duplicate restore revision")

    _, readback = run_cli(cli, ["read", "--db", str(db), "--path", "config.py"])
    if bytes.fromhex(readback["hex"]) != b"SAFE_CONFIG":
        raise AssertionError("Window 2 restored content mismatch")

    return {
        "window": "after_commit_before_reply",
        "result": "PASS",
        "barrier": barrier,
        "kill_exit_code": proc.returncode,
        "checkpoint_rev": cp["checkpoint"]["target_revision"],
        "retry_idempotent_replay": retry["idempotent_replay"],
        "committed_restore_revision": retry["new_revision"],
        "duplicate_revisions_created": len(revs_after["revisions"]) - len(revs_before["revisions"]),
        "verify_ok": verify["ok"],
    }


def test_window_3_after_durable_reply(cli: Path, workdir: Path) -> dict:
    db = workdir / "w3_durable.db"
    ready = workdir / "w3_ready.json"
    manifest_path = workdir / "w3_external_manifest.json"
    run_cli(cli, ["init", "--db", str(db)])

    manifest = []
    for idx in range(1, 6):
        fname = "src/mod_{}.py".format(idx)
        payload = "def fn_{}():\n    return {}\n".format(idx, idx * 10).encode("utf-8")
        _, w = run_cli(cli, ["write", "--db", str(db), "--path", fname, "--text", payload.decode("utf-8"), "--flush"])
        cp_name = "durable-cp-{}".format(idx)
        _, cp = run_cli(cli, ["checkpoint", "--db", str(db), "--name", cp_name, "--request-id", "req-w3-{}".format(idx)])
        if not cp["checkpoint"]["durable"] or not cp["checkpoint"]["wal_checkpointed"]:
            raise AssertionError("Checkpoint did not report full durable confirmation: {}".format(cp))
        manifest.append({
            "path": fname,
            "expected_sha256": sha256_bytes(payload),
            "expected_size": len(payload),
            "revision": w["head_revision"],
            "checkpoint": cp_name,
        })

    # Write external confirmation manifest to disk BEFORE injecting crash!
    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    # Kill AFTER the process has emitted its real durable reply to stdout (`--hold-after-reply`)!
    proc = subprocess.Popen(
        [str(cli), "fault-op", "--db", str(db), "--op", "checkpoint", "--name", "durable-cp-final",
         "--request-id", "req-w3-final", "--hold-after-reply",
         "--fault-ready", str(ready), "--fault-timeout-ms", "15000"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
    )
    barrier = wait_for_file(ready)
    t_kill = time.perf_counter_ns()
    force_kill(proc)
    replied = json.loads(proc.stdout.read())
    if replied["status"] != "ok" or not replied["checkpoint"]["durable"]:
        raise AssertionError("Expected real durable reply prior to kill: {}".format(replied))

    t_rec_start = time.perf_counter_ns()
    _, verify = run_cli(cli, ["verify", "--db", str(db), "--recover"])
    t_rec_end = time.perf_counter_ns()
    if not verify["ok"] or verify["missing_objects"] != 0 or verify["corrupt_objects"] != 0:
        raise AssertionError("Window 3 verify failed: {}".format(verify))

    # Reload external manifest from disk and independently recompute SHA-256 over raw retrieved bytes
    # at BOTH each per-item checkpoint AND at durable-cp-final!
    loaded_manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    lost = 0
    mismatches = 0
    for item in loaded_manifest:
        for target_cp in (item["checkpoint"], "durable-cp-final"):
            rc, c = run_cli(cli, ["content", "--db", str(db), "--target", target_cp, "--path", item["path"]], expect_ok=False)
            if rc != 0 or c["status"] != "ok":
                lost += 1
            else:
                raw = bytes.fromhex(c["hex"])
                if len(raw) != item["expected_size"] or sha256_bytes(raw) != item["expected_sha256"]:
                    mismatches += 1

    _, cps_out = run_cli(cli, ["checkpoints", "--db", str(db)])
    cps = {c["name"] for c in cps_out["checkpoints"]}
    if "durable-cp-final" not in cps or lost != 0 or mismatches != 0:
        raise AssertionError("Window 3 verification failed: lost={} mismatches={}".format(lost, mismatches))

    _, post_write = run_cli(cli, ["write", "--db", str(db), "--path", "src/post_crash.py",
                                  "--text", "recovered = True\n", "--flush"])
    if post_write["status"] != "ok":
        raise AssertionError("Window 3 post-recovery write failed")

    return {
        "window": "after_durable_reply",
        "result": "PASS",
        "barrier": barrier,
        "confirmed_items_checked": len(loaded_manifest),
        "lost_revisions": lost,
        "independent_byte_hash_mismatches": mismatches,
        "missing_objects": verify["missing_objects"],
        "corrupt_objects": verify["corrupt_objects"],
        "objects_verified": verify["objects_checked"],
        "recovery_and_verify_ms": (t_rec_end - t_rec_start) / 1e6,
        "kill_to_verified_ms": (t_rec_end - t_kill) / 1e6,
        "post_recovery_write_ok": True,
    }


def test_window_4_pending_op_quarantine(cli: Path, workdir: Path) -> dict:
    db = workdir / "w4_pending.db"
    ready = workdir / "w4_ready.json"
    run_cli(cli, ["init", "--db", str(db)])
    proc = subprocess.Popen(
        [str(cli), "fault-op", "--db", str(db), "--op", "pending-only", "--op-id", "staging-export-77",
         "--fault-point", "before_commit", "--fault-ready", str(ready), "--fault-timeout-ms", "15000"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
    )
    barrier = wait_for_file(ready)
    force_kill(proc)

    _, verify = run_cli(cli, ["verify", "--db", str(db), "--recover"])
    if not verify["ok"] or verify["startup_recovery"]["quarantined_ops"] != 1 or verify["quarantined_temp_ops"] != 1:
        raise AssertionError("Window 4 pending op was not quarantined: {}".format(verify))
    return {
        "window": "pending_operation_quarantine",
        "result": "PASS",
        "barrier": barrier,
        "quarantined_ops": verify["quarantined_temp_ops"],
        "verify_ok": verify["ok"],
    }


def test_window_5_cross_process_lock_and_atomic_truncate(cli: Path, workdir: Path) -> dict:
    db = workdir / "w5_lock.db"
    ready = workdir / "w5_ready.json"
    release = workdir / "w5_release.flag"
    run_cli(cli, ["init", "--db", str(db), "--seed-sample"])
    run_cli(cli, ["fork", "--db", str(db), "--source", "HEAD", "--new-branch", "idea-b"])

    # P0-4: CLI write --truncate with out-of-range offset must NOT truncate sample.bin!
    _, st0 = run_cli(cli, ["status", "--db", str(db)])
    rc_bad, _ = run_cli(cli, ["write", "--db", str(db), "--path", "sample.bin", "--truncate",
                              "--offset", str(16 * 1024 * 1024 + 1), "--text", "!"], expect_ok=False)
    if rc_bad == 0:
        raise AssertionError("Out-of-bounds write unexpectedly succeeded")
    _, st1 = run_cli(cli, ["status", "--db", str(db)])
    _, rb = run_cli(cli, ["read", "--db", str(db), "--path", "sample.bin"])
    if st1["head_revision"] != st0["head_revision"] or bytes.fromhex(rb["hex"]) != b"ABCD":
        raise AssertionError("Failed write --truncate corrupted sample.bin or advanced head")

    # P0-1: Hold exclusive OS lock on `main` in child process -> second writer on `main` MUST fail,
    # while read-only status on `main` AND writer on `idea-b` MUST succeed!
    holder = subprocess.Popen(
        [str(cli), "fault-op", "--db", str(db), "--branch", "main", "--op", "hold-lock",
         "--fault-ready", str(ready), "--fault-release", str(release), "--fault-timeout-ms", "15000"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
    )
    try:
        wait_for_file(ready)
        rc_conflict, conflict_out = run_cli(
            cli, ["write", "--db", str(db), "--branch", "main", "--path", "sample.bin", "--text", "X"],
            expect_ok=False
        )
        if rc_conflict == 0:
            raise AssertionError("Second concurrent writer on main was NOT rejected!")
        # Symlink alias to the same DB must ALSO be rejected by the SAME OS branch lock across processes!
        symlink_checked = False
        symlink_rejection_error = ""
        sym_db = workdir / "w5_lock_alias.db"
        try:
            os.symlink(str(db), str(sym_db))
            symlink_checked = True
        except OSError:
            symlink_checked = False
        if symlink_checked:
            rc_sym, sym_out = run_cli(
                cli, ["write", "--db", str(sym_db), "--branch", "main", "--path", "sample.bin", "--text", "Y"],
                expect_ok=False
            )
            if rc_sym == 0:
                raise AssertionError("Symlink alias writer on locked branch main was NOT rejected!")
            symlink_rejection_error = sym_out.get("error", "")
            expected_lock_token = "win32=32" if os.name == "nt" else "errno=35"
            if "locked" not in symlink_rejection_error.lower() or expected_lock_token not in symlink_rejection_error:
                raise AssertionError(
                    "Symlink alias failed for unexpected reason (not OS branch lock {}): {}".format(
                        expected_lock_token, sym_out
                    )
                )
        _, ro_status = run_cli(cli, ["status", "--db", str(db), "--branch", "main"])
        if ro_status["startup_recovery"].get("owner_state") != "active_owner":
            raise AssertionError("Read-only status did not report active_owner: {}".format(ro_status))
        _, b_write = run_cli(cli, ["write", "--db", str(db), "--branch", "idea-b", "--path", "b.txt",
                                   "--text", "BRANCH_B_OK", "--flush"])
        if b_write["status"] != "ok" or ro_status["status"] != "ok":
            raise AssertionError("Other branch write or read-only status failed under main lock")
    finally:
        release.write_text("go", encoding="utf-8")
        holder.wait(timeout=10)

    # After lock release, prove the symlink alias genuinely operates on the SAME canonical DB!
    symlink_post_release_same_db_ok = False
    if symlink_checked:
        _, sym_write = run_cli(
            cli, ["write", "--db", str(sym_db), "--branch", "main", "--path", "sample.bin",
                  "--text", "VIA_SYMLINK_OK", "--truncate", "--flush"]
        )
        _, orig_read = run_cli(cli, ["read", "--db", str(db), "--branch", "main", "--path", "sample.bin"])
        if sym_write.get("status") != "ok" or bytes.fromhex(orig_read["hex"]) != b"VIA_SYMLINK_OK":
            raise AssertionError("Symlink alias did not resolve to the same canonical DB after unlock")
        symlink_post_release_same_db_ok = True

    return {
        "window": "cross_process_lock_and_atomic_truncate",
        "result": "PASS",
        "same_branch_second_writer_rejected": True,
        "symlink_alias_checked": symlink_checked,
        "symlink_rejection_error": symlink_rejection_error,
        "symlink_post_release_same_db_ok": symlink_post_release_same_db_ok,
        "ro_owner_state_under_lock": ro_status["startup_recovery"].get("owner_state"),
        "rejection_error": conflict_out.get("error", ""),
        "other_branch_concurrent_write_ok": True,
        "failed_truncate_preserved_bytes": True,
    }


def test_window_6_windows_named_pipe(cli: Path, workdir: Path) -> dict:
    db = workdir / "w6_pipe.db"
    ready = workdir / "w6_pipe_ready.json"
    stop_flag = workdir / "w6_pipe_stop.flag"
    pipe_name = "proj62-test-{}".format(os.getpid())
    run_cli(cli, ["init", "--db", str(db), "--seed-sample"])
    run_cli(cli, ["write", "--db", str(db), "--path", "sample.bin", "--text", "PIPE_V2", "--truncate", "--flush"])

    srv = subprocess.Popen(
        [str(cli), "pipe-serve", "--db", str(db), "--pipe", pipe_name,
         "--ready-file", str(ready), "--stop-file", str(stop_flag), "--duration-ms", "15000"],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, encoding="utf-8"
    )
    try:
        wait_for_file(ready)
        # 1. Duplicate pipe name MUST fail immediately (FILE_FLAG_FIRST_PIPE_INSTANCE)!
        dup_db = workdir / "w6_dup.db"
        run_cli(cli, ["init", "--db", str(dup_db)])
        rc_dup, _ = run_cli(
            cli, ["pipe-serve", "--db", str(dup_db), "--pipe", pipe_name, "--duration-ms", "2000"],
            expect_ok=False
        )
        if rc_dup == 0:
            raise AssertionError("Duplicate Named Pipe server name was NOT rejected!")

        # 2. Test --op ergonomics + rich online RPC (status, checkpoint+git_head, replay, tree, history, verify).
        _, st = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "status"])
        _, cp = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "checkpoint",
                              "--name", "pipe-cp-1", "--req-id", "pipe-req-1", "--git-head", "deadbeef"])
        _, cp2 = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "checkpoint",
                               "--name", "pipe-cp-1", "--req-id", "pipe-req-1", "--git-head", "deadbeef"])
        _, tr = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "tree", "--target", "pipe-cp-1"])
        _, hs = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "history", "--limit", "10"])
        _, vr = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "verify"])

        # 3. Missing request_id on checkpoint MUST return non-zero exit code from pipe-call!
        rc_noreq, _ = run_cli(cli, ["pipe-call", "--pipe", pipe_name, "--op", "checkpoint", "--name", "bad-cp"],
                              expect_ok=False)
        if rc_noreq == 0:
            raise AssertionError("pipe-call returned 0 on rejected checkpoint without request_id")

        def open_pipe_with_retry(pname: str, timeout_s: float = 2.0):
            full = "\\\\.\\pipe\\" + pname
            dl = time.monotonic() + timeout_s
            last_err = None
            while time.monotonic() < dl:
                try:
                    return open(full, "r+b", buffering=0)
                except OSError as exc:
                    last_err = exc
                    time.sleep(0.01)
            raise last_err

        # 3b. Delayed-read client: send valid request, sleep 250ms BEFORE reading response ->
        #     server MUST wait for client read/close before DisconnectNamedPipe so response is not discarded!
        delayed_ok = False
        delayed = open_pipe_with_retry(pipe_name)
        try:
            delayed.write(b'{"protocol_version":1,"op":"status"}\n')
            time.sleep(0.25)
            chunks = []
            while True:
                b = delayed.read(4096)
                if not b:
                    break
                chunks.append(b)
                if b"\n" in b:
                    break
            dresp = json.loads(b"".join(chunks).decode("utf-8").strip())
            delayed_ok = (dresp.get("status") == "ok")
        finally:
            delayed.close()
        if not delayed_ok:
            raise AssertionError("Delayed-read Named Pipe client did not receive complete response")

        # 4. Half-frame stalled client: open pipe, send partial JSON without newline, trigger stop_flag ->
        #    server MUST cancel overlapped I/O and exit cleanly without hanging!
        stalled = open_pipe_with_retry(pipe_name)
        try:
            stalled.write(b'{"op":"status"')
            time.sleep(0.1)
            stop_flag.write_text("stop", encoding="utf-8")
            srv.wait(timeout=5)
        finally:
            try:
                stalled.close()
            except OSError:
                pass
    finally:
        if srv.poll() is None:
            force_kill(srv)

    if (st["status"] != "ok" or not cp["checkpoint"]["durable"] or
            cp["checkpoint"].get("git_head") != "deadbeef" or not cp2["idempotent_replay"] or
            tr["status"] != "ok" or hs["status"] != "ok" or not vr["ok"]):
        raise AssertionError("Named pipe control assertions failed")
    return {
        "window": "windows_named_pipe_control",
        "result": "PASS",
        "pipe_name": pipe_name,
        "client_pid_observed": st.get("client_pid"),
        "duplicate_pipe_rejected": True,
        "missing_req_id_nonzero_exit": True,
        "delayed_read_250ms_ok": delayed_ok,
        "stalled_half_frame_clean_stop": True,
        "idempotent_replay_verified": cp2["idempotent_replay"],
        "verify_ok": vr["ok"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True, help="Path to proj62_core executable")
    parser.add_argument("--output", type=Path, required=True, help="Output JSON report path")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="proj62-fault-") as tmp:
        workdir = Path(tmp)
        results = [
            test_window_1_before_commit(args.cli, workdir),
            test_window_2_after_commit_before_reply(args.cli, workdir),
            test_window_3_after_durable_reply(args.cli, workdir),
            test_window_4_pending_op_quarantine(args.cli, workdir),
            test_window_5_cross_process_lock_and_atomic_truncate(args.cli, workdir),
        ]
        if os.name == "nt":
            results.append(test_window_6_windows_named_pipe(args.cli, workdir))

    report = {
        "result": "PASS",
        "platform": sys.platform,
        "cli": str(args.cli),
        "windows": results,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS: all {} fault-recovery & ownership tests verified -> {}".format(len(results), args.output))


if __name__ == "__main__":
    main()
