"""Compare a child reading an inherited handle with a child opening its own."""
import argparse
import csv
import json
import msvcrt
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from two_process_io import record


def read_slice(stream, offset, length):
    stream.seek(offset)
    data = stream.read(length)
    return record("read", stream, data, offset)


def child(handle, path):
    fd = msvcrt.open_osfhandle(handle, os.O_RDONLY | os.O_BINARY)
    with os.fdopen(fd, "rb", buffering=0) as inherited:
        first = read_slice(inherited, 1, 2)
    with open(path, "rb", buffering=0) as own:
        second = read_slice(own, 3, 1)
    print(json.dumps({"pid": os.getpid(), "parent_pid": os.getppid(),
                      "inherited": first, "own_open": second}))


def capture(path):
    with path.open("rb", buffering=0) as parent:
        handle = msvcrt.get_osfhandle(parent.fileno())
        original = os.get_handle_inheritable(handle)
        info = subprocess.STARTUPINFO(lpAttributeList={"handle_list": [handle]})
        os.set_handle_inheritable(handle, True)
        try:
            result = subprocess.check_output(
                [sys.executable, str(Path(__file__).resolve()), "--child", str(handle), str(path)],
                startupinfo=info, close_fds=True, text=True, timeout=15,
            )
        finally:
            os.set_handle_inheritable(handle, original)
        if parent.tell() != 3:
            raise AssertionError("expected the inherited handle to share its file position")
    events = json.loads(result)
    first, second = events["inherited"], events["own_open"]
    if events["parent_pid"] != os.getpid() or events["pid"] == os.getpid():
        raise AssertionError("expected separate parent and child")
    if (first["bytes_hex"], second["bytes_hex"]) != ("4243", "44"):
        raise AssertionError("unexpected inherited or self-open read result")
    if (first["file_id"], first["volume_id"]) != (second["file_id"], second["volume_id"]):
        raise AssertionError("reads should target the same file")
    events["result"] = "PASS"
    return events


def compare(truth, rows):
    cases = []
    for name, opener in (("inherited", truth["parent_pid"]), ("own_open", truth["pid"])):
        observed = truth[name]
        reads = [row for row in rows if row["op"] == "read" and row["file_id"] == "1" and
                 int(row["offset"]) == observed["offset"] and
                 int(row["length"]) == observed["length"]]
        match = [row for row in reads if int(row["opener_pid"]) == opener and
                 row["evidence"] == "opening_process" and row["version"]]
        cases.append({"case": name, "actual_reader_pid": observed["pid"],
                      "expected_opener_pid": opener, "actual_bytes_hex": observed["bytes_hex"],
                      "callbacks": reads, "opener_match": len(match) == 1})
    ids = [item["callbacks"][0]["open_id"] for item in cases if len(item["callbacks"]) == 1]
    passed = all(item["opener_match"] for item in cases) and len(set(ids)) == 2
    return {"result": "MATCHED_HANDLE_ORIGINS" if passed else "INCOMPLETE_HANDLE_EVIDENCE",
            "cases": cases}


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--child":
        child(int(sys.argv[2]), sys.argv[3])
        return 0
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--callbacks", type=Path)
    parser.add_argument("--coverage", type=Path)
    args = parser.parse_args()
    if bool(args.callbacks) != bool(args.coverage):
        parser.error("supply callbacks and coverage together")
    root = Path(os.path.abspath(args.root))
    if args.callbacks:
        truth = capture(root / "sample.bin")
    else:
        with tempfile.TemporaryDirectory(prefix="proj62-inheritance-", dir=root) as temp:
            path = Path(temp) / "sample.bin"
            path.write_bytes(b"ABCD")
            truth = capture(path)
    args.output.write_text(json.dumps(truth, indent=2) + "\n", encoding="utf-8")
    if args.callbacks:
        with args.callbacks.open(encoding="utf-8-sig", newline="") as stream:
            report = compare(truth, list(csv.DictReader(stream, delimiter="\t")))
        args.coverage.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        print(report["result"])
        return 0 if report["result"] == "MATCHED_HANDLE_ORIGINS" else 2
    print("PASS: inherited read BC, self-open read D")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
