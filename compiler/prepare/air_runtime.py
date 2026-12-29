"""Read a captive desktop AIR version without loading or running the library."""
from __future__ import annotations

import ctypes
import os
from pathlib import Path
import re


def runtime_version(root: Path) -> str:
    dll = root / "Adobe AIR/Versions/1.0/Adobe AIR.dll"
    if os.name != "nt" or not dll.is_file():
        return ""
    version = ctypes.WinDLL("version", winmode=0x800)  # LOAD_LIBRARY_SEARCH_SYSTEM32
    path = str(dll.resolve(strict=True))
    size = version.GetFileVersionInfoSizeW(path, None)
    if size <= 0:
        return ""
    data = ctypes.create_string_buffer(size)
    value, length = ctypes.POINTER(ctypes.c_uint32)(), ctypes.c_uint()
    if not version.GetFileVersionInfoW(path, 0, size, data) or not version.VerQueryValueW(
            data, "\\", ctypes.byref(value), ctypes.byref(length)):
        return ""
    if length.value < 16 or value[0] != 0xFEEF04BD:
        return ""
    return f"{value[2] >> 16}.{value[2] & 65535}.{value[3] >> 16}.{value[3] & 65535}"


def validate_version(version: str) -> str:
    if not isinstance(version, str) or (version and not re.fullmatch(r"[0-9]{1,5}(?:\.[0-9]{1,5}){1,3}", version)):
        raise ValueError("Invalid AIR runtime version")
    return version
