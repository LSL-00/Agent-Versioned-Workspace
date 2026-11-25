"""Small Windows process-identity and Job Object wrapper used by C's launcher."""

from __future__ import annotations

import ctypes as C
from ctypes import wintypes as W
from pathlib import Path


kernel = C.WinDLL("kernel32", use_last_error=True)
ULONG_PTR = C.c_size_t


def _api(name, result, *args):
    function = getattr(kernel, name)
    function.restype = result
    function.argtypes = args
    return function


create_job = _api("CreateJobObjectW", W.HANDLE, W.LPVOID, W.LPCWSTR)
create_port = _api("CreateIoCompletionPort", W.HANDLE, W.HANDLE, W.HANDLE, ULONG_PTR, W.DWORD)
set_job_info = _api("SetInformationJobObject", W.BOOL, W.HANDLE, C.c_int, W.LPVOID, W.DWORD)
open_process = _api("OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
assign_process = _api("AssignProcessToJobObject", W.BOOL, W.HANDLE, W.HANDLE)
close_handle = _api("CloseHandle", W.BOOL, W.HANDLE)
dequeue = _api(
    "GetQueuedCompletionStatus",
    W.BOOL,
    W.HANDLE,
    C.POINTER(W.DWORD),
    C.POINTER(ULONG_PTR),
    C.POINTER(C.c_void_p),
    W.DWORD,
)
get_process_times = _api(
    "GetProcessTimes",
    W.BOOL,
    W.HANDLE,
    C.POINTER(W.FILETIME),
    C.POINTER(W.FILETIME),
    C.POINTER(W.FILETIME),
    C.POINTER(W.FILETIME),
)
query_image = _api(
    "QueryFullProcessImageNameW", W.BOOL, W.HANDLE, W.DWORD, W.LPWSTR, C.POINTER(W.DWORD)
)
create_snapshot = _api("CreateToolhelp32Snapshot", W.HANDLE, W.DWORD, W.DWORD)
thread_first = _api("Thread32First", W.BOOL, W.HANDLE, W.LPVOID)
thread_next = _api("Thread32Next", W.BOOL, W.HANDLE, W.LPVOID)
open_thread = _api("OpenThread", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
resume_thread = _api("ResumeThread", W.DWORD, W.HANDLE)


class _Association(C.Structure):
    _fields_ = [("key", C.c_void_p), ("port", W.HANDLE)]


class _ThreadEntry(C.Structure):
    _fields_ = [
        ("dwSize", W.DWORD),
        ("cntUsage", W.DWORD),
        ("th32ThreadID", W.DWORD),
        ("th32OwnerProcessID", W.DWORD),
        ("tpBasePri", W.LONG),
        ("tpDeltaPri", W.LONG),
        ("dwFlags", W.DWORD),
    ]


def _require(value):
    if not value:
        raise C.WinError(C.get_last_error())
    return value


def process_identity(pid: int) -> dict[str, object]:
    """Return fields that distinguish a Windows process instance from PID reuse."""
    process = _require(open_process(0x1000, False, pid))  # QUERY_LIMITED_INFORMATION
    try:
        created, exited, kernel_time, user_time = (W.FILETIME() for _ in range(4))
        _require(
            get_process_times(
                process,
                C.byref(created),
                C.byref(exited),
                C.byref(kernel_time),
                C.byref(user_time),
            )
        )
        size = W.DWORD(32768)
        buffer = C.create_unicode_buffer(size.value)
        executable = None
        if query_image(process, 0, buffer, C.byref(size)):
            executable = str(Path(buffer.value))
        filetime = (created.dwHighDateTime << 32) | created.dwLowDateTime
        return {"pid": pid, "created_filetime": str(filetime), "executable": executable}
    finally:
        close_handle(process)


def resume_suspended_process(pid: int) -> list[int]:
    """Resume every thread in a process created with CREATE_SUSPENDED."""
    snapshot = create_snapshot(0x00000004, 0)  # TH32CS_SNAPTHREAD
    if snapshot == W.HANDLE(-1).value:
        raise C.WinError(C.get_last_error())
    resumed: list[int] = []
    try:
        entry = _ThreadEntry()
        entry.dwSize = C.sizeof(entry)
        more = thread_first(snapshot, C.byref(entry))
        while more:
            if entry.th32OwnerProcessID == pid:
                thread = _require(open_thread(0x0002, False, entry.th32ThreadID))
                try:
                    previous = resume_thread(thread)
                    if previous == 0xFFFFFFFF:
                        raise C.WinError(C.get_last_error())
                    resumed.append(int(entry.th32ThreadID))
                finally:
                    close_handle(thread)
            entry.dwSize = C.sizeof(entry)
            more = thread_next(snapshot, C.byref(entry))
    finally:
        close_handle(snapshot)
    if not resumed:
        raise RuntimeError(f"no suspended thread found for process {pid}")
    return resumed


class ProcessJob:
    """Track the root process and descendants without relying on parent PID snapshots."""

    def __enter__(self):
        self.job = _require(create_job(None, None))
        self.port = None
        try:
            self.port = _require(create_port(W.HANDLE(-1), None, 0, 1))
            association = _Association(1, self.port)
            _require(set_job_info(self.job, 7, C.byref(association), C.sizeof(association)))
        except Exception:
            self.__exit__()
            raise
        return self

    def add_root(self, pid: int) -> None:
        process = _require(open_process(0x0101, False, pid))  # SET_QUOTA | TERMINATE
        try:
            _require(assign_process(self.job, process))
        finally:
            close_handle(process)

    def notifications(self) -> list[dict[str, object]]:
        events: list[dict[str, object]] = []
        while True:
            message, key, value = W.DWORD(), ULONG_PTR(), C.c_void_p()
            if not dequeue(self.port, C.byref(message), C.byref(key), C.byref(value), 250):
                error = C.get_last_error()
                if error == 258:  # WAIT_TIMEOUT
                    return events
                raise C.WinError(error)
            if message.value in (6, 7, 8) and value.value is not None:
                names = {6: "new_process", 7: "exit_process", 8: "abnormal_exit"}
                events.append({"kind": names[message.value], "pid": value.value})

    def __exit__(self, *_):
        if getattr(self, "job", None):
            close_handle(self.job)
        if getattr(self, "port", None):
            close_handle(self.port)
