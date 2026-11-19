"""Capture Windows Job Object process-membership notifications."""
import ctypes as C
from ctypes import wintypes as W

kernel = C.WinDLL("kernel32", use_last_error=True)
ULONG_PTR = C.c_size_t


def api(name, result, *args):
    function = getattr(kernel, name)
    function.restype = result
    function.argtypes = args
    return function


create_job = api("CreateJobObjectW", W.HANDLE, W.LPVOID, W.LPCWSTR)
create_port = api("CreateIoCompletionPort", W.HANDLE, W.HANDLE, W.HANDLE, ULONG_PTR, W.DWORD)
set_job_info = api("SetInformationJobObject", W.BOOL, W.HANDLE, C.c_int, W.LPVOID, W.DWORD)
open_process = api("OpenProcess", W.HANDLE, W.DWORD, W.BOOL, W.DWORD)
assign = api("AssignProcessToJobObject", W.BOOL, W.HANDLE, W.HANDLE)
close = api("CloseHandle", W.BOOL, W.HANDLE)
dequeue = api("GetQueuedCompletionStatus", W.BOOL, W.HANDLE, C.POINTER(W.DWORD),
              C.POINTER(ULONG_PTR), C.POINTER(C.c_void_p), W.DWORD)


class Association(C.Structure):
    _fields_ = [("key", C.c_void_p), ("port", W.HANDLE)]


def require(value):
    if not value:
        raise C.WinError(C.get_last_error())
    return value


class ProcessJob:
    def __enter__(self):
        self.job = require(create_job(None, None))
        self.port = None
        try:
            self.port = require(create_port(W.HANDLE(-1), None, 0, 1))
            association = Association(1, self.port)
            require(set_job_info(self.job, 7, C.byref(association), C.sizeof(association)))
        except Exception:
            self.__exit__()
            raise
        return self

    def add_root(self, pid):
        process = require(open_process(0x0101, False, pid))  # SET_QUOTA | TERMINATE
        try:
            require(assign(self.job, process))
        finally:
            close(process)

    def notifications(self):
        events = []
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
        close(self.job)
        if self.port:
            close(self.port)
