# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare an embedded VIP graph against raw NBG execution and optional independent references."""
import argparse
import ctypes as ct
import hashlib
import math
from pathlib import Path

import numpy as np
import onnxruntime as ort

import run_nbg
from run_qconv import DeviceInfo, NAME, counters
from sunxi_winml import installed_library, registered_device, session
from wrap_nbg import describe, FORMATS, wrap


class BoundGraph:
    """Bind raw contiguous bytes, including BF16 without a NumPy BF16 dependency."""

    def __init__(self, runtime_session, layout, data):
        self.session = runtime_session
        self.binding = runtime_session.io_binding()
        self.inputs, self.outputs = [], []
        if len(data) != len(layout[0]):
            raise ValueError("Supply exactly one file per input")
        for side, ports in enumerate(layout):
            for index, (name, kind, shape) in enumerate(ports):
                width = next(w for code, w in FORMATS.values() if code == kind)
                length = width * math.prod(shape)
                if not side:
                    if len(data[index]) != length:
                        raise ValueError(f"Incorrect length for {name}")
                    array = np.frombuffer(data[index], dtype=np.uint8).copy()
                    self.inputs.append(array)
                    bind = self.binding.bind_input
                else:
                    array = np.empty(length, dtype=np.uint8)
                    self.outputs.append(array)
                    bind = self.binding.bind_output
                bind(name, "cpu", 0, kind, shape, array.ctypes.data)

    def run(self):
        for y in self.outputs:
            y.fill(0xd1)
        self.session.run_with_iobinding(self.binding)
        return tuple(y.tobytes() for y in self.outputs)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("model", type=Path, help="Original approved V3 file")
    cli.add_argument("input", type=Path, nargs="+")
    cli.add_argument("--dll", type=Path, help="Explicit test EP, otherwise use the active driver")
    cli.add_argument("--reference", action="append", type=Path)
    cli.add_argument("--repeat", type=int, default=1)
    args = cli.parse_args()
    blob = args.model.read_bytes()
    layout = describe(blob)
    if args.repeat < 1 or len(args.input) != len(layout[0]):
        cli.error("Incorrect input count or repeat count")
    if args.reference and len(args.reference) != len(layout[1]):
        cli.error("Provide one reference per output")
    refs = [p.read_bytes() for p in args.reference or []]
    print("VPMN SHA-256", hashlib.sha256(blob).hexdigest())
    path = args.dll.resolve(strict=True) if args.dll else installed_library()
    dll = ct.CDLL(str(path))
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    inputs = [p.read_bytes() for p in args.input]
    src, dst = run_nbg.tensors(dll, blob)
    if any(len(v) != spec[1] for v, spec in zip(inputs, src)):
        raise ValueError("Incorrect input file length")
    if args.dll:
        if registered_device() is not None:
            raise RuntimeError("Explicit EP selection requires a fresh environment")
        ort.register_execution_provider_library(NAME, str(path))
    native = run_nbg.execute(dll, blob, inputs, dst, 1, False)
    graph = BoundGraph(session(wrap(blob)), layout, inputs)
    start = counters(dll)
    for step in range(args.repeat):
        outputs = graph.run()
        latest = counters(dll)
        if (latest.luid != start.luid or latest.faults != start.faults or
                latest.submitted < start.submitted+2 or latest.completed < start.completed+2):
            raise RuntimeError(f"Missing device work or new fault during run {step+1}")
        for i, raw in enumerate(outputs):
            run_nbg.compare(i, raw, native[i])
            if refs:
                run_nbg.compare(i, raw, refs[i])
        start = latest
    print(f"PASS {args.repeat} EPContext runs, {len(native)} native outputs, {len(refs)} independent references")


if __name__ == "__main__":
    main()
