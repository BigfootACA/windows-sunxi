# SPDX-License-Identifier: GPL-2.0-or-later
"""Inspect or execute an approved VPMN file with dense tensors in table order."""
import argparse
import ctypes as ct
import hashlib
import math
import struct
from pathlib import Path
import time


FORMATS = {0: "f", 1: "e", 2: "B", 3: "b", 4: "H", 5: "h", 7: "H", 8: "i", 9: "I",
           10: "q", 11: "Q", 12: "d", 16: "?"}


class Tensor(ct.Structure):
    _fields_ = [("rank", ct.c_uint32), ("dims", ct.c_uint32*6), ("format", ct.c_uint32),
                ("kind", ct.c_uint32), ("quant", ct.c_uint32), ("fixed", ct.c_int32),
                ("scale", ct.c_float), ("zero", ct.c_int32), ("size", ct.c_uint32),
                ("name", ct.c_char*65)]


class GraphStats(ct.Structure):
    _fields_ = [(name, ct.c_uint64) for name in ("uploads", "references", "hits", "misses", "packet_bytes")]


class Binding(ct.Structure):
    _fields_ = [("data", ct.c_void_p), ("size", ct.c_size_t)]


def tensors(dll, model):
    info = (ct.c_uint32 * 5)()
    dll.SunxiEpParseNbgHeader.argtypes = [ct.c_char_p, ct.c_size_t, ct.c_void_p]
    dll.SunxiEpParseNbgHeader.restype = ct.c_bool
    if not dll.SunxiEpParseNbgHeader(model, len(model), info):
        raise ValueError("Invalid NBG layout")
    print(f"Version {info[0]:x} target {info[1]:08x} inputs={info[2]} outputs={info[3]}")
    query = getattr(dll, "SunxiEpGetNbgTensorInfo", None)
    if query is not None:
        query.argtypes = [ct.c_char_p, ct.c_size_t, ct.c_uint32, ct.c_uint32, ct.POINTER(Tensor)]
        query.restype = ct.c_bool
    elif info[2] != 1 or info[3] != 1:
        raise ValueError("This EP has no multiple-tensor support")
    result = [[], []]
    for side, label in enumerate(("input", "output")):
        start, size = struct.unpack_from("<2I", model, 376+8*side)
        if not 1 <= info[2+side] <= 16 or size != 116*info[2+side] or start+size > len(model):
            raise ValueError("Invalid tensor table")
        for i in range(info[2+side]):
            offset = start + 116*i
            raw = struct.unpack_from("<13I", model, offset)
            if not 1 <= raw[0] <= 6 or raw[7] not in FORMATS:
                raise ValueError("Invalid rank or data format")
            shape = raw[1:1+raw[0]]
            length = math.prod(shape)*struct.calcsize("<"+FORMATS[raw[7]])
            capacity = (2 << 20, 9 << 20)[side] if len(model) > (2 << 20) else 262144
            if not 0 < length <= capacity:
                raise ValueError("Invalid tensor size")
            if query is not None:
                t = Tensor()
                if not query(model, len(model), side, i, ct.byref(t)):
                    raise ValueError("EP tensor query failed")
                if (t.rank, tuple(t.dims[:t.rank]), t.format, t.size) != (len(shape), shape, raw[7], length):
                    raise ValueError("EP and file tensor metadata disagree")
            name = model[offset+52:offset+116].split(b"\0")[0]
            print(f"{label}[{i}] {name!r} shape={shape} type={raw[7]} quant={raw[9]} bytes={length}")
            result[side].append((raw[7], length))
    return result


def values(format_id, data):
    code = FORMATS[format_id]
    for (x,) in struct.iter_unpack("<"+code, data):
        if format_id == 7:  # BF16
            x = struct.unpack("<f", struct.pack("<I", x << 16))[0]
        if isinstance(x, float) and not math.isfinite(x):
            raise ValueError("Nonfinite score")
        yield x


def compare(index, observed, reference):
    if len(observed) != len(reference):
        raise ValueError(f"Output {index} reference size mismatch")
    if observed != reference:
        at = next(i for i, pair in enumerate(zip(observed, reference)) if pair[0] != pair[1])
        raise AssertionError(f"Output {index} differs at byte {at}, got {observed[at]}, expected {reference[at]}")


def execute(d, model, inputs, layout, repeat, deny, check_reuse=False):
    stats = getattr(d, "SunxiNpuEpQueryGraphStats", None)
    if check_reuse and (stats is None or repeat < 2 or deny):
        raise ValueError("Cache verification requires an updated EP and at least two permitted runs")
    if stats is not None:
        stats.argtypes = [ct.c_void_p, ct.POINTER(GraphStats)]
        stats.restype = ct.c_int
    d.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    d.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    d.SunxiNpuEpClose.restype = None
    handle = ct.c_void_p()
    seq = ct.c_uint32()
    memory = [ct.create_string_buffer(x, len(x)) for x in inputs]
    outputs = [ct.create_string_buffer(size) for _, size in layout]
    for y in outputs:
        ct.memset(y, 0x71, len(y))

    def bind(buffers):
        return (Binding * len(buffers))(*(Binding(ct.addressof(x), len(x)) for x in buffers))

    x, y = bind(memory), bind(outputs)
    multi = getattr(d, "SunxiNpuEpRunNbgTensors", None)
    if multi is not None:
        multi.argtypes = [ct.c_void_p, ct.c_char_p, ct.c_size_t, ct.POINTER(Binding), ct.c_uint32,
                          ct.POINTER(Binding), ct.c_uint32, ct.POINTER(ct.c_uint32)]
        def run():
            return multi(handle, model, len(model), x, len(x), y, len(y), ct.byref(seq))
    else:
        if len(x) != 1 or len(y) != 1:
            raise ValueError("This EP requires one input and output")
        d.SunxiNpuEpRunNbg.argtypes = [ct.c_void_p, ct.c_char_p, ct.c_size_t, ct.c_void_p,
                                       ct.c_size_t, ct.c_void_p, ct.c_size_t, ct.POINTER(ct.c_uint32)]
        def run():
            return d.SunxiNpuEpRunNbg(handle, model, len(model), x[0].data, x[0].size,
                                       y[0].data, y[0].size, ct.byref(seq))

    if d.SunxiNpuEpOpen(ct.byref(handle)) or not handle:
        raise RuntimeError("NPU unavailable")
    try:
        start = time.perf_counter()
        first, last = None, 0
        for _ in range(repeat):
            rc = run()
            if deny:
                if (rc & 0xffffffff) != 0xc0000022 or seq.value or any(
                        v.raw != b"\x71"*len(v) for v in outputs):
                    raise RuntimeError(f"Expected denial with intact outputs, got {rc & 0xffffffff:#x}")
                print("PASS unapproved graph denied")
                return None
            if rc or not seq.value or seq.value == last:
                diag = (ct.c_uint32 * 12)()
                d.SunxiNpuEpQueryFault.argtypes = [ct.c_void_p, ct.c_void_p]
                d.SunxiNpuEpQueryFault(handle, ct.byref(diag))
                raise RuntimeError(f"Graph status {rc & 0xffffffff:#x}, diagnostics {list(diag)[6:]}")
            result = tuple(v.raw for v in outputs)
            if first is not None and first != result:
                raise RuntimeError("Nondeterministic output")
            first, last = result, seq.value
        print(f"sequence={last} runs={repeat} seconds={time.perf_counter()-start:.6f}")
        if stats is not None:
            totals = GraphStats()
            if stats(handle, ct.byref(totals)):
                raise RuntimeError("Cannot query graph transport statistics")
            actual = tuple(getattr(totals, k) for k, _ in totals._fields_)
            print("NBG transport", dict(zip((k for k, _ in totals._fields_), actual)))
            if check_reuse:
                tensors = sum(map(len, inputs)) + sum(map(len, outputs))
                expected = (1, repeat-1, repeat-1, 0, len(model)+repeat*(80+tensors))
                if actual != expected:
                    raise AssertionError(f"Expected exclusive graph reuse {expected}, observed {actual}")
        return first
    finally:
        d.SunxiNpuEpClose(handle)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("dll", type=Path)
    cli.add_argument("model", type=Path)
    cli.add_argument("input", type=Path, nargs="*", help="One raw file per input, in table order")
    cli.add_argument("--inspect", action="store_true", help="Only inspect the file, do not open the device")
    cli.add_argument("--expect-class", type=int, help="Top score index of the first output")
    cli.add_argument("--reference", action="append", type=Path, help="Independent raw output, repeat per port")
    cli.add_argument("--deny", action="store_true")
    cli.add_argument("--check-reuse", action="store_true", help="Verify one model upload on an exclusive device")
    cli.add_argument("--repeat", type=int, default=1)
    cli.add_argument("--save", action="append", type=Path, help="Repeat for each output")
    args = cli.parse_args()
    d = ct.CDLL(str(args.dll.resolve(strict=True)))
    model = args.model.read_bytes()
    print("VPMN sha256", hashlib.sha256(model).hexdigest(), flush=True)
    src, dst = tensors(d, model)
    if args.inspect:
        if args.deny or args.check_reuse or args.reference or args.save or args.expect_class is not None:
            cli.error("--inspect accepts no execution checks")
        return
    if args.repeat < 1 or len(args.input) != len(src):
        cli.error("Supply one file per model input and a positive repeat count")
    if args.deny and (args.reference or args.save or args.expect_class is not None):
        cli.error("--deny cannot produce outputs")
    if any(paths and len(paths) != len(dst) for paths in (args.reference, args.save)):
        cli.error("Supply one --reference or --save for each output")
    sources = {p.resolve() for p in [args.model, args.dll, *args.input, *(args.reference or [])]}
    targets = {p.resolve() for p in args.save or []}
    if len(targets) != len(args.save or []) or targets & sources:
        cli.error("Output files must be distinct and cannot overwrite inputs or references")
    inputs = [p.read_bytes() for p in args.input]
    if any(len(data) != spec[1] for data, spec in zip(inputs, src)):
        raise ValueError("Input tensor size mismatch")
    references = [p.read_bytes() for p in args.reference or []]
    result = execute(d, model, inputs, dst, args.repeat, args.deny, args.check_reuse)
    if result is None:
        return
    for index, (data, spec) in enumerate(zip(result, dst)):
        if references:
            compare(index, data, references[index])
        scores = tuple(values(spec[0], data))
        top = max(range(len(scores)), key=scores.__getitem__)
        print(f"output[{index}] sha256={hashlib.sha256(data).hexdigest()} top={top} values={scores[:16]}")
        if not index and args.expect_class is not None and top != args.expect_class:
            raise AssertionError("Class mismatch")
    if references:
        print(f"PASS exact reference match on {len(references)} output tensors")
    for target, data in zip(args.save or [], result):
        target.write_bytes(data)


if __name__ == "__main__":
    main()
