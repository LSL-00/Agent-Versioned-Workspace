"""HTTP dashboard truth against an actual persistent WinFsp mount."""
import json
import os
from pathlib import Path
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from src.dashboard.server import DashboardServer, Workspace
from ab_persistent_mount_truth import MountedService


def main():
    folder = ROOT / "results" / ("dashboard-" + time.strftime("%Y%m%d-%H%M%S"))
    folder.mkdir(parents=True)
    cli = ROOT / "build/core-mingw/proj62_core.exe"
    pipe = "dashboard-test-" + uuid.uuid4().hex
    mount = MountedService(ROOT / "build/windows-fs/proj62_mount.exe", cli, "W:",
                           folder / "callbacks.tsv", folder / "workspace.db", "main", pipe,
                           winfsp_bin=str(ROOT / "bin"))
    ws = Workspace(cli, pipe, "W:\\")
    server = DashboardServer(("127.0.0.1", 0), ws)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    reports = []

    def http(path, data=None, token=True, origin=None):
        headers = {}
        if token:
            headers["X-Workspace-Token"] = ws.token
        if origin:
            headers["Origin"] = origin
        raw = json.dumps(data).encode() if data is not None else None
        req = urllib.request.Request("http://127.0.0.1:" + str(server.server_port) + path,
                                     data=raw, headers=headers)
        try:
            with urllib.request.urlopen(req, timeout=30) as response:
                body = response.read()
                return response.status, json.loads(body) if path.startswith("/api/") else body
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read())

    def rpc(op, **fields):
        status, result = http("/api/rpc", {"op": op, **fields})
        assert status == 200, result
        return result

    def passed(name):
        reports.append({"case": name, "status": "PASS"})
        print("PASS " + name, flush=True)

    try:
        mount.start()
        thread.start()
        assert http("/")[0] == 200
        assert http("/api/config")[1]["pipe"] == pipe
        assert http("/api/rpc", {"op": "verify"}, token=False)[0] == 403
        assert http("/api/rpc", {"op": "verify"}, origin="https://example.org")[0] == 403
        assert http("/api/rpc", {"op": "shell", "command": "whoami"})[0] == 400
        assert http("/../server.py")[0] == 404
        passed("HTTP token, origin, operation allowlist and static boundary")
        target = Path("W:/example.txt")
        target.write_text("version one\n", encoding="utf-8")
        assert rpc("checkpoint", name="dashboard-safe", request_id=uuid.uuid4().hex)["status"] == "ok"
        old = rpc("status")["head_revision"]
        target.write_text("version two\n", encoding="utf-8")
        assert rpc("diff", **{"from": str(old), "to": "HEAD"})["entries"]
        result = rpc("restore", target="dashboard-safe", request_id=uuid.uuid4().hex)
        assert result["status"] == "ok", result
        assert target.read_text() == "version one\n"
        assert not rpc("status")["maintenance"]
        passed("real checkpoint, diff, restore and resume")
        with target.open("rb"):
            result = rpc("restore", target="dashboard-safe", request_id=uuid.uuid4().hex)
            assert result["status"] == "busy", result
        assert not rpc("status")["maintenance"]
        passed("active handle blocks restore without leaving maintenance")
        assert rpc("fork", source="dashboard-safe", new_branch="dashboard-idea",
                   request_id=uuid.uuid4().hex)["status"] == "ok"
        assert any(b["name"] == "dashboard-idea" for b in rpc("branches")["branches"])
        assert rpc("status")["branch"] == "main"
        passed("fork visible through live RPC")
        (Path("W:/large.txt")).write_bytes(b"a" * 100000)
        preview = rpc("content", path="/large.txt")
        assert preview["truncated"] and preview["total_bytes"] == 100000, preview
        assert len(preview["hex"]) == 16384
        for i in range(83):
            Path("W:/page-%03d.txt" % i).write_text(str(i))
        first = rpc("tree", limit=80)
        second = rpc("tree", limit=80, offset=first["next_offset"])
        assert first["total_entries"] > 80 and second["entries"]
        assert len(first["entries"]) <= 80
        passed("large content preview and tree pagination")
        command = [sys.executable, "-B", "-m", "src.cli.proj62c", "session", "run",
                   "--session", "dashboard-reader", "--actor", "agent", "--branch", "main",
                   "--task", "dashboard-truth", "--tool", "python", "--pipe", pipe,
                   "--core-cli", str(cli), "--events", str(folder / "launcher.jsonl"),
                   "--registration", str(folder / "registration.json"), "--cwd", "W:\\",
                   "--", sys.executable, "-c", "from pathlib import Path; print(Path('example.txt').read_text())"]
        proc = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=30)
        assert proc.returncode == 0, proc.stdout + proc.stderr
        reads = rpc("readset", session="dashboard-reader")
        assert any(r["path"].lstrip("/") == "example.txt" for r in reads["readset"]), reads
        assert rpc("knowledge_record", knowledge_id="dashboard-note", session="dashboard-reader",
                   summary="人工读取实验")["status"] == "ok"
        evaluation = rpc("knowledge_eval", knowledge_id="dashboard-note")
        assert evaluation["state"] == "incomplete_coverage", evaluation
        target.write_text("changed input\n")
        assert rpc("knowledge_eval", knowledge_id="dashboard-note")["state"] == "stale"
        passed("registered session ReadSet and knowledge staleness")
        snapshot = http("/api/snapshot")[1]
        assert snapshot["status"] == "ok", snapshot
        assert all(snapshot[k]["status"] == "ok" for k in
                   ("tree", "history", "readset", "knowledge", "checkpoints", "revisions", "branches")), snapshot
        assert http("/api/evidence")[0] == 200
        assert rpc("verify")["ok"]
        passed("full snapshot, archived evidence and integrity")
        mount.stop()
        mount.start()
        assert target.read_text() == "changed input\n"
        assert any(c["name"] == "dashboard-safe" for c in rpc("checkpoints")["checkpoints"])
        passed("remount retains files and checkpoints")
    except BaseException as error:
        reports.append({"case": "failure", "status": "FAIL", "error": repr(error)})
        raise
    finally:
        server.shutdown() if thread.is_alive() else None
        server.server_close()
        mount.stop()
        (folder / "dashboard-truth.json").write_text(json.dumps(reports, indent=2), encoding="utf-8")
        print(folder, flush=True)


if __name__ == "__main__":
    main()
