# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests for the DriverStore lookup policy and Python app API."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from types import SimpleNamespace
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "winml_ep"))
import sunxi_winml as vip


class Runtime:
    OrtHardwareDeviceType = vip.ort.OrtHardwareDeviceType

    def __init__(self):
        self.available = False
        self.loads = self.unloads = 0
        self.devices = []
        self.device = SimpleNamespace(ep_name=vip.NAME, ep_vendor="ClassFun",
                                      device=SimpleNamespace(type=self.OrtHardwareDeviceType.NPU))

    def get_ep_devices(self):
        return self.devices

    def register_execution_provider_library(self, name, path):
        assert name == vip.NAME and path.endswith("sunxi_npu_ep.dll")
        self.loads += 1
        if self.available:
            self.devices = [self.device]

    def unregister_execution_provider_library(self, name):
        assert name == vip.NAME
        self.unloads += 1
        self.devices.clear()

    def SessionOptions(self):
        class Options:
            def add_session_config_entry(self, k, v):
                assert k == "session.disable_cpu_ep_fallback" and v == "1"
                self.strict = True

            def add_provider_for_devices(self, devices, options):
                assert self.strict and devices == runtime.devices and options == {}
                self.bound = True
        return Options()

    def InferenceSession(self, model, options):
        assert options.bound and model == b"example"
        class Session:
            def disable_fallback(self):
                self.disabled = True

            def get_providers(self):
                assert self.disabled
                return [vip.NAME]
        return Session()


def reject(fn):
    try:
        fn()
    except (OSError, RuntimeError):
        return
    raise AssertionError("Unexpected success")


runtime = Runtime()
with tempfile.TemporaryDirectory() as tmp:
    windows = Path(tmp)
    repo = windows / "System32" / "DriverStore" / "FileRepository"
    active = repo / "sunxi_vivante_npu.inf_arm64_12345"
    active.mkdir(parents=True)
    inf = active / "sunxi_vivante_npu.inf"
    lib = active / "sunxi_npu_ep.dll"
    inf.touch()
    wrong = windows / lib.name
    wrong.touch()
    with patch.object(vip, "_active_package", return_value=(windows, inf)):
        reject(vip.installed_library)
        lib.symlink_to(wrong)
        reject(vip.installed_library)
        lib.unlink()
        lib.touch()
        assert vip.installed_library() == lib
    for invalid in (windows / inf.name, active / "other.inf", repo / ".." / inf.name):
        with patch.object(vip, "_active_package", return_value=(windows, invalid)):
            reject(vip.installed_library)

    with patch.object(vip, "ort", runtime), patch.object(vip, "_active_package", return_value=(windows, inf)) as lookup:
        assert vip.registered_device() is None
        reject(lambda: vip.session_options(registered_only=True))
        assert not runtime.loads and not lookup.called
        reject(vip.session_options)
        assert runtime.loads == runtime.unloads == lookup.call_count == 1
        runtime.available = True
        with ThreadPoolExecutor(max_workers=16) as pool:
            results = list(pool.map(lambda _: vip.session(b"example"), range(32)))
        assert all(s.disabled for s in results)
        assert runtime.loads == lookup.call_count == 2 and runtime.unloads == 1
        assert vip.session_options(registered_only=True).bound
        runtime.devices.append(runtime.device)
        reject(vip.session_options)
        runtime.devices.pop()
        runtime.device.ep_metadata = {"sunxi.adapter_luid": "42"}
        assert vip.registered_device(luid=42) is runtime.device
        reject(lambda: vip.session_options(luid=43))
        other = SimpleNamespace(**vars(runtime.device))
        other.ep_metadata = {"sunxi.adapter_luid": "43"}
        runtime.devices.insert(0, other)
        assert vip.registered_device(luid=42) is runtime.device
        assert vip.registered_device(luid=43) is other
        reject(vip.registered_device)
        runtime.devices.pop(0)
        runtime.device.ep_vendor = "unrelated"
        reject(vip.registered_device)
        runtime.device.ep_vendor = "ClassFun"
        runtime.device.device.type = runtime.OrtHardwareDeviceType.CPU
        reject(vip.session_options)
        assert lookup.call_count == 2 and runtime.unloads == 1
print("PASS Python installed EP path, symlink, rollback, strict selection and 32 shared registrations")
