"""Check Windows error returns, binary paths and failed-write audit evidence."""
import argparse
import csv
import ctypes
from ctypes import wintypes
import json
import msvcrt
import os
from pathlib import Path
import tempfile
from windows_concurrency_truth import api

set_end_of_file = api("SetEndOfFile", wintypes.BOOL, wintypes.HANDLE)


def run(root, callbacks):
    with tempfile.TemporaryDirectory(prefix="审计 space-", dir=root) as directory:
        path = Path(directory) / "二进制 data.bin"
        original = bytes(range(256))
        path.write_bytes(original)
        identity = path.stat().st_ino
        errors = {}
        try:
            with path.open("xb"):
                raise AssertionError("duplicate creation succeeded")
        except FileExistsError as error:
            errors["duplicate"] = {"errno": error.errno, "winerror": error.winerror}
        try:
            with path.with_name("missing.bin").open("rb"):
                raise AssertionError("missing file open succeeded")
        except FileNotFoundError as error:
            errors["missing"] = {"errno": error.errno, "winerror": error.winerror}
        with path.open("r+b", buffering=0) as stream:
            stream.seek(16 * 1024 * 1024)
            try:
                stream.write(b"!")
            except OSError as error:
                errors["size_limit"] = {"errno": error.errno, "winerror": error.winerror}
            else:
                raise AssertionError("size limit was not enforced")
            stream.seek(1000)
            if stream.read(2) != b"":
                raise AssertionError("EOF read returned bytes")
            if stream.read(0) != b"":
                raise AssertionError("zero-length read returned bytes")
        if path.read_bytes() != original or path.stat().st_ino != identity:
            raise AssertionError("failed operations changed the file content or identity")
        with callbacks.open(encoding="utf-8", newline="") as stream:
            rows = list(csv.DictReader(stream, delimiter="\t"))
        target = [row for row in rows if row["file_id"] == str(identity)]
        writes = [row for row in target if row["op"] == "write"]
        failed = [row for row in target if row["op"] == "write_error"]
        eof = [row for row in target if row["op"] == "read_empty"]
        reads = [row for row in target if row["op"] == "read"]
        missing = [row for row in rows if row["op"] == "lookup_error" and row["new_path"].endswith("missing.bin")]
        if len(writes) != 1 or not failed or not eof or not missing or not reads:
            raise AssertionError("missing success, failure or EOF audit evidence")
        if any(row["sequence"] != "0" or row["after_version"] or row["before_version"] for row in failed + eof):
            raise AssertionError("failure or EOF claimed a content revision")
        if any(row["version"] != writes[0]["version"] for row in reads):
            raise AssertionError("failed write changed the content revision")
        if any(int(row["opener_pid"]) != os.getpid() for row in writes + failed + reads + eof):
            raise AssertionError("wrong opener for error experiment")
        with path.open("r+b", buffering=0) as stream:
            stream.truncate(8)
            if path.read_bytes() != original[:8]:
                raise AssertionError("truncate to a nonzero length failed")
            stream.truncate(260)
            if path.read_bytes() != original[:8] + bytes(252):
                raise AssertionError("file expansion did not zero fill")
            stream.seek(1024)
            if not set_end_of_file(msvcrt.get_osfhandle(stream.fileno())):
                raise ctypes.WinError(ctypes.get_last_error())
            if path.read_bytes() != original[:8] + bytes(1016):
                raise AssertionError("direct SetEndOfFile expansion did not zero fill")
        with callbacks.open(encoding="utf-8", newline="") as stream:
            resized = [row for row in csv.DictReader(stream, delimiter="\t")
                       if row["file_id"] == str(identity) and row["op"] in ("resize", "write")
                       and int(row["sequence"]) > int(writes[0]["sequence"])]
        # Python versions may implement extension as zero writes or SetEndOfFile.
        if len(resized) != 3 or resized[0]["op"] != "resize" or (
                resized[0]["before_version"] != writes[0]["version"] or
                resized[0]["after_version"] != resized[1]["before_version"] or
                resized[1]["after_version"] != resized[2]["before_version"] or
                resized[2]["op"] != "resize" or resized[2]["offset"] != "1024"):
            raise AssertionError("resize audit version chain is incomplete")
        return {"result": "PASS", "file_id": identity, "client_pid": os.getpid(), "errors": errors,
                "write_errors": failed, "eof": eof, "missing_lookups": missing,
                "unchanged_version": writes[0]["version"], "unchanged_bytes": len(original),
                "resize_events": resized}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("root", "callbacks", "output"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    report = run(args.root, args.callbacks)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("PASS: binary and spaced Unicode paths; failed writes preserve bytes and version; EOF and errors audited")


if __name__ == "__main__":
    main()
