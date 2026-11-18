"""Windows concurrency truth for explicit file sharing and namespace operations."""
import argparse
import ctypes as C
from ctypes import wintypes as W
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

kernel = C.WinDLL("kernel32", use_last_error=True)
INVALID_HANDLE = W.HANDLE(-1).value
READ, WRITE = 0x80000000, 0x40000000
SHARE_READ, SHARE_WRITE, SHARE_DELETE = 1, 2, 4
SHARING_VIOLATION = 32
FILE_NOT_FOUND = 2
ACCESS_DENIED = 5


def api(name, result, *args):
    function = getattr(kernel, name)
    function.restype = result
    function.argtypes = args
    return function


create_file = api("CreateFileW", W.HANDLE, W.LPCWSTR, W.DWORD, W.DWORD,
                  W.LPVOID, W.DWORD, W.DWORD, W.HANDLE)
close_handle = api("CloseHandle", W.BOOL, W.HANDLE)
set_pointer = api("SetFilePointerEx", W.BOOL, W.HANDLE, C.c_longlong,
                  C.POINTER(C.c_longlong), W.DWORD)
read_file = api("ReadFile", W.BOOL, W.HANDLE, W.LPVOID, W.DWORD,
                C.POINTER(W.DWORD), W.LPVOID)
move_file = api("MoveFileExW", W.BOOL, W.LPCWSTR, W.LPCWSTR, W.DWORD)
delete_file = api("DeleteFileW", W.BOOL, W.LPCWSTR)


def open_file(path, access, sharing):
    handle = create_file(str(path), access, sharing, None, 3, 0x80, None)
    return (None, C.get_last_error()) if handle == INVALID_HANDLE else (handle, 0)


def read_open(handle):
    if not set_pointer(handle, 0, None, 0):
        raise C.WinError(C.get_last_error())
    buffer = C.create_string_buffer(16)
    size = W.DWORD()
    if not read_file(handle, buffer, len(buffer), C.byref(size), None):
        raise C.WinError(C.get_last_error())
    return buffer.raw[:size.value].decode("ascii")


def holder(path, access, sharing):
    handle, error = open_file(path, access, sharing)
    if error:
        raise C.WinError(error)
    try:
        print(json.dumps({"pid": os.getpid(), "opened": True}), flush=True)
        for command in sys.stdin:
            if command.strip() == "read":
                print(json.dumps({"bytes": read_open(handle)}), flush=True)
            elif command.strip() == "close":
                break
    finally:
        close_handle(handle)


class HeldFile:
    def __init__(self, path, access, sharing):
        self.command = [sys.executable, __file__, "--hold", str(path), str(access), str(sharing)]

    def __enter__(self):
        self.process = subprocess.Popen(self.command, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, text=True)
        try:
            self.opened = json.loads(self.process.stdout.readline())
        except Exception:
            self.__exit__(None, None, None)
            raise
        return self

    def read(self):
        self.process.stdin.write("read\n")
        self.process.stdin.flush()
        return json.loads(self.process.stdout.readline())["bytes"]

    def __exit__(self, *_):
        try:
            self.process.communicate("close\n", timeout=10)
            if self.process.returncode:
                raise RuntimeError("holder process failed")
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.communicate()
            raise


def move(source, destination, replace=False):
    return 0 if move_file(str(source), str(destination), int(replace)) else C.get_last_error()


def delete(path):
    return 0 if delete_file(str(path)) else C.get_last_error()


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def ordered_namespace(root, first):
    source, target = root / (first + ".src"), root / (first + ".dst")
    source.write_bytes(b"ABCD")
    actions = ("rename", "delete") if first == "rename" else ("delete", "rename")
    calls = []
    for action in actions:
        output = subprocess.check_output(
            [sys.executable, __file__, "--namespace", action, str(source), str(target)],
            text=True, timeout=15,
        )
        calls.append(json.loads(output))
    require([call["error"] for call in calls] == [0, FILE_NOT_FOUND],
            "ordered namespace operations returned unexpected errors")
    require(not source.exists() and target.exists() == (first == "rename"),
            "namespace operations left inconsistent paths")
    return {"actions": calls, "source_exists": source.exists(), "target_exists": target.exists()}


def run(root):
    with tempfile.TemporaryDirectory(prefix="proj62-a6-", dir=root) as fixture:
        folder = Path(fixture)
        path, staged, old = (folder / name for name in ("file.bin", "stage.bin", "old.bin"))
        path.write_bytes(b"ABCD")
        staged.write_bytes(b"WXYZ")
        all_shares = SHARE_READ | SHARE_WRITE | SHARE_DELETE

        with HeldFile(path, WRITE, SHARE_READ) as held:
            competing, conflict = open_file(path, WRITE, all_shares)
            if competing is not None:
                close_handle(competing)
            denied_replace = move(staged, path, replace=True)
            require(conflict == SHARING_VIOLATION, "second writer should see sharing violation")
            require(denied_replace in (SHARING_VIOLATION, ACCESS_DENIED),
                    "replacement should be rejected by held handle")
            require(path.read_bytes() == b"ABCD", "rejected replacement changed target")
            holder_pid = held.opened["pid"]
        competing, retry = open_file(path, WRITE, all_shares)
        require(retry == 0, "write open should succeed once holder closes")
        close_handle(competing)

        with HeldFile(path, READ, all_shares) as held:
            direct_replace = move(staged, path, replace=True)
            if direct_replace:
                require(direct_replace in (SHARING_VIOLATION, ACCESS_DENIED),
                        "unexpected direct replacement error")
                require(move(path, old) == 0 and move(staged, path) == 0,
                        "rename-away then publish failed")
            old_value, new_value = held.read(), path.read_bytes().decode("ascii")
            require((old_value, new_value) == ("ABCD", "WXYZ"), "old and new reads diverged from truth")
            reader_pid = held.opened["pid"]

        return {"result": "PASS", "root": str(root), "controller_pid": os.getpid(),
                "writer_conflict": {"holder_pid": holder_pid, "conflict_error": conflict,
                                    "replacement_denied_error": denied_replace, "retry_error": retry},
                "replacement": {"reader_pid": reader_pid, "direct_error": direct_replace,
                                "method": "direct" if not direct_replace else "rename_away_then_publish",
                                "old_handle": old_value, "new_open": new_value},
                "rename_first": ordered_namespace(folder, "rename"),
                "delete_first": ordered_namespace(folder, "delete")}


def main():
    if len(sys.argv) == 5 and sys.argv[1] == "--hold":
        holder(Path(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]))
        return
    if len(sys.argv) == 5 and sys.argv[1] == "--namespace":
        action, source, target = sys.argv[2:]
        error = move(source, target) if action == "rename" else delete(source)
        print(json.dumps({"pid": os.getpid(), "action": action, "error": error}))
        return
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = run(args.root.resolve(strict=True))
    args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
