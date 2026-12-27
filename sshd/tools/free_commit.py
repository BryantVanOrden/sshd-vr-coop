"""Prints the free commit memory of this PC in GB (what Win32_OperatingSystem.FreeVirtualMemory says), without PowerShell / WMI."""
import ctypes
class M(ctypes.Structure):
    _fields_ = [("len", ctypes.c_ulong), ("load", ctypes.c_ulong)] + [(n, ctypes.c_ulonglong) for n in ("tp", "ap", "tpf", "apf", "tv", "av", "aev")]
m = M(); m.len = ctypes.sizeof(m)
assert ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
print(m.apf >> 30)
