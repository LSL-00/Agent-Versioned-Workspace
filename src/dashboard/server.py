# SPDX-License-Identifier: GPL-3.0-or-later
# Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
"""Serve the local dashboard and proxy a fixed set of existing workspace RPCs."""
from __future__ import annotations

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import secrets
import subprocess
import threading
import time
from urllib.parse import urlsplit

from src.cli.proj62c import pipe_rpc

ROOT = Path(__file__).resolve().parents[2]
STATIC = Path(__file__).parent / "static"
FIELDS = {
    "status": set(), "tree": {"target", "limit", "offset"}, "history": {"path", "session", "filter_op", "limit"},
    "revisions": set(), "branches": set(), "checkpoints": set(), "knowledge_list": {"session"},
    "content": {"path", "target"}, "diff": {"from", "to"}, "readset": {"session", "task_id", "limit", "offset"},
    "knowledge_eval": {"knowledge_id"}, "verify": set(), "resume": set(),
    "checkpoint": {"name", "request_id"}, "fork": {"source", "new_branch", "request_id"},
    "restore": {"target", "request_id"},
    "knowledge_record": {"knowledge_id", "session", "task_id", "summary"},
}
MUTATING = {"checkpoint", "fork", "restore", "resume", "knowledge_record"}


class Workspace:
    def __init__(self, cli: Path, pipe: str, mount: str):
        self.cli, self.pipe, self.mount = str(cli.resolve(strict=True)), pipe, mount
        self.lock = threading.RLock()
        self.token = secrets.token_urlsafe(32)
        self.branch = None

    def call(self, op, **fields):
        if op in {"history", "readset", "revisions", "checkpoints"}:
            if self.branch is None:
                self.call("status")
            if self.branch is not None:
                fields.setdefault("branch", self.branch)
        result = pipe_rpc(self.cli, self.pipe, {"protocol_version": 1, "op": op, **fields},
                          require_ok=False)
        if op == "status" and result.get("status") == "ok":
            self.branch = result["branch"]
        return result

    def request(self, data):
        if not isinstance(data, dict) or data.get("op") not in FIELDS:
            raise ValueError("不支持的工作区操作")
        op = data["op"]
        if set(data) - (FIELDS[op] | {"op"}):
            raise ValueError("请求包含不支持的字段")
        for key, value in data.items():
            if key in {"limit", "offset"}:
                if type(value) is not int or not 0 <= value <= 1000000:
                    raise ValueError("分页参数无效")
            elif not isinstance(value, str) or len(value) > 4096:
                raise ValueError("字段必须为最多 4096 字符的文本")
        if op in {"checkpoint", "restore", "fork"} and not data.get("request_id"):
            raise ValueError("修改操作需要 request_id")
        params = {key: value for key, value in data.items() if key != "op"}
        if op == "history":
            params["limit"] = min(params.get("limit", 40), 40)
        if op == "tree":
            params["limit"] = min(params.get("limit", 80), 80)
        if op == "readset":
            params["limit"] = min(params.get("limit", 80), 80)
        if op == "content":
            params["preview_bytes"] = 8192
        with self.lock:
            if op == "restore":
                current = self.call("status")
                if current.get("status") != "ok":
                    return current
                if current.get("maintenance"):
                    return {"status": "busy", "error": "工作区已有维护操作，请确认后恢复访问"}
                prepared = self.call("prepare")
                if prepared.get("control") != "prepared":
                    return {"status": "busy", "error": "活动句柄尚未释放或维护入口被占用", "details": prepared}
                try:
                    restored = self.call(op, **params)
                finally:
                    resumed = self.call("resume")
                return {"status": restored.get("status", "io_error") if resumed.get("status") == "ok"
                        else "resume_failed", "result": restored, "resume": resumed}
            if op == "knowledge_record":
                params.update(kind="manual_note", coverage_complete=False,
                              coverage_note="通过面板记录的人工结论，输入覆盖未独立验证")
            return self.call(op, **params)

    def snapshot(self):
        with self.lock:
            status = self.call("status")
            if status.get("status") != "ok":
                return {"status": status.get("status", "io_error"), "error": status.get("error", "服务不可用")}
            def section(op, **fields):
                try:
                    return self.call(op, **fields)
                except (OSError, RuntimeError, ValueError, subprocess.TimeoutExpired) as error:
                    return {"status": "unavailable", "error": str(error)}

            responses = {
                "workspace": status,
                "tree": section("tree", target=str(status["head_revision"]), limit=80),
                "history": section("history", limit=40),
                "revisions": section("revisions"), "checkpoints": section("checkpoints"),
                "branches": section("branches"), "readset": section("readset", limit=80),
                "knowledge": section("knowledge_list"),
            }
            return {"status": "ok", "updated_ms": int(time.time() * 1000), **responses}


class DashboardServer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address, workspace):
        super().__init__(address, Handler)
        self.workspace = workspace


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def send(self, status, body, mime="application/json; charset=utf-8"):
        raw = body if isinstance(body, bytes) else json.dumps(body, ensure_ascii=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; script-src 'self'; style-src 'self'; "
                         "img-src 'self' data:; connect-src 'self'; frame-ancestors 'none'; base-uri 'none'")
        self.end_headers()
        self.wfile.write(raw)

    def local_request(self):
        hosts = {f"127.0.0.1:{self.server.server_port}", f"localhost:{self.server.server_port}"}
        if self.headers.get("Host") not in hosts:
            self.send(403, {"error": "仅允许本机地址访问"})
            return False
        origin = self.headers.get("Origin")
        if origin and origin not in {"http://" + host for host in hosts}:
            self.send(403, {"error": "请求来源与本机控制台不一致"})
            return False
        if self.headers.get("Sec-Fetch-Site") == "cross-site":
            self.send(403, {"error": "拒绝跨站请求"})
            return False
        return True

    def do_GET(self):
        if not self.local_request():
            return
        path = urlsplit(self.path).path
        files = {"/": ("index.html", "text/html; charset=utf-8"),
                 "/app.js": ("app.js", "text/javascript; charset=utf-8"),
                 "/style.css": ("style.css", "text/css; charset=utf-8")}
        try:
            if path in files:
                name, mime = files[path]
                self.send(200, (STATIC / name).read_bytes(), mime)
            elif path == "/api/config":
                ws = self.server.workspace
                self.send(200, {"token": ws.token, "mount": ws.mount, "pipe": ws.pipe})
            elif path == "/api/snapshot":
                self.send(200, self.server.workspace.snapshot())
            elif path == "/api/evidence":
                folder = ROOT / "evidence/windows/a-independent-delivery"
                index = json.loads((folder / "index.json").read_text(encoding="utf-8-sig"))
                benchmark = next(row for row in index if row["name"] == "benchmark")
                persistent = ROOT / "evidence/windows/dashboard-20261125/persistent-benchmark.json"
                persistent_available = persistent.is_file()
                self.send(200, {"label": "持久化工作区 · 2026-11-25" if persistent_available else "A 独立交付 · 2026-11-21",
                               "persistent": persistent_available,
                               "acceptance": json.loads((folder / "acceptance.json").read_text(encoding="utf-8-sig")),
                               "benchmark": json.loads(persistent.read_text(encoding="utf-8")) if persistent_available else
                                   json.loads((folder / benchmark["path"] / "application-truth.json").read_text())})
            else:
                self.send(404, {"error": "页面不存在"})
        except (OSError, RuntimeError, ValueError, TimeoutError, subprocess.TimeoutExpired) as error:
            self.send(503, {"status": "unavailable", "error": str(error)})

    def do_POST(self):
        if not self.local_request():
            return
        if urlsplit(self.path).path != "/api/rpc":
            self.send(404, {"error": "接口不存在"})
            return
        if not secrets.compare_digest(self.headers.get("X-Workspace-Token", ""), self.server.workspace.token):
            self.send(403, {"error": "请刷新控制台后重试"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            if not 0 < length <= 16384:
                raise ValueError("请求长度无效")
            self.connection.settimeout(15)
            data = json.loads(self.rfile.read(length))
            self.send(200, self.server.workspace.request(data))
        except (ValueError, TypeError) as error:
            self.send(400, {"error": str(error)})
        except (OSError, RuntimeError, TimeoutError, subprocess.TimeoutExpired) as error:
            self.send(503, {"status": "unavailable", "error": str(error)})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--core-cli", type=Path, required=True)
    parser.add_argument("--pipe", required=True)
    parser.add_argument("--mount", default="W:\\")
    parser.add_argument("--port", type=int, default=8765)
    args = parser.parse_args()
    server = DashboardServer(("127.0.0.1", args.port), Workspace(args.core_cli, args.pipe, args.mount))
    print(f"工作区控制台 http://127.0.0.1:{server.server_port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
