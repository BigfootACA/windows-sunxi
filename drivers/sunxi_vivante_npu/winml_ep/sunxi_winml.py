# SPDX-License-Identifier: GPL-2.0-or-later
"""Select the installed VIP9000 in ONNX Runtime API 23+, without a DLL argument."""
import ctypes as ct
import os
from pathlib import Path
import re
import stat
import threading
import uuid

import onnxruntime as ort

NAME = "SunxiVivanteNpuExecutionProvider"
_VENDOR = "ClassFun"
_ACCELERATOR = "f01a9d53-3ff6-48d2-9f97-c8a7004be10c"
_LOCK = threading.Lock()


def _active_package():
    """Ask SetupAPI for the currently bound package, never scan oem*.inf."""
    if os.name != "nt":
        raise OSError("VIP9000 DriverStore discovery requires Windows")
    import winreg
    from ctypes import wintypes as w

    class DevInfo(ct.Structure):
        _fields_ = [("size", w.DWORD), ("class_id", ct.c_byte * 16),
                    ("devinst", w.DWORD), ("reserved", ct.c_size_t)]

    setup = ct.WinDLL("setupapi.dll", use_last_error=True, winmode=0x800)
    kernel = ct.WinDLL("kernel32.dll", use_last_error=True, winmode=0x800)
    guid = (ct.c_byte * 16).from_buffer_copy(uuid.UUID(_ACCELERATOR).bytes_le)
    device = ct.POINTER(DevInfo)
    setup.SetupDiGetClassDevsW.argtypes = [ct.c_void_p, w.LPCWSTR, w.HWND, w.DWORD]
    setup.SetupDiGetClassDevsW.restype = w.HANDLE
    setup.SetupDiEnumDeviceInfo.argtypes = [w.HANDLE, w.DWORD, device]
    setup.SetupDiGetDeviceInstanceIdW.argtypes = [w.HANDLE, device, w.LPWSTR, w.DWORD, w.LPDWORD]
    setup.SetupDiOpenDevRegKey.argtypes = [w.HANDLE, device, w.DWORD, w.DWORD, w.DWORD, w.DWORD]
    setup.SetupDiOpenDevRegKey.restype = w.HKEY
    setup.SetupDiDestroyDeviceInfoList.argtypes = [w.HANDLE]
    setup.SetupGetInfDriverStoreLocationW.argtypes = [
        w.LPCWSTR, ct.c_void_p, w.LPCWSTR, w.LPWSTR, w.DWORD, w.LPDWORD]
    kernel.GetSystemWindowsDirectoryW.argtypes = [w.LPWSTR, w.UINT]
    kernel.GetSystemWindowsDirectoryW.restype = w.UINT

    directory = ct.create_unicode_buffer(260)
    if not 0 < kernel.GetSystemWindowsDirectoryW(directory, len(directory)) < len(directory):
        raise ct.WinError(ct.get_last_error())
    windows = Path(directory.value)
    handles = setup.SetupDiGetClassDevsW(guid, None, None, 2)  # DIGCF_PRESENT
    invalid = ct.c_void_p(-1).value
    if handles in (None, invalid):
        raise ct.WinError(ct.get_last_error())
    found = []
    try:
        dev = DevInfo(size=ct.sizeof(DevInfo))
        index = 0
        while setup.SetupDiEnumDeviceInfo(handles, index, ct.byref(dev)):
            index += 1
            instance = ct.create_unicode_buffer(256)
            if not setup.SetupDiGetDeviceInstanceIdW(handles, ct.byref(dev), instance,
                                                      len(instance), None):
                raise ct.WinError(ct.get_last_error())
            if not instance.value.upper().startswith("ACPI\\RADXA920\\"):
                continue
            # DICS_FLAG_GLOBAL, DIREG_DRV
            key = setup.SetupDiOpenDevRegKey(handles, ct.byref(dev), 1, 0, 2, winreg.KEY_QUERY_VALUE)
            if key in (None, invalid):
                raise ct.WinError(ct.get_last_error())
            try:
                inf, kind = winreg.QueryValueEx(key, "InfPath")
            finally:
                winreg.CloseKey(key)
            if kind != winreg.REG_SZ or not re.fullmatch(r"oem[0-9]+\.inf|sunxi_vivante_npu\.inf",
                                                         inf, flags=re.ASCII | re.IGNORECASE):
                raise ValueError("Unexpected installed INF name")
            location = ct.create_unicode_buffer(260)
            if not setup.SetupGetInfDriverStoreLocationW(str(windows / "INF" / inf), None, None,
                                                         location, len(location), None):
                raise ct.WinError(ct.get_last_error())
            found.append(Path(location.value))
        if ct.get_last_error() != 259:  # ERROR_NO_MORE_ITEMS
            raise ct.WinError(ct.get_last_error())
    finally:
        setup.SetupDiDestroyDeviceInfoList(handles)
    if len(found) != 1:
        raise OSError(f"Expected one present RADXA920, found {len(found)}")
    return windows, found[0]


def installed_library():
    """Return the EP next to the active INF, without a working-directory fallback."""
    windows, inf = _active_package()
    repository = windows / "System32" / "DriverStore" / "FileRepository"
    if not inf.is_absolute() or inf.parent.parent != repository or inf.name.lower() != "sunxi_vivante_npu.inf":
        raise OSError("Unexpected active driver package")
    library = inf.with_name("sunxi_npu_ep.dll")
    for path in (inf.parent, inf, library):
        info = path.lstat()
        if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
            raise OSError(f"Unexpected reparse point in {path}")
    if not library.is_file() or not inf.is_file():
        raise OSError("Incomplete VIP9000 driver package")
    return library


def _registered(runtime, luid=None):
    if luid is not None and (type(luid) is not int or not 0 <= luid < 1 << 64):
        raise ValueError("Expected an unsigned 64-bit adapter LUID")
    devices = [d for d in runtime.get_ep_devices() if d.ep_name == NAME]
    if not devices:
        return None
    if any(d.ep_vendor != _VENDOR or d.device.type != runtime.OrtHardwareDeviceType.NPU
           for d in devices):
        raise RuntimeError("Incompatible VIP9000 provider")
    if luid is not None:
        devices = [d for d in devices if d.ep_metadata.get("sunxi.adapter_luid") == str(luid)]
        if not devices:
            raise RuntimeError("Requested VIP9000 LUID not found")
    if len(devices) != 1:
        raise RuntimeError("Ambiguous VIP9000 adapter")
    return devices[0]


def registered_device(*, luid=None):
    """Only inspect the current environment. This never loads a driver DLL."""
    with _LOCK:
        return _registered(ort, luid)


def _ensure(runtime, resolve, luid=None):
    with _LOCK:
        device = _registered(runtime, luid)
        if device is not None:
            return device
        if resolve is None:
            raise RuntimeError("VIP9000 is not registered in this runtime")
        runtime.register_execution_provider_library(NAME, str(resolve()))
        try:
            device = _registered(runtime, luid)
            if device is None:
                raise RuntimeError("VIP9000 absent after provider registration")
            return device
        except Exception:
            runtime.unregister_execution_provider_library(NAME)
            raise


def session_options(*, registered_only=False, luid=None):
    """Return fresh options bound to just the VIP9000. Keep the library registered."""
    device = _ensure(ort, None if registered_only else installed_library, luid)
    options = ort.SessionOptions()
    options.add_session_config_entry("session.disable_cpu_ep_fallback", "1")
    options.add_provider_for_devices([device], {})
    return options


def session(model, *, registered_only=False, luid=None):
    """Create a strict VIP9000 session using the installed provider."""
    options = session_options(registered_only=registered_only, luid=luid)
    result = ort.InferenceSession(model, options)
    result.disable_fallback()
    if NAME not in result.get_providers():
        raise RuntimeError("VIP9000 was not selected")
    return result
