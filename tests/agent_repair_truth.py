"""Measure an actual Codex CLI repair in a fresh Windows workspace."""
import argparse
import ast
from difflib import unified_diff
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from check_cross_session_attribution import target_rows
from cross_session_truth import process_identity
from mapped_read_truth import log_end
from windows_process_job import ProcessJob

SOURCE = b"""def total_after_discount(subtotal_cents, discount_percent):
    return subtotal_cents + subtotal_cents * discount_percent // 100
"""
TEST = b"""import os
import unittest

from totals import total_after_discount


class TotalsTests(unittest.TestCase):
    def test_discount(self):
        self.assertEqual(total_after_discount(1000, 15), 850)

    def test_no_discount(self):
        self.assertEqual(total_after_discount(1000, 0), 1000)


if __name__ == "__main__":
    print("PROJ62_TEST_PID={}".format(os.getpid()), flush=True)
    unittest.main()
"""
PROMPT = """Repair this synthetic Python project. Work only in the current folder.
Inspect totals.py and test_totals.py. The function in totals.py should return the
total after deducting the supplied percentage discount. Fix totals.py and leave
test_totals.py unchanged. After editing, run exactly: python -B test_totals.py
Report the test result. Do not inspect other folders or use external services.
"""
FIXTURE_PROMPT = """Repair this synthetic Python project using the repair tools.
Use read_sources to inspect totals.py and test_totals.py. Fix the arithmetic in
totals.py using replace_totals and leave test_totals.py unchanged. Use run_tests
to execute the supplied tests and report the outcome. Use only these three tools.
"""


def fixture_tools(project, test_runner=None):
    test_runner = test_runner or run_tests
    tools = [
        {"name": "read_sources", "description": "Read the two Python files in the fixture",
         "inputSchema": {"type": "object", "properties": {}}},
        {"name": "replace_totals", "description": "Replace totals.py with one arithmetic function",
         "inputSchema": {"type": "object", "properties": {"source": {"type": "string"}},
                         "required": ["source"]}},
        {"name": "run_tests", "description": "Run python -B test_totals.py in the fixture",
         "inputSchema": {"type": "object", "properties": {}}},
    ]
    source = project / "totals.py"

    def call(name, arguments):
        if name == "read_sources":
            return {path.name: path.read_text(encoding="utf-8")
                    for path in (source, project / "test_totals.py")}
        if name == "run_tests":
            return test_runner(project)
        if name != "replace_totals":
            raise ValueError("unknown fixture tool")

        text = arguments["source"]
        if len(text) > 4096:
            raise ValueError("source exceeds the fixture size limit")
        tree = ast.parse(text)
        function, = tree.body
        if not isinstance(function, ast.FunctionDef):
            raise ValueError("expected the original function")
        ret, = function.body
        original = ast.parse(SOURCE).body[0]
        if (function.name != original.name or function.decorator_list or function.returns
                or ast.dump(function.args) != ast.dump(original.args)
                or not isinstance(ret, ast.Return) or ret.value is None):
            raise ValueError("keep the original function signature and a single return")
        arithmetic = (ast.BinOp, ast.Add, ast.Sub, ast.Mult, ast.Div, ast.FloorDiv, ast.Mod,
                      ast.Load, ast.Name, ast.Constant)
        for part in ast.walk(ret.value):
            if (not isinstance(part, arithmetic)
                    or isinstance(part, ast.Constant) and type(part.value) is not int
                    or isinstance(part, ast.Name) and part.id not in {"subtotal_cents", "discount_percent"}):
                raise ValueError("only arithmetic on the fixture parameters and integer constants is allowed")
        source.write_text(text, encoding="utf-8")
        return {"written": source.name}

    for line in sys.stdin:
        request = json.loads(line)
        if "id" not in request:
            continue
        method = request["method"]
        params = request.get("params", {})
        response = {"jsonrpc": "2.0", "id": request["id"]}
        if method == "initialize":
            response["result"] = {"protocolVersion": params["protocolVersion"], "capabilities": {"tools": {}},
                                  "serverInfo": {"name": "proj62-fixture", "version": "1"}}
        elif method == "tools/list":
            response["result"] = {"tools": tools}
        elif method == "tools/call":
            error = False
            try:
                result = call(params["name"], params.get("arguments", {}))
            except (ValueError, KeyError, TypeError, OSError, SyntaxError, subprocess.TimeoutExpired) as exc:
                result = {"error": str(exc)}
                error = True
            response["result"] = {"content": [{"type": "text", "text": json.dumps(result)}], "isError": error}
        elif method == "ping":
            response["result"] = {}
        else:
            response["error"] = {"code": -32601, "message": "Method not found"}
        print(json.dumps(response), flush=True)


def save_json(path, data):
    path.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")


def run_tests(project):
    result = subprocess.run(["python", "-B", "test_totals.py"], cwd=project,
                            capture_output=True, text=True, timeout=15)
    return {"exit": result.returncode, "stdout": result.stdout, "stderr": result.stderr}


def launch(codex, project, output, timeout, use_fixture_tools):
    started_ns = time.time_ns()
    command = [codex, "exec", "--skip-git-repo-check", "--ignore-user-config",
               "--ephemeral", "--sandbox", "workspace-write",
               "--config", 'windows.sandbox="unelevated"', "--json"]
    if use_fixture_tools:
        server_args = ["-B", str(Path(__file__).resolve()), "--fixture-tools", str(project)]
        command += ["--config", "mcp_servers.repair.command=" + json.dumps(sys.executable),
                    "--config", "mcp_servers.repair.args=" + json.dumps(server_args),
                    "--config", 'mcp_servers.repair.default_tools_approval_mode="approve"']
    command.append("-")
    environment = os.environ.copy()
    # Run a separate CLI session, without the desktop app's package or tool routing.
    for name in ("CODEX_WINDOWS_REGISTERED_CORE", "CODEX_WINDOWS_SANDBOX_PACKAGE_FAMILY",
                 "CODEX_APP_RUNTIME_CLI_PATH", "CODEX_APP_TOOLS_PIPE_PATH", "CODEX_SHELL",
                 "CODEX_SESSION_ID", "CODEX_THREAD_ID", "CODEX_TOOL_CALL_ID"):
        environment.pop(name, None)
    with ProcessJob() as job, (output / "agent.jsonl").open("wb") as stdout, \
            (output / "agent-stderr.txt").open("wb") as stderr:
        with subprocess.Popen(command, cwd=project, stdin=subprocess.PIPE, stdout=stdout, stderr=stderr,
                              encoding="utf-8", env=environment) as agent:
            try:
                job.add_root(agent.pid)
                identity = process_identity(agent.pid)
                agent.communicate(FIXTURE_PROMPT if use_fixture_tools else PROMPT, timeout=timeout)
            finally:
                if agent.poll() is None:
                    agent.kill()
                    agent.communicate()
        events = job.notifications()
    return {"exit": agent.returncode, "root": identity, "job_notifications": events,
            "command": command[1:], "started_ns": started_ns, "finished_ns": time.time_ns()}


def agent_test(events):
    for event in reversed(events):
        item = event.get("item", {})
        if event.get("type") != "item.completed":
            continue
        if item.get("type") == "mcp_tool_call" and item.get("tool") == "run_tests" and item.get("result"):
            result = json.loads(item["result"]["content"][0]["text"])
            if "exit" not in result:
                continue
            output = result["stdout"] + result["stderr"]
            command = "repair.run_tests (python -B test_totals.py)"
            exit_code = result["exit"]
        elif item.get("type") == "command_execution" and "test_totals.py" in item.get("command", ""):
            output = item.get("aggregated_output", "")
            command = item["command"]
            exit_code = item["exit_code"]
        else:
            continue
        marker = re.search(r"(?m)^PROJ62_TEST_PID=(\d+)\s*$", output)
        if marker and exit_code == 0 and "Ran 2 tests" in output and re.search(r"(?m)^OK\s*$", output):
            return {"pid": int(marker.group(1)), "command": command, "output": output}
    return None


def analyze_callbacks(callbacks, source_id_before, source_id_after, window, launch_record, test):
    members = {item["pid"] for item in launch_record["job_notifications"] if item["kind"] == "new_process"}
    first, last = window
    ids = {source_id_before, source_id_after}
    rows = sorted((row for file_id in ids for stop, row in target_rows(callbacks, file_id)
                   if first < stop <= last and row["op"] in ("read", "write")
                   and row["evidence"] == "opening_process" and int(row["opener_pid"]) in members),
                  key=lambda row: int(row["sequence"]))
    writes = [row for row in rows if row["op"] == "write" and int(row["file_id"]) == source_id_after]
    first_write = int(writes[0]["sequence"]) if writes else 0
    reads_before = [row for row in rows if row["op"] == "read" and int(row["file_id"]) == source_id_before
                    and int(row["sequence"]) < first_write and row["version"]]
    test_pid = test["pid"] if test else 0
    test_reads = [row for row in rows if row["op"] == "read" and int(row["file_id"]) == source_id_after
                  and int(row["opener_pid"]) == test_pid and writes
                  and int(row["sequence"]) > int(writes[-1]["sequence"])
                  and row["version"] == writes[-1]["version"]]
    return {"agent_initial_reads": reads_before, "agent_source_writes": writes, "test_source_reads": test_reads,
            "test_process_in_job": test_pid in members, "root_in_job": launch_record["root"]["pid"] in members}


def run(root, output, callbacks, codex, timeout, use_fixture_tools, project_name="agent-repair"):
    if not project_name or Path(project_name).name != project_name or project_name in (".", ".."):
        raise ValueError("project name must be one path component")
    project = root / project_name
    project.mkdir()
    source = project / "totals.py"
    tests = project / "test_totals.py"
    source.write_bytes(SOURCE)
    tests.write_bytes(TEST)
    (output / "source-before.py").write_bytes(SOURCE)
    (output / "test_totals.py").write_bytes(TEST)
    (output / "prompt.txt").write_text(FIXTURE_PROMPT if use_fixture_tools else PROMPT, encoding="utf-8")
    baseline = run_tests(project)
    save_json(output / "baseline.json", baseline)
    if baseline["exit"] != 1 or "AssertionError: 1150 != 850" not in baseline["stderr"]:
        raise AssertionError("fixture did not produce its expected failure")

    source_id_before = source.stat().st_ino
    start = log_end(callbacks)
    registration = launch(codex, project, output, timeout, use_fixture_tools)
    stop = log_end(callbacks)
    save_json(output / "registration.json", registration)

    events = [json.loads(line) for line in (output / "agent.jsonl").read_text(encoding="utf-8-sig").splitlines()]
    test = agent_test(events)
    repaired = source.read_bytes()
    (output / "source-after.py").write_bytes(repaired)
    diff = unified_diff(SOURCE.decode().splitlines(keepends=True),
                        repaired.decode().splitlines(keepends=True), "before/totals.py", "after/totals.py")
    (output / "repair.diff").write_text("".join(diff), encoding="utf-8")
    verification = run_tests(project)
    source_id_after = source.stat().st_ino
    coverage = (analyze_callbacks(callbacks, source_id_before, source_id_after, (start, stop), registration, test)
                if callbacks else {"status": "not_measured_native_ntfs"})
    test_unchanged = tests.read_bytes() == TEST
    coverage_ok = all(coverage.values()) if callbacks else True
    complete = (registration["exit"] == 0 and test and verification["exit"] == 0
                and test_unchanged and repaired != SOURCE and coverage_ok)
    return {"result": "PASS" if complete else "GAPS_OBSERVED", "agent_exit": registration["exit"],
            "access": "fixture_tools" if use_fixture_tools else "native_tools",
            "observation_scope": "mounted_callbacks" if callbacks else "native_agent_only",
            "agent_test": test, "independent_test": verification, "test_unchanged": test_unchanged,
            "initial_sha256": hashlib.sha256(SOURCE).hexdigest(),
            "repaired_sha256": hashlib.sha256(repaired).hexdigest(),
            "initial_file_id": source_id_before, "repaired_file_id": source_id_after,
            "log_window": [start, stop], "coverage": coverage}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fixture-tools", type=Path)
    parser.add_argument("--use-fixture-tools", action="store_true")
    parser.add_argument("--native-baseline", action="store_true",
                        help="run the Agent task on NTFS without claiming mount callback coverage")
    for name in ("root", "callbacks", "output"):
        parser.add_argument("--" + name, type=Path)
    parser.add_argument("--codex")
    parser.add_argument("--timeout", type=int, default=180)
    parser.add_argument("--project-name", default="agent-repair")
    args = parser.parse_args()
    if args.fixture_tools:
        fixture_tools(args.fixture_tools)
        return
    if not all((args.root, args.output, args.codex)) or (not args.native_baseline and not args.callbacks):
        parser.error("supply --root, --output, --codex, and either --callbacks or --native-baseline")
    result = run(Path(os.path.abspath(args.root)), args.output.parent.resolve(),
                 args.callbacks, args.codex, args.timeout, args.use_fixture_tools, args.project_name)
    save_json(args.output, result)
    print(result["result"], args.output, flush=True)
    return 0 if result["result"] == "PASS" else 2


if __name__ == "__main__":
    raise SystemExit(main())
