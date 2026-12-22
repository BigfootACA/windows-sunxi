# SPDX-License-Identifier: GPL-2.0-or-later
"""Run with ARM64 Python, numpy and ONNX Runtime API 23 on the target."""
import argparse
import base64
import ctypes as ct
from pathlib import Path

import numpy as np
import onnxruntime as ort

NAME = "SunxiVivanteNpuExecutionProvider"
# ONNX IR 9, opset 13, valid 3x3 center-tap QLinearConv with uint8 zero points.
MODEL = base64.b64decode(
    "CAk6tAIKeAoBeAoCeHMKAnh6CgF3CgJ3cwoCd3oKAnlzCgJ5egoEYmlhcxIBeRoGcWNvbnYzIgtR"
    "TGluZWFyQ29udioQCgdzdHJpZGVzoAEHQAFAASoRCgRwYWRzoAEHQABAAEAAQAAqFQoMa2VybmVs"
    "X3NoYXBloAEHQANAAxIHVjgzVGVzdCoMEAFCAnhzSgQAAIA/KgwQAUICd3NKBAAAgD8qDBABQgJ5"
    "c0oEAACAPyoJEAJCAnh6SgGAKgkQAkICd3pKAYAqCRACQgJ5ekoBgCoYCAEIAQgDCAMQAkIBd0oJ"
    "gICAgIGAgICAKhAIARAGQgRiaWFzSgQAAAAAWhsKAXgSFgoUCAISEAoCCAEKAggBCgIICAoCCAhi"
    "GwoBeRIWChQIAhIQCgIIAQoCCAEKAggGCgIIBkICEA0="
)


class DeviceInfo(ct.Structure):
    _fields_ = [
        ("luid", ct.c_uint64), ("chip", ct.c_uint32), ("rev", ct.c_uint32),
        ("product", ct.c_uint32), ("cid", ct.c_uint32), ("caps", ct.c_uint32),
        ("idle", ct.c_uint32), ("submitted", ct.c_uint64),
        ("completed", ct.c_uint64), ("faults", ct.c_uint64),
    ]


def counters(dll):
    device = ct.c_void_p()
    if dll.SunxiNpuEpOpen(ct.byref(device)) or not device:
        raise RuntimeError("Unable to open the RADXA920 compute adapter")
    info = DeviceInfo()
    try:
        if dll.SunxiNpuEpQueryDeviceInfo(device, ct.byref(info)):
            raise RuntimeError("Cannot read VIP9000 hardware counters")
        if (info.chip, info.rev, info.cid) != (0x9000, 0x9202, 0x1000003B):
            raise RuntimeError("Unexpected hardware revision")
        return info
    finally:
        dll.SunxiNpuEpClose(device)


def run(dll, registered_only=False):
    from sunxi_winml import session_options
    opts = session_options(registered_only=registered_only)
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    session = ort.InferenceSession(MODEL, opts)
    session.disable_fallback()
    if NAME not in session.get_providers():
        raise RuntimeError(f"EP registration failed: {session.get_providers()}")
    before = counters(dll)
    for offset in (0, 9, 48):
        x = np.arange(64, dtype=np.uint8).reshape(1, 1, 8, 8) + offset
        y = session.run(None, {"x": x})[0]
        np.testing.assert_array_equal(y, x[:, :, 1:-1, 1:-1])
        after = counters(dll)
        if (before.luid != after.luid or after.faults != before.faults
                or after.completed < before.completed + 2
                or after.submitted < before.submitted + 2):
            raise RuntimeError("Adapter changed, faulted or did not execute both passes")
        print(f"LUID {after.luid:016x} completed {after.completed} faults {after.faults}")
        before = after
    print("VIP9000 QLinearConv: 108/108 outputs matched, CPU EP fallback disabled")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path, nargs="?", help="Explicit test DLL, otherwise use the installed package")
    parser.add_argument("--registered-only", action="store_true", help="Require registration before loading the app helper")
    args = parser.parse_args()
    from sunxi_winml import installed_library, registered_device
    if args.registered_only and args.dll:
        parser.error("--registered-only cannot load an explicit test EP")
    present = registered_device() is not None
    print("VIP9000 present before application registration", present)
    if args.registered_only and not present:
        raise RuntimeError("VIP9000 is absent from the initial ONNX Runtime device list")
    path = str(args.dll.resolve(strict=True) if args.dll else installed_library())
    print("VIP9000 library", path)
    dll = ct.CDLL(path)
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    if args.dll:
        if present:
            raise RuntimeError("Use an empty runtime for an explicit EP test")
        ort.register_execution_provider_library(NAME, path)
        try:
            run(dll, True)
        finally:
            ort.unregister_execution_provider_library(NAME)
    else:
        run(dll, args.registered_only)


if __name__ == "__main__":
    main()
