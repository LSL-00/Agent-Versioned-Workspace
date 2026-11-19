"""Release two processes from one Windows event to race rename against delete."""
import argparse
from collections import Counter, defaultdict
from contextlib import ExitStack
import csv
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from uuid import uuid4

from root_namespace_truth import DELETE_PENDING, open_error
from windows_concurrency_truth import (
    ACCESS_DENIED, FILE_NOT_FOUND, SHARING_VIOLATION, api, close_handle, delete, move,
)

CREATE_EVENT = api("CreateEventW", W.HANDLE, W.LPVOID, W.BOOL, W.BOOL, W.LPCWSTR)
OPEN_EVENT = api("OpenEventW", W.HANDLE, W.DWORD, W.BOOL, W.LPCWSTR)
SET_EVENT = api("SetEvent", W.BOOL, W.HANDLE)
WAIT = api("WaitForSingleObject", W.DWORD, W.HANDLE, W.DWORD)
COUNTER = api("QueryPerformanceCounter", W.BOOL, C.POINTER(C.c_longlong))
FREQUENCY = api("QueryPerformanceFrequency", W.BOOL, C.POINTER(C.c_longlong))
SYNCHRONIZE = 0x100000
EVENT_MODIFY_STATE = 0x0002
TIMEOUT_MS = 10000
LOSER_ERRORS = {ACCESS_DENIED, FILE_NOT_FOUND, SHARING_VIOLATION, DELETE_PENDING}


def checked(value):
    if not value:
        raise C.WinError(C.get_last_error())
    return value


def ticks(function=COUNTER):
    value = C.c_longlong()
    checked(function(C.byref(value)))
    return value.value


def wait(handle):
    result = WAIT(handle, TIMEOUT_MS)
    if result == 258:
        raise TimeoutError("namespace race gate timed out")
    if result != 0:
        raise C.WinError(C.get_last_error())


def child(gate_name, ready_name, action, source, target):
    with ExitStack() as stack:
        gate = checked(OPEN_EVENT(SYNCHRONIZE, False, gate_name))
        stack.callback(close_handle, gate)
        ready = checked(OPEN_EVENT(EVENT_MODIFY_STATE, False, ready_name))
        stack.callback(close_handle, ready)
        checked(SET_EVENT(ready))
        wait(gate)
        started = ticks()
        error = move(source, target) if action == "rename" else delete(source)
        ended = ticks()
    print(json.dumps({"pid": os.getpid(), "operation": action, "error": error,
                      "start_tick": started, "end_tick": ended}))


def run_contenders(source, target, launch_order):
    gate_name = "Local\\proj62-race-" + uuid4().hex
    command = [sys.executable, "-B", str(Path(__file__).resolve()), "--child", gate_name]
    with ExitStack() as stack:
        gate = checked(CREATE_EVENT(None, True, False, gate_name))
        stack.callback(close_handle, gate)
        children = []
        try:
            for action in launch_order:
                ready_name = gate_name + "-" + action
                ready = checked(CREATE_EVENT(None, True, False, ready_name))
                stack.callback(close_handle, ready)
                process = subprocess.Popen(command + [ready_name, action, str(source), str(target)],
                                           stdout=subprocess.PIPE, text=True)
                children.append((process, ready))
            for _, ready in children:
                wait(ready)
            released = ticks()
            checked(SET_EVENT(gate))
            calls = {}
            for process, _ in children:
                stdout, _ = process.communicate(timeout=TIMEOUT_MS / 1000)
                if process.returncode:
                    raise RuntimeError("namespace race contender failed")
                call = json.loads(stdout)
                calls[call["operation"]] = call
            return released, calls
        finally:
            for process, _ in children:
                if process.poll() is None:
                    process.kill()
                process.communicate(timeout=TIMEOUT_MS / 1000)


def run_round(root, index):
    source = root / ("race-{:03d}.src".format(index))
    target = source.with_suffix(".dst")
    payload = ("payload-{}".format(index)).encode("ascii")
    with source.open("xb") as stream:
        stream.write(payload)
    file_id = source.stat().st_ino
    launch_order = ("rename", "delete") if index % 2 == 0 else ("delete", "rename")
    released, calls = run_contenders(source, target, launch_order)
    rename, unlink = calls["rename"], calls["delete"]
    succeeded = frozenset(action for action, call in calls.items() if call["error"] == 0)
    outcome = {
        frozenset({"rename"}): "rename_only",
        frozenset({"delete"}): "delete_only",
        frozenset({"rename", "delete"}): "both_success",
    }.get(succeeded, "neither_succeeded")
    source_error = open_error(source)
    target_error = open_error(target)
    target_id = target.stat().st_ino if target_error == 0 else None
    target_bytes = target.read_bytes().hex() if target_error == 0 else None
    overlaps = max(rename["start_tick"], unlink["start_tick"]) < min(
        rename["end_tick"], unlink["end_tick"])
    violations = []
    if not file_id or not succeeded or source_error != FILE_NOT_FOUND:
        violations.append("expected at least one success and an absent source")
    if any(call["error"] not in LOSER_ERRORS for name, call in calls.items()
           if name not in succeeded):
        violations.append("unexpected error from failed operation")
    if outcome == "rename_only" and (target_error, target_id, target_bytes) != (
            0, file_id, payload.hex()):
        violations.append("rename alone must preserve destination ID and bytes")
    if "delete" in succeeded and target_error != FILE_NOT_FOUND:
        violations.append("successful delete must leave no destination")
    if outcome == "both_success" and not overlaps:
        violations.append("both operations succeeded outside an overlapping interval")
    if any(not released <= call["start_tick"] <= call["end_tick"] for call in calls.values()):
        violations.append("invalid timing around gate release")
    return {"index": index, "source": source.name, "target": target.name, "file_id": file_id,
            "payload_hex": payload.hex(), "launch_order": launch_order,
            "gate_release_tick": released, "calls": calls, "overlap": overlaps,
            "outcome": outcome, "source_open_error": source_error, "target_open_error": target_error,
            "target_file_id": target_id, "target_bytes_hex": target_bytes, "violations": violations}


def compare_callbacks(path, rounds):
    by_file = defaultdict(list)
    with path.open(newline="", encoding="utf-8") as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            if row["op"] in ("rename", "delete"):
                by_file[row["file_id"]].append(row)
    for entry in rounds:
        rows = by_file.get(str(entry["file_id"]), [])
        entry["namespace_callbacks"] = rows
        source, target = "\\" + entry["source"], "\\" + entry["target"]
        rename = ("rename", source, target, "v2")
        expected = {
            "rename_only": [rename],
            "delete_only": [("delete", source, "", "v2")],
            "both_success": [rename, ("delete", target, "", "v2")],
        }.get(entry["outcome"], [])
        actual = [(row["op"], row["old_path"].lower(), row["new_path"].lower(), row["version"])
                  for row in rows]
        sequences = [int(row["sequence"]) for row in rows]
        if actual != expected or sequences != sorted(set(sequences)) or any(
                sequence <= 0 for sequence in sequences):
            entry["violations"].append("namespace callback paths, versions or order mismatch")
        for row in rows:
            request_pid = entry["calls"][row["op"]]["pid"]
            opener_pid = int(row["opener_pid"])
            if row["op"] == "rename" and opener_pid != request_pid:
                entry["violations"].append("rename opener PID mismatch")
            if row["op"] == "delete":
                entry["delete_cleanup_opener_matches_requester"] = opener_pid == request_pid


def main():
    if len(sys.argv) == 7 and sys.argv[1] == "--child":
        child(*sys.argv[2:])
        return 0
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--callbacks", type=Path)
    parser.add_argument("--rounds", type=int, default=24, choices=range(1, 101),
                        metavar="1..100")
    args = parser.parse_args()
    if args.callbacks:
        rounds = [run_round(args.root, i) for i in range(args.rounds)]
        compare_callbacks(args.callbacks, rounds)
    else:
        with tempfile.TemporaryDirectory(prefix="proj62-race-", dir=args.root) as directory:
            rounds = [run_round(Path(directory), i) for i in range(args.rounds)]

    counts = Counter(entry["outcome"] for entry in rounds)
    overlaps = sum(entry["overlap"] for entry in rounds)
    violations = sum(bool(entry["violations"]) for entry in rounds)
    summary = {"result": "PASS" if not violations and overlaps else "FAIL",
               "rounds": len(rounds), "overlaps": overlaps, "outcomes": dict(counts),
               "violating_rounds": violations, "qpc_ticks_per_second": ticks(FREQUENCY)}
    if args.callbacks:
        summary["delete_cleanup_opener_mismatches"] = sum(
            entry.get("delete_cleanup_opener_matches_requester") is False for entry in rounds)
    args.output.write_text(json.dumps({"summary": summary, "observations": rounds}, indent=2)
                           + "\n", encoding="utf-8")
    print(json.dumps(summary))
    return 0 if summary["result"] == "PASS" else 2


if __name__ == "__main__":
    sys.exit(main())
