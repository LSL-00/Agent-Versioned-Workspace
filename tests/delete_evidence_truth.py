"""Separate the delete disposition requester from the handle opener and cleanup."""
import argparse
import csv
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from root_namespace_truth import ALL_SHARES, open_error
from windows_concurrency_truth import FILE_NOT_FOUND, api, close_handle, delete, open_file, require

DELETE_ACCESS = 0x00010000
FILE_DISPOSITION_INFO_CLASS = 4
set_file_information = api("SetFileInformationByHandle", W.BOOL, W.HANDLE, C.c_int,
                           W.LPVOID, W.DWORD)


def disposition(handle, enabled):
    flag = C.c_ubyte(enabled)
    if not set_file_information(handle, FILE_DISPOSITION_INFO_CLASS, C.byref(flag), C.sizeof(flag)):
        raise C.WinError(C.get_last_error())


def use_inherited(handle, cancel):
    cmd = [sys.executable, "-B", str(Path(__file__).resolve()), "--child", str(handle),
           "cancel" if cancel else "commit"]
    was_inheritable = os.get_handle_inheritable(handle)
    startup = subprocess.STARTUPINFO(lpAttributeList={"handle_list": [handle]})
    os.set_handle_inheritable(handle, True)
    try:
        output = subprocess.check_output(cmd, startupinfo=startup, close_fds=True,
                                         text=True, timeout=10)
    finally:
        os.set_handle_inheritable(handle, was_inheritable)
    pid = json.loads(output)["pid"]
    require(pid != os.getpid(), "the requester must run in a separate process")
    return pid


def exercise(root):
    cases = []
    for mode in ("direct", "inherited", "cancel"):
        path = root / ("disposition-" + mode + ".txt")
        with path.open("xb") as stream:
            stream.write(b"ABCD")
        file_id = path.stat().st_ino
        if mode == "direct":
            require(delete(path) == 0, "DeleteFileW failed")
            requester = os.getpid()
        else:
            handle, error = open_file(path, DELETE_ACCESS, ALL_SHARES)
            require(handle is not None, "delete-access open failed: {}".format(error))
            try:
                requester = use_inherited(handle, mode == "cancel")
            finally:
                close_handle(handle)
        observed = open_error(path)
        require(observed == (0 if mode == "cancel" else FILE_NOT_FOUND),
                "unexpected final path state after {}".format(mode))
        if mode == "cancel":
            require(path.read_bytes() == b"ABCD" and path.stat().st_ino == file_id,
                    "cancelled disposition changed the object")
        cases.append({"mode": mode, "path": path.name, "file_id": file_id,
                      "requester_pid": requester, "opener_pid": os.getpid(),
                      "final_open_error": observed})
    return cases


def match_callbacks(cases, callbacks):
    with callbacks.open(newline="", encoding="utf-8") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    for case in cases:
        events = [row for row in rows if row["file_id"] == str(case["file_id"]) and
                  row["op"] in ("delete_intent", "delete_cancel", "delete")]
        case["callbacks"] = events
        ending = "delete_cancel" if case["mode"] == "cancel" else "delete"
        require([row["op"] for row in events] == ["delete_intent", ending],
                "unexpected disposition and cleanup callbacks for {}".format(case["mode"]))
        require(all(row["evidence"] == "opening_process"
                    and int(row["opener_pid"]) == case["opener_pid"]
                    and row["old_path"].lower() == "\\" + case["path"] for row in events),
                "observed path or handle origin did not match")
        case["intent_opener_matches_requester"] = int(events[0]["opener_pid"]) == case["requester_pid"]


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--child":
        disposition(int(sys.argv[2]), True)
        if sys.argv[3] == "cancel":
            disposition(int(sys.argv[2]), False)
        print(json.dumps({"pid": os.getpid()}))
        return
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--callbacks", type=Path)
    args = parser.parse_args()
    if args.callbacks:
        cases = exercise(args.root)
        match_callbacks(cases, args.callbacks)
    else:
        with tempfile.TemporaryDirectory(prefix="proj62-disposition-", dir=args.root) as directory:
            cases = exercise(Path(directory))
    result = {"result": "PASS", "cases": cases}
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print("PASS: direct deletion, inherited-handle deletion and cancellation")


if __name__ == "__main__":
    main()
