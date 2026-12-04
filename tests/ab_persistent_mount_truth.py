"""End-to-end A+B real WinFsp 2.1 + SQLite persistent mount integration truth suite (Windows).

Exercises the real proj62_mount.exe (--db / --branch / --pipe) + proj62_core.exe + WinFsp kernel driver:
  1. Online Named Pipe maintenance gate (busy -> drain -> prepare -> restore -> same-mount replay -> resume -> live reopen)
     + bidirectional check_audit_log.py --db reconciliation.
  2. Cross-remount restore idempotent replay (M1 -> M2): verifies restore_replay does NOT pollute M2 TSV.
  3. Dual-branch simultaneous WinFsp mounts (main on W:, idea-b on X:) sharing one SQLite DB with full isolation.
  4. Real WinFsp proj62_mount.exe TerminateProcess crash + remount byte-for-byte SHA-256 verification (incl. Unicode/café).
  5. Real Win32 FILE_FLAG_DELETE_ON_CLOSE clean delete (verified via typed ctypes + DB pending_operations before/after close)
     + real mid-open TerminateProcess crash leaving persisted delete-on-close intent -> remount faulted=true gating & ack_delete_faults.
  6. Named Pipe register_session + real WinFsp callback ReadSet (exact path/version/sha256/bytes/observation_level) + knowledge staleness.
  7. Named Pipe half-frame stalled client + clean WinFsp unmount without hang.
"""
from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_audit_log


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def drive_exists(drive: str) -> bool:
    return os.path.exists(drive.rstrip("\\") + "\\")


def wait_drive(drive: str, present: bool, timeout_s: float = 10.0) -> None:
    dl = time.monotonic() + timeout_s
    while time.monotonic() < dl:
        if drive_exists(drive) == present:
            return
        time.sleep(0.05)
    raise TimeoutError("Drive {} did not reach present={} within {}s".format(drive, present, timeout_s))


def pipe_call(cli: Path, pipe_name: str, extra_args: list[str], expect_ok: bool = True) -> tuple[int, dict]:
    cmd = [str(cli), "pipe-call", "--pipe", pipe_name] + extra_args
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", timeout=20)
    text = proc.stdout.strip() or proc.stderr.strip()
    data = json.loads(text) if text.startswith("{") else {"raw": text}
    if expect_ok and proc.returncode != 0:
        raise RuntimeError("pipe-call failed ({}): {}\n{}".format(proc.returncode, cmd, text))
    return proc.returncode, data


def discover_winfsp_bin(explicit: str | None = None) -> str:
    if explicit:
        return explicit
    candidates = [
        Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "WinFsp" / "bin",
        Path(os.environ.get("ProgramFiles", r"C:\Program Files")) / "WinFsp" / "bin",
    ]
    for c in candidates:
        if (c / "winfsp-x64.dll").is_file():
            return str(c)
    return ""


class MountedService:
    def __init__(self, mount_exe: Path, cli_exe: Path, drive: str, log_path: Path,
                 db_path: Path, branch: str, pipe_name: str, seed_sample: bool = False,
                 winfsp_bin: str = "", network_prefix: str = ""):
        self.mount_exe = mount_exe
        self.cli_exe = cli_exe
        self.drive = drive.rstrip("\\")
        self.root = Path(self.drive + "\\")
        self.log_path = log_path
        self.db_path = db_path
        self.branch = branch
        self.pipe_name = pipe_name
        self.seed_sample = seed_sample
        self.winfsp_bin = winfsp_bin or discover_winfsp_bin()
        self.network_prefix = network_prefix
        self.proc = None

    def start(self) -> None:
        if drive_exists(self.drive):
            raise RuntimeError("Drive {} is already mounted".format(self.drive))
        cmd = [
            str(self.mount_exe), self.drive, str(self.log_path),
            "--db", str(self.db_path), "--branch", self.branch, "--pipe", self.pipe_name,
        ]
        if self.network_prefix:
            cmd.extend(["--network-prefix", self.network_prefix])
        if self.seed_sample:
            cmd.append("--seed-sample")
        env = os.environ.copy()
        if self.winfsp_bin:
            env["PATH"] = self.winfsp_bin + os.pathsep + env.get("PATH", "")
        self.proc = subprocess.Popen(
            cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, encoding="utf-8", env=env
        )
        try:
            dl = time.monotonic() + 12.0
            while time.monotonic() < dl:
                if self.proc.poll() is not None:
                    out, err = self.proc.communicate(timeout=2)
                    rc = self.proc.returncode
                    self.proc = None
                    raise RuntimeError("Mount exited early ({}): {}\n{}".format(rc, out, err))
                if drive_exists(self.drive):
                    rc, _ = pipe_call(self.cli_exe, self.pipe_name, ["--op", "status"], expect_ok=False)
                    if rc == 0:
                        return
                time.sleep(0.05)
            raise TimeoutError("Mount {} / pipe {} did not become ready".format(self.drive, self.pipe_name))
        except Exception:
            self.kill()
            raise

    def stop(self, timeout_s: float = 8.0, expect_zero_exit: bool = True) -> int:
        if self.proc is None:
            return 0
        proc = self.proc
        try:
            if proc.poll() is None:
                try:
                    proc.stdin.write("\n")
                    proc.stdin.flush()
                except OSError:
                    pass
                try:
                    proc.wait(timeout=timeout_s)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
                    raise TimeoutError("Mount {} hung on graceful stop".format(self.drive))
            wait_drive(self.drive, False, timeout_s=8.0)
            rc = proc.returncode
        finally:
            self.proc = None
        if expect_zero_exit and rc != 0:
            raise AssertionError("Mount {} exited non-zero on graceful stop: {}".format(self.drive, rc))
        return rc

    def kill(self) -> None:
        if self.proc is None:
            return
        proc = self.proc
        try:
            if proc.poll() is None:
                proc.kill()
                proc.wait(timeout=8)
            wait_drive(self.drive, False, timeout_s=8.0)
        finally:
            self.proc = None


def open_pipe_with_retry(pipe_name: str, timeout_s: float = 2.0):
    full = "\\\\.\\pipe\\" + pipe_name
    dl = time.monotonic() + timeout_s
    last_err = None
    while time.monotonic() < dl:
        try:
            return open(full, "r+b", buffering=0)
        except OSError as exc:
            last_err = exc
            time.sleep(0.01)
    raise last_err


def _bind_win32_file_api():
    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    k32.CreateFileW.restype = wintypes.HANDLE
    k32.WriteFile.argtypes = [
        wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD,
        ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p,
    ]
    k32.WriteFile.restype = wintypes.BOOL
    k32.FlushFileBuffers.argtypes = [wintypes.HANDLE]
    k32.FlushFileBuffers.restype = wintypes.BOOL
    k32.CloseHandle.argtypes = [wintypes.HANDLE]
    k32.CloseHandle.restype = wintypes.BOOL
    return k32


def case_1_and_2_online_restore_and_cross_remount_replay(mount_exe: Path, cli: Path,
                                                         drive: str, workdir: Path) -> dict:
    db = workdir / "case12_restore.db"
    log1 = workdir / "case1_m1.tsv"
    log2 = workdir / "case2_m2.tsv"
    pipe1 = "proj62-ab-c1-{}".format(os.getpid())
    pipe2 = "proj62-ab-c2-{}".format(os.getpid())

    m1 = MountedService(mount_exe, cli, drive, log1, db, "main", pipe1, seed_sample=True)
    try:
        m1.start()
        sample = m1.root / "sample.bin"
        if sample.read_bytes() != b"ABCD":
            raise AssertionError("Initial seeded sample.bin mismatch")
        sample.write_bytes(b"SAFE_V2")

        _, cp = pipe_call(cli, pipe1, ["--op", "checkpoint", "--name", "cp-safe", "--req-id", "ab-cp-1"])
        if not cp["checkpoint"]["durable"]:
            raise AssertionError("Checkpoint not durable: {}".format(cp))

        # Keep an active write handle open -> prepare MUST return busy, restore MUST fail with maintenance_required!
        with sample.open("r+b", buffering=0) as f:
            f.seek(0)
            f.write(b"BAD_V3!")
            os.fsync(f.fileno())
            rc_busy, busy = pipe_call(cli, pipe1, ["--op", "prepare"], expect_ok=False)
            if rc_busy == 0 or busy.get("control") != "busy":
                raise AssertionError("prepare must fail with busy under open handle: {}".format(busy))
            rc_nomaint, nomaint = pipe_call(
                cli, pipe1, ["--op", "restore", "--target", "cp-safe", "--req-id", "ab-r-1"], expect_ok=False
            )
            if rc_nomaint == 0 or nomaint.get("control") != "maintenance_required":
                raise AssertionError("restore must fail with maintenance_required without prepare: {}".format(nomaint))

        # Wait for WinFsp handle close to drain, then prepare -> blocked open -> restore -> same-mount replay -> resume!
        dl = time.monotonic() + 8.0
        while True:
            rc_p, prep = pipe_call(cli, pipe1, ["--op", "prepare"], expect_ok=False)
            if rc_p == 0 and prep.get("control") == "prepared":
                break
            if time.monotonic() >= dl:
                raise TimeoutError("prepare never drained: {}".format(prep))
            time.sleep(0.05)

        k32_c1 = _bind_win32_file_api()
        INVALID_H = wintypes.HANDLE(-1).value
        h_blocked = k32_c1.CreateFileW(str(sample), 0x80000000, 1, None, 3, 0x80, None)
        if h_blocked != INVALID_H and h_blocked:
            k32_c1.CloseHandle(h_blocked)
            raise AssertionError("Open succeeded while maintenance gate active!")
        blocked_open_winerror = ctypes.get_last_error()
        if blocked_open_winerror != 170:  # ERROR_BUSY from STATUS_DEVICE_BUSY
            raise AssertionError(
                "Expected Win32 ERROR_BUSY (170) under maintenance gate, got winerror={}".format(blocked_open_winerror)
            )

        _, rest1 = pipe_call(cli, pipe1, ["--op", "restore", "--target", "cp-safe", "--req-id", "ab-r-1"])
        r1_body = rest1.get("result", rest1)
        if not r1_body.get("committed") or not r1_body.get("file_transitions"):
            raise AssertionError("restore did not commit transitions: {}".format(rest1))

        # Same-mount replay with identical request_id MUST NOT duplicate restore_file in TSV!
        _, rest1_rep = pipe_call(cli, pipe1, ["--op", "restore", "--target", "cp-safe", "--req-id", "ab-r-1"])
        if not rest1_rep.get("result", rest1_rep).get("idempotent_replay"):
            raise AssertionError("Same-mount replay was not idempotent: {}".format(rest1_rep))

        pipe_call(cli, pipe1, ["--op", "resume"])
        if sample.read_bytes() != b"SAFE_V2":
            raise AssertionError("Live client did not observe restored bytes SAFE_V2")
        m1.stop(expect_zero_exit=True)
    finally:
        if m1.proc is not None:
            m1.kill()

    audit1 = check_audit_log.check(log1, expected_branch="main", db_path=db)

    # Case 2: Cross-remount M2 retries EXACT SAME request_id -> restore_replay, 0 extra restore_file in M2 TSV!
    m2 = MountedService(mount_exe, cli, drive, log2, db, "main", pipe2, seed_sample=False)
    try:
        m2.start()
        pipe_call(cli, pipe2, ["--op", "prepare"])
        _, rest2 = pipe_call(cli, pipe2, ["--op", "restore", "--target", "cp-safe", "--req-id", "ab-r-1"])
        if rest2.get("control") != "restore_replay" or not rest2.get("result", rest2).get("idempotent_replay"):
            raise AssertionError("Cross-remount replay failed: {}".format(rest2))
        pipe_call(cli, pipe2, ["--op", "resume"])
        if (m2.root / "sample.bin").read_bytes() != b"SAFE_V2":
            raise AssertionError("M2 sample.bin content mismatch after replay")
        m2.stop(expect_zero_exit=True)
    finally:
        if m2.proc is not None:
            m2.kill()

    audit2 = check_audit_log.check(log2, expected_branch="main", db_path=db)
    if audit2["db_reconciliation"]["tsv_restore_file_rows"] != 0:
        raise AssertionError("Cross-remount M2 emitted foreign restore_file rows: {}".format(audit2))

    return {
        "case": "online_restore_and_cross_remount_replay",
        "result": "PASS",
        "maintenance_blocked_winerror": blocked_open_winerror,
        "m1_audit": audit1["db_reconciliation"],
        "m2_audit": audit2["db_reconciliation"],
    }


def case_3_dual_branch_concurrent_mounts(mount_exe: Path, cli: Path,
                                         drive_a: str, drive_b: str, workdir: Path) -> dict:
    db = workdir / "case3_dual.db"
    log_a = workdir / "case3_main.tsv"
    log_b = workdir / "case3_ideab.tsv"
    pipe_a = "proj62-ab-main-{}".format(os.getpid())
    pipe_b = "proj62-ab-ideab-{}".format(os.getpid())

    ma = MountedService(mount_exe, cli, drive_a, log_a, db, "main", pipe_a, seed_sample=True)
    mb = MountedService(mount_exe, cli, drive_b, log_b, db, "idea-b", pipe_b, seed_sample=False)
    try:
        ma.start()
        (ma.root / "base.txt").write_bytes(b"BASE_SHARED")
        pipe_call(cli, pipe_a, ["--op", "checkpoint", "--name", "cp-base", "--req-id", "c3-cp-1"])
        _, fk = pipe_call(cli, pipe_a, ["--op", "fork", "--source", "cp-base",
                                        "--new-branch", "idea-b", "--req-id", "c3-fork-1"])
        if fk.get("status") != "ok":
            raise AssertionError("Fork failed: {}".format(fk))

        mb.start()

        (ma.root / "shared.txt").write_bytes(b"MAIN_DATA_111")
        (mb.root / "shared.txt").write_bytes(b"IDEA_B_DATA_222")
        if (ma.root / "shared.txt").read_bytes() != b"MAIN_DATA_111":
            raise AssertionError("main readback mismatch")
        if (mb.root / "shared.txt").read_bytes() != b"IDEA_B_DATA_222":
            raise AssertionError("idea-b readback mismatch")

        # Restore main back to cp-base while idea-b stays live & untouched!
        pipe_call(cli, pipe_a, ["--op", "prepare"])
        pipe_call(cli, pipe_a, ["--op", "restore", "--target", "cp-base", "--req-id", "c3-rest-1"])
        pipe_call(cli, pipe_a, ["--op", "resume"])

        if (ma.root / "shared.txt").exists():
            raise AssertionError("main shared.txt still exists after restore to cp-base")
        if (mb.root / "shared.txt").read_bytes() != b"IDEA_B_DATA_222":
            raise AssertionError("idea-b was affected by main restore!")

        _, vr = pipe_call(cli, pipe_b, ["--op", "verify"])
        if not vr.get("ok"):
            raise AssertionError("Dual-branch verify failed: {}".format(vr))
        mb.stop(expect_zero_exit=True)
        ma.stop(expect_zero_exit=True)
    finally:
        try:
            if mb.proc is not None:
                mb.kill()
        finally:
            if ma.proc is not None:
                ma.kill()

    audit_a = check_audit_log.check(log_a, expected_branch="main", db_path=db)
    audit_b = check_audit_log.check(log_b, expected_branch="idea-b", db_path=db)
    return {
        "case": "dual_branch_concurrent_mounts",
        "result": "PASS",
        "main_events": audit_a["events"],
        "idea_b_events": audit_b["events"],
        "idea_b_branch_verified": audit_b["branch"] == "idea-b",
    }


def case_4_real_mount_terminate_process_and_remount(mount_exe: Path, cli: Path,
                                                    drive: str, workdir: Path) -> dict:
    db = workdir / "case4_kill.db"
    log1 = workdir / "case4_m1.tsv"
    log2 = workdir / "case4_m2.tsv"
    pipe1 = "proj62-ab-k1-{}".format(os.getpid())
    pipe2 = "proj62-ab-k2-{}".format(os.getpid())

    expected = {
        "src\\a.py": b"def a(): return 42\n",
        "src\\b.py": b"def b(): return 99\n",
        "中文 目录\\café.txt": "真实挂载强杀恢复".encode("utf-8"),
    }

    m1 = MountedService(mount_exe, cli, drive, log1, db, "main", pipe1, seed_sample=True)
    try:
        m1.start()
        for rel, data in expected.items():
            p = m1.root / rel
            p.parent.mkdir(parents=True, exist_ok=True)
            with p.open("wb") as f:
                f.write(data)
                f.flush()
                os.fsync(f.fileno())
        _, cp = pipe_call(cli, pipe1, ["--op", "checkpoint", "--name", "pre-kill", "--req-id", "c4-cp-1"])
        if not cp["checkpoint"]["durable"] or not cp["checkpoint"]["wal_checkpointed"]:
            raise AssertionError("pre-kill checkpoint not fully durable: {}".format(cp))
        t_kill = time.perf_counter_ns()
        m1.kill()
    finally:
        if m1.proc is not None:
            m1.kill()

    m2 = MountedService(mount_exe, cli, drive, log2, db, "main", pipe2, seed_sample=False)
    try:
        m2.start()
        _, st = pipe_call(cli, pipe2, ["--op", "status"])
        if st["startup_recovery"]["clean_previous_shutdown"]:
            raise AssertionError("Unclean mount termination was NOT detected: {}".format(st))
        for rel, data in expected.items():
            got = (m2.root / rel).read_bytes()
            if sha256_bytes(got) != sha256_bytes(data):
                raise AssertionError("Byte hash mismatch after kill+remount for {}".format(rel))
        # Case-insensitive non-ASCII check on real WinFsp mount!
        if (m2.root / "中文 目录\\CAFÉ.txt").read_bytes() != expected["中文 目录\\café.txt"]:
            raise AssertionError("Non-ASCII case-insensitive read failed on real WinFsp mount")
        (m2.root / "post_kill.txt").write_bytes(b"RECOVERED_WRITE_OK")
        _, vr = pipe_call(cli, pipe2, ["--op", "verify"])
        if not vr.get("ok"):
            raise AssertionError("Post-kill verify failed: {}".format(vr))
        t_done = time.perf_counter_ns()
        m2.stop(expect_zero_exit=True)
    finally:
        if m2.proc is not None:
            m2.kill()

    return {
        "case": "real_mount_terminate_process_and_remount",
        "result": "PASS",
        "unclean_shutdown_detected": True,
        "files_hash_verified": len(expected),
        "kill_to_remounted_and_verified_ms": (t_done - t_kill) / 1e6,
    }


def _query_delete_on_close_rows(db_path: Path, filename: str) -> list[tuple]:
    conn = sqlite3.connect(db_path.resolve().as_uri() + "?mode=ro", uri=True)
    try:
        return conn.execute(
            "SELECT op_id, state, detail FROM pending_operations "
            "WHERE branch='main' AND op='pending_delete' AND detail=? ORDER BY op_id;",
            (filename,),
        ).fetchall()
    finally:
        conn.close()


def case_5_delete_on_close_and_fault_remount_gating(mount_exe: Path, cli: Path,
                                                    drive: str, workdir: Path) -> dict:
    db = workdir / "case5_del.db"
    log1 = workdir / "case5_m1.tsv"
    log2 = workdir / "case5_m2.tsv"
    pipe1 = "proj62-ab-d1-{}".format(os.getpid())
    pipe2 = "proj62-ab-d2-{}".format(os.getpid())

    k32 = _bind_win32_file_api()
    GENERIC_READ = 0x80000000
    GENERIC_WRITE = 0x40000000
    FILE_SHARE_READ = 0x00000001
    CREATE_ALWAYS = 2
    FILE_FLAG_DELETE_ON_CLOSE = 0x04000000
    INVALID_HANDLE_VALUE = wintypes.HANDLE(-1).value
    ERROR_IO_DEVICE = 1117

    m1 = MountedService(mount_exe, cli, drive, log1, db, "main", pipe1, seed_sample=True)
    h1 = INVALID_HANDLE_VALUE
    h2 = INVALID_HANDLE_VALUE
    try:
        m1.start()

        # 5a. Real Win32 CreateFileW(FILE_FLAG_DELETE_ON_CLOSE): verify handle valid, write succeeds,
        #     file AND persisted delete-on-close intent BOTH exist BEFORE CloseHandle, and BOTH vanish AFTER CloseHandle!
        p1 = str(m1.root / "win32_doc.txt")
        h1 = k32.CreateFileW(p1, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, None,
                             CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, None)
        if h1 == INVALID_HANDLE_VALUE or not h1:
            raise OSError(ctypes.get_last_error(), "CreateFileW FILE_FLAG_DELETE_ON_CLOSE failed")
        written = wintypes.DWORD(0)
        ok_w = k32.WriteFile(h1, b"DOC_BYTES", 9, ctypes.byref(written), None)
        if not ok_w or written.value != 9:
            raise OSError(ctypes.get_last_error(), "WriteFile on FILE_FLAG_DELETE_ON_CLOSE failed")
        if not k32.FlushFileBuffers(h1):
            raise OSError(ctypes.get_last_error(), "FlushFileBuffers failed")
        if not (m1.root / "win32_doc.txt").exists():
            raise AssertionError("win32_doc.txt did not exist while delete-on-close handle was open")
        pre_close_intents = _query_delete_on_close_rows(db, "win32_doc.txt")
        if len(pre_close_intents) != 1 or not pre_close_intents[0][0].startswith("delete-on-close-"):
            raise AssertionError("Expected persisted delete-on-close intent before close, got: {}".format(pre_close_intents))

        ok_c = k32.CloseHandle(h1)
        h1 = INVALID_HANDLE_VALUE
        if not ok_c:
            raise OSError(ctypes.get_last_error(), "CloseHandle failed")

        if (m1.root / "win32_doc.txt").exists():
            raise AssertionError("FILE_FLAG_DELETE_ON_CLOSE file still existed after CloseHandle")
        post_close_intents = _query_delete_on_close_rows(db, "win32_doc.txt")
        if post_close_intents:
            raise AssertionError("Persisted delete-on-close intent was NOT cleared after clean close: {}".format(post_close_intents))

        # 5b. Real crash-before-Cleanup window (NO synthetic SQLite injection!):
        #     Open a second real Win32 FILE_FLAG_DELETE_ON_CLOSE handle -> verify intent persisted ->
        #     TerminateProcess(proj62_mount.exe) WHILE handle is still open so Cleanup never executes!
        p2 = str(m1.root / "crash_doc.txt")
        h2 = k32.CreateFileW(p2, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, None,
                             CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, None)
        if h2 == INVALID_HANDLE_VALUE or not h2:
            raise OSError(ctypes.get_last_error(), "CreateFileW crash_doc.txt failed")
        written2 = wintypes.DWORD(0)
        ok_w2 = k32.WriteFile(h2, b"CRASH_DOC", 9, ctypes.byref(written2), None)
        if not ok_w2 or written2.value != 9:
            raise OSError(ctypes.get_last_error(), "WriteFile crash_doc.txt failed")
        if not k32.FlushFileBuffers(h2):
            raise OSError(ctypes.get_last_error(), "FlushFileBuffers crash_doc.txt failed")
        crash_intents = _query_delete_on_close_rows(db, "crash_doc.txt")
        if len(crash_intents) != 1 or not crash_intents[0][0].startswith("delete-on-close-"):
            raise AssertionError("Expected persisted delete-on-close intent for crash_doc.txt: {}".format(crash_intents))

        # Kill mount while h2 is open -> Cleanup never runs, delete-on-close intent survives on disk!
        m1.kill()
    finally:
        if h1 != INVALID_HANDLE_VALUE and h1:
            k32.CloseHandle(h1)
        if h2 != INVALID_HANDLE_VALUE and h2:
            k32.CloseHandle(h2)
        if m1.proc is not None:
            m1.kill()

    # Remount MUST boot with faulted=True, unresolved_delete_faults=1, block writes with ERROR_IO_DEVICE,
    # and unlock cleanly only after ack_delete_faults!
    m2 = MountedService(mount_exe, cli, drive, log2, db, "main", pipe2, seed_sample=False)
    try:
        m2.start()
        _, st = pipe_call(cli, pipe2, ["--op", "status"])
        if not st.get("faulted") or st["startup_recovery"].get("unresolved_delete_faults") != 1:
            raise AssertionError("Mount did not boot faulted on real pre-Cleanup crash delete intent: {}".format(st))
        h_blk = k32.CreateFileW(str(m2.root / "blocked_write.txt"), GENERIC_WRITE, 0, None,
                                CREATE_ALWAYS, 0x80, None)
        if h_blk != INVALID_HANDLE_VALUE and h_blk:
            k32.CloseHandle(h_blk)
            raise AssertionError("Write CreateFileW succeeded on faulted volume!")
        blocked_winerror = ctypes.get_last_error()
        if blocked_winerror != ERROR_IO_DEVICE:
            raise AssertionError(
                "Expected Win32 ERROR_IO_DEVICE (1117) on faulted volume write, got winerror={}".format(blocked_winerror)
            )
        _, ack = pipe_call(cli, pipe2, ["--op", "ack_delete_faults"])
        if ack.get("acknowledged") != 1 or ack.get("faulted") is not False:
            raise AssertionError("ack_delete_faults failed: {}".format(ack))
        (m2.root / "after_ack.txt").write_bytes(b"UNLOCKED_OK")
        if (m2.root / "after_ack.txt").read_bytes() != b"UNLOCKED_OK":
            raise AssertionError("Write after ack_delete_faults mismatch")
        m2.stop(expect_zero_exit=True)
    finally:
        if m2.proc is not None:
            m2.kill()

    return {
        "case": "delete_on_close_and_fault_remount_gating",
        "result": "PASS",
        "win32_delete_on_close_intent_before_close": pre_close_intents[0][0],
        "win32_delete_on_close_cleared_after_close": True,
        "real_crash_before_cleanup_intent": crash_intents[0][0],
        "remount_faulted_winerror": blocked_winerror,
        "ack_delete_faults_unlocked": True,
    }


def case_6_and_7_session_readset_knowledge_and_stalled_unmount(mount_exe: Path, cli: Path,
                                                               drive: str, workdir: Path) -> dict:
    db = workdir / "case67_rs.db"
    log = workdir / "case67.tsv"
    pipe = "proj62-ab-rs-{}".format(os.getpid())

    m = MountedService(mount_exe, cli, drive, log, db, "main", pipe, seed_sample=True)
    stalled = None
    try:
        m.start()
        _, reg = pipe_call(cli, pipe, [
            "--op", "register_session", "--pid", str(os.getpid()),
            "--session", "sess-ab", "--task", "task-ab", "--tool", "python-test"
        ])
        if reg.get("status") != "ok":
            raise AssertionError("register_session failed: {}".format(reg))

        data = (m.root / "sample.bin").read_bytes()
        if data != b"ABCD":
            raise AssertionError("sample.bin read mismatch")

        _, rs = pipe_call(cli, pipe, ["--op", "readset", "--session", "sess-ab", "--task", "task-ab"])
        entries = rs.get("readset", [])
        matching = [
            e for e in entries
            if e.get("path") == "sample.bin"
            and e.get("file_version") == "v1"
            and e.get("content_sha256") == sha256_bytes(b"ABCD")
            and e.get("offset") == 0
            and e.get("length") == 4
            and e.get("observation_level") == "winfsp_callback"
        ]
        if not matching:
            raise AssertionError("Expected exact winfsp_callback ReadSet entry for sample.bin@v1: {}".format(rs))

        _, kr = pipe_call(cli, pipe, [
            "--op", "knowledge_record", "--id", "k-ab-1", "--session", "sess-ab", "--task", "task-ab"
        ])
        if kr.get("status") != "ok":
            raise AssertionError("knowledge_record failed: {}".format(kr))

        _, ev1 = pipe_call(cli, pipe, ["--op", "knowledge_eval", "--id", "k-ab-1"])
        if ev1.get("state") != "incomplete_coverage":
            raise AssertionError("Expected honest incomplete_coverage for winfsp_callback read: {}".format(ev1))

        (m.root / "sample.bin").write_bytes(b"MODIFIED_V2")
        _, ev2 = pipe_call(cli, pipe, ["--op", "knowledge_eval", "--id", "k-ab-1"])
        if ev2.get("state") != "stale" or not ev2.get("changes"):
            raise AssertionError("Expected stale after modifying sample.bin: {}".format(ev2))

        # Case 7: Connect stalled half-frame Named Pipe client (NO newline) and trigger graceful unmount!
        stalled = open_pipe_with_retry(pipe)
        stalled.write(b'{"op":"status"')
        time.sleep(0.1)
        t_stop = time.perf_counter_ns()
        m.stop(timeout_s=6.0, expect_zero_exit=True)
        stop_ms = (time.perf_counter_ns() - t_stop) / 1e6
    finally:
        if stalled is not None:
            try:
                stalled.close()
            except OSError:
                pass
        if m.proc is not None:
            m.kill()

    audit = check_audit_log.check(log, expected_branch="main", db_path=db)
    return {
        "case": "session_readset_knowledge_and_stalled_unmount",
        "result": "PASS",
        "readset_entry": {
            "path": matching[0]["path"],
            "file_version": matching[0]["file_version"],
            "content_sha256": matching[0]["content_sha256"],
            "offset": matching[0]["offset"],
            "length": matching[0]["length"],
            "observation_level": matching[0]["observation_level"],
        },
        "knowledge_initial_state": ev1["state"],
        "knowledge_post_write_state": ev2["state"],
        "stalled_pipe_unmount_ms": stop_ms,
        "audit_events": audit["events"],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mount-exe", type=Path, required=True)
    parser.add_argument("--core-cli", type=Path, required=True)
    parser.add_argument("--drive", default="W:")
    parser.add_argument("--second-drive", default="X:")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="proj62-ab-int-") as tmp:
        workdir = Path(tmp)
        results = [
            case_1_and_2_online_restore_and_cross_remount_replay(args.mount_exe, args.core_cli, args.drive, workdir),
            case_3_dual_branch_concurrent_mounts(args.mount_exe, args.core_cli, args.drive, args.second_drive, workdir),
            case_4_real_mount_terminate_process_and_remount(args.mount_exe, args.core_cli, args.drive, workdir),
            case_5_delete_on_close_and_fault_remount_gating(args.mount_exe, args.core_cli, args.drive, workdir),
            case_6_and_7_session_readset_knowledge_and_stalled_unmount(args.mount_exe, args.core_cli, args.drive, workdir),
        ]

    report = {
        "result": "PASS",
        "mount_exe": str(args.mount_exe),
        "core_cli": str(args.core_cli),
        "cases": results,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print("PASS: all {} A+B real WinFsp integration suites verified -> {}".format(len(results), args.output))


if __name__ == "__main__":
    main()
