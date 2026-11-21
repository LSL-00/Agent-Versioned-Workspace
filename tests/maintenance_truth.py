"""Exercise A's prepare/resume gate with one live client and an active write handle."""
import argparse
import csv
import io
import json
import os
from pathlib import Path
import sys
import time


def control(callbacks, command):
    start = callbacks.stat().st_size
    print(json.dumps({"mount_control": command}), flush=True)
    if sys.stdin.readline().strip() != "ack":
        raise RuntimeError("controller did not acknowledge the mount command")
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        with callbacks.open("rb") as stream:
            fields = stream.readline().decode().strip().split("\t")
            stream.seek(start)
            text = stream.read().decode("utf-8")
        for row in csv.DictReader(io.StringIO(text), fieldnames=fields, delimiter="\t"):
            if row["op"] in ("busy", "prepared", "already_prepared", "resumed"):
                return row
        time.sleep(0.02)
    raise TimeoutError("mount control response missing")


def run(root, callbacks):
    sample = root / "sample.bin"
    with sample.open("r+b", buffering=0) as writer:
        busy = control(callbacks, "prepare")
        if busy["op"] != "busy":
            raise AssertionError("prepare must reject an active writer")
        writer.seek(0)
        if writer.write(b"WXYZ") != 4:
            raise AssertionError("busy response prevented the existing writer from continuing")
        os.fsync(writer.fileno())
    deadline = time.monotonic() + 10
    while True:
        prepared = control(callbacks, "prepare")
        if prepared["op"] == "prepared":
            break
        if time.monotonic() >= deadline:
            raise TimeoutError("closed file contexts did not drain")
        time.sleep(0.05)
    repeated = control(callbacks, "prepare")
    if repeated["op"] != "already_prepared":
        raise AssertionError("prepare must be idempotent while maintenance is active")
    try:
        with sample.open("rb") as stream:
            stream.read()
    except OSError as error:
        blocked = {"errno": error.errno, "winerror": error.winerror}
    else:
        raise AssertionError("new open crossed the maintenance gate")
    if not blocked["errno"] and not blocked["winerror"]:
        raise AssertionError("missing Windows error for a blocked open")
    resumed = control(callbacks, "resume")
    if resumed["op"] != "resumed" or sample.read_bytes() != b"WXYZ":
        raise AssertionError("same live client could not reopen after resume")
    return {"result": "PASS", "client_pid": os.getpid(), "writer_prepare": busy,
            "drained_prepare": prepared, "repeated_prepare": repeated,
            "blocked_open_error": blocked, "resume": resumed, "final_bytes": "WXYZ",
            "scope": "adapter maintenance gate; backend restore not invoked"}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("root", "callbacks", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    report = run(args.root, args.callbacks)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps({"result": report["result"]}), flush=True)


if __name__ == "__main__":
    main()
