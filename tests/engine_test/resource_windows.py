"""Windows process-only sampling. No third-party Python packages required."""

import ctypes as C
from ctypes import wintypes as W
import os
import math
import time


class Memory(C.Structure):
    _fields_ = [("cb", W.DWORD), ("faults", W.DWORD)] + [
        (name, C.c_size_t) for name in (
            "peak_ws", "ws", "peak_paged", "paged", "peak_nonpaged",
            "nonpaged", "pagefile", "peak_pagefile", "private")]


class ValueUnion(C.Union):
    _fields_ = [("double", C.c_double), ("large", C.c_longlong)]


class Value(C.Structure):
    _fields_ = [("status", W.DWORD), ("value", ValueUnion)]


class Item(C.Structure):
    _fields_ = [("name", W.LPWSTR), ("value", Value)]


def bind(dll, name, result, *args):
    fn = getattr(dll, name)
    fn.restype, fn.argtypes = result, args
    return fn


class Sampler:
    def __init__(self, pid):
        if os.name != "nt":
            raise OSError("Resource sampling requires Windows")
        kernel = C.WinDLL("kernel32", use_last_error=True)
        psapi = C.WinDLL("psapi", use_last_error=True)
        self.close_handle = bind(kernel, "CloseHandle", W.BOOL, W.HANDLE)
        self.times = bind(kernel, "GetProcessTimes", W.BOOL, W.HANDLE,
                          *([C.POINTER(W.FILETIME)] * 4))
        self.memory = bind(psapi, "GetProcessMemoryInfo", W.BOOL, W.HANDLE,
                           C.POINTER(Memory), W.DWORD)
        self.handle = bind(kernel, "OpenProcess", W.HANDLE, W.DWORD, W.BOOL,
                           W.DWORD)(0x0400 | 0x0010, False, pid)
        if not self.handle:
            raise C.WinError(C.get_last_error())
        self.cpus = bind(kernel, "GetActiveProcessorCount", W.DWORD, W.WORD)(0xffff)
        self.previous = None
        self.pid = pid
        self.query = W.HANDLE()
        self.counter = W.HANDLE()
        self.gpu_error = None
        self.errors = set()
        try:
            pdh = C.WinDLL("pdh")
            self.open_query = bind(pdh, "PdhOpenQueryW", W.DWORD, W.LPCWSTR,
                                   C.c_size_t, C.POINTER(W.HANDLE))
            self.close_query = bind(pdh, "PdhCloseQuery", W.DWORD, W.HANDLE)
            self.add = bind(pdh, "PdhAddEnglishCounterW", W.DWORD, W.HANDLE,
                            W.LPCWSTR, C.c_size_t, C.POINTER(W.HANDLE))
            self.collect = bind(pdh, "PdhCollectQueryData", W.DWORD, W.HANDLE)
            self.array = bind(pdh, "PdhGetFormattedCounterArrayW", W.DWORD,
                              W.HANDLE, W.DWORD, C.POINTER(W.DWORD),
                              C.POINTER(W.DWORD), C.c_void_p)
            status = self.open_query(None, 0, C.byref(self.query))
            if status:
                raise OSError(f"PdhOpenQuery: 0x{status:08x}")
            status = self.add(self.query, r"\GPU Engine(*)\Utilization Percentage",
                              0, C.byref(self.counter))
            if status:
                raise OSError(f"GPU counter: 0x{status:08x}")
            status = self.collect(self.query)  # Rate counters need two collections.
            self.gpu_previous = time.perf_counter() if status == 0 else None
        except (OSError, AttributeError) as error:
            self.gpu_error = str(error)

    def gpu(self):
        if self.gpu_error:
            return None, None, None
        status = self.collect(self.query)
        now = time.perf_counter()
        previous = self.gpu_previous
        self.gpu_previous = now if status == 0 else None
        if status:
            self.errors.add(f"GPU collection: 0x{status:08x}")
            return None, None, now
        for _ in range(3):  # Instances can change between size and data calls.
            size, count = W.DWORD(), W.DWORD()
            status = self.array(self.counter, 0x200, C.byref(size), C.byref(count), None)
            if status != 0x800007d2 or not size.value:
                self.errors.add(f"GPU array sizing: 0x{status:08x}")
                return None, previous, now
            buffer = C.create_string_buffer(size.value)
            status = self.array(self.counter, 0x200, C.byref(size), C.byref(count), buffer)
            if status == 0x800007d2:
                continue
            if status:
                self.errors.add(f"GPU array: 0x{status:08x}")
                return None, previous, now
            values = C.cast(buffer, C.POINTER(Item))
            usable = [values[i].value.value.double for i in range(count.value)
                      if values[i].name.startswith(f"pid_{self.pid}_")
                      and values[i].value.status in (0, 1)
                      and 0 <= values[i].value.value.double <= 100]
            if not usable:
                self.errors.add("No valid GPU Engine instance for target PID; not treated as zero")
            return (max(usable) if usable and previous is not None else None), previous, now
        return None, previous, now

    def sample(self):
        result = {"epoch": time.time(), "time": time.perf_counter(), "cpu_pct": None,
                  "cpu_start": None, "cpu_end": None, "gpu_start": None, "gpu_end": None,
                  "working_set_mib": None, "private_mib": None, "gpu_pct": None}
        stamps = [W.FILETIME() for _ in range(4)]
        if self.times(self.handle, *(C.byref(v) for v in stamps)):
            now = time.perf_counter()
            cpu = sum((v.dwHighDateTime << 32) + v.dwLowDateTime for v in stamps[2:]) / 1e7
            if self.previous:
                prior_t, prior_cpu = self.previous
                if now > prior_t and cpu >= prior_cpu:
                    value = 100 * (cpu - prior_cpu) / (now - prior_t) / max(self.cpus, 1)
                    result["cpu_pct"] = value if math.isfinite(value) else None
                    result["cpu_start"], result["cpu_end"] = prior_t, now
            self.previous = now, cpu
        else:
            self.errors.add(f"GetProcessTimes: {C.get_last_error()}")
        mem = Memory()
        mem.cb = C.sizeof(mem)
        if self.memory(self.handle, C.byref(mem), mem.cb):
            result["time"] = time.perf_counter()
            result["working_set_mib"] = mem.ws / 1048576
            result["private_mib"] = mem.private / 1048576
        else:
            self.errors.add(f"GetProcessMemoryInfo: {C.get_last_error()}")
        result["gpu_pct"], result["gpu_start"], result["gpu_end"] = self.gpu()
        return result

    def close(self):
        if self.query:
            self.close_query(self.query)
            self.query = W.HANDLE()
        if self.handle:
            self.close_handle(self.handle)
            self.handle = None
