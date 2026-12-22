# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the Python bindings against the C parser and a CPU-only call stub."""
import contextlib
import ctypes as ct
import io
from pathlib import Path
import struct
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "winml_ep"))
import run_nbg as nb


def header(ports):
    # Header and tensor tables only. No NPU instructions or executable model.
    model = bytearray(592)
    struct.pack_into("<III", model, 0, 0x4E4D5056, 0x1001E, 0x1000003B)
    struct.pack_into("<4I", model, 76, 1, 2, ports, ports)
    for table, size in enumerate((ports*116, ports*116, 76, 64)):
        at = len(model)
        struct.pack_into("<II", model, 376+table*8, at, size)
        model.extend(bytes(size))
        if table < 2:
            for i in range(ports):
                offset = at+i*116
                struct.pack_into("<II", model, offset, 1, 4+i)
                struct.pack_into("<I", model, offset+28, 2 if i == 0 else 1)
    return bytes(model)


class Call:
    def __init__(self, fn):
        self.fn = fn

    def __call__(self, *args):
        return self.fn(*args)


lib = Path(sys.argv[1]).resolve()
dll = ct.CDLL(str(lib))
events = []
deny = False


def open_device(h):
    events.append("open")
    ct.cast(h, ct.POINTER(ct.c_void_p))[0] = 42
    return 0


def copy_tensors(h, model, length, x, nx, y, ny, seq):
    events.append("run")
    assert h.value == 42 and nx == ny == 2 and length == len(model)
    if deny:
        return 0xc0000022
    for i, size in enumerate((4, 10)):
        assert x[i].size == y[i].size == size
        ct.memmove(y[i].data, x[i].data, size)
    ct.cast(seq, ct.POINTER(ct.c_uint32))[0] = len(events)
    return 0


def copy_old(h, model, length, x, nx, y, ny, seq):
    assert h.value == 42 and nx == ny == 4 and len(model) == length
    ct.memmove(y, x, nx)
    ct.cast(seq, ct.POINTER(ct.c_uint32))[0] = 1
    events.append("old")
    return 0


def invoke(*args):
    with patch.object(nb.ct, "CDLL", return_value=dll), patch.object(
            sys, "argv", ["run_nbg.py", str(lib), "model.nb", *args]), contextlib.redirect_stdout(io.StringIO()) as out:
        nb.main()
        return out.getvalue()


dll.SunxiNpuEpOpen = Call(open_device)
dll.SunxiNpuEpClose = Call(lambda h: events.append("close"))
dll.SunxiNpuEpRunNbgTensors = Call(copy_tensors)
with tempfile.TemporaryDirectory() as td:
    import os
    current = Path.cwd()
    os.chdir(td)
    try:
        Path("model.nb").write_bytes(header(2))
        Path("a").write_bytes(bytes([1, 4, 9, 2]))
        Path("b").write_bytes(struct.pack("<5e", -1, 0.25, 0, 1, -3))
        assert "outputs=2" in invoke("--inspect") and not events
        def read_stats(handle, out):
            stats = ct.cast(out, ct.POINTER(nb.GraphStats)).contents
            stats.uploads, stats.references, stats.hits, stats.misses = 1,2,2,0
            stats.packet_bytes = len(header(2)) + 3*(80+14+14)
            return 0
        dll.SunxiNpuEpQueryGraphStats = Call(read_stats)
        report = invoke("a", "b", "--reference", "a", "--reference", "b", "--save", "o1",
                        "--save", "o2", "--repeat", "3", "--expect-class", "2", "--check-reuse")
        assert "PASS exact reference match" in report and events == ["open", "run", "run", "run", "close"]
        for original, saved in (("a", "o1"), ("b", "o2")):
            assert Path(original).read_bytes() == Path(saved).read_bytes()
        Path("bad").write_bytes(Path("b").read_bytes()[:-1] + b"\0")
        try:
            invoke("a", "b", "--reference", "a", "--reference", "bad", "--save", "c", "--save", "d")
        except AssertionError as error:
            assert "Output 1 differs at byte 9" in str(error)
        else:
            raise AssertionError("Incorrect reference accepted")
        assert not Path("c").exists() and not Path("d").exists()
        deny = True
        assert "unapproved graph denied" in invoke("a", "b", "--deny")
        Path("model.nb").write_bytes(header(1))
        dll.SunxiNpuEpQueryGraphStats = None
        dll.SunxiNpuEpRunNbgTensors = None
        dll.SunxiEpGetNbgTensorInfo = None
        dll.SunxiNpuEpRunNbg = Call(copy_old)
        assert "top=2" in invoke("a", "--expect-class", "2")
        assert events[-2:] == ["old", "close"]
    finally:
        os.chdir(current)
assert list(nb.values(7, b"\x80\x3f")) == [1.0]
print("PASS NBG Python bindings, inspect without open, exact references, denial and old ABI")

# Exercise the Windows two-handle checker against a shim. This verifies
# the ctypes argument sizes and the failure checks, not device performance.
from run_nbg_switch import switch
from run_qconv import DeviceInfo

handles = {}
next_handle = 0
completed = 0
evicted = False


def attach(h):
    global next_handle
    next_handle += 1
    handles[next_handle] = [None,0]
    ct.cast(h, ct.POINTER(ct.c_void_p))[0] = next_handle
    return 0


def info(h, out):
    assert h.value in handles
    value = ct.cast(out, ct.POINTER(DeviceInfo)).contents
    value.chip, value.rev, value.cid = 0x9000, 0x9202, 0x1000003b
    value.luid, value.caps = 1337, 1 << 14
    value.submitted = value.completed = completed
    return 0


def infer(h, binary, length, data, size, dst, capacity, seq):
    global completed
    entry = handles[h.value]
    assert length == len(binary) and size == capacity == len(data) == 4
    if entry[0] is None:
        entry[0] = binary
    assert entry[0] == binary
    entry[1] += 1
    result = bytes(v ^ binary[12] for v in data)
    ct.memmove(dst,result,capacity)
    completed += 2
    ct.cast(seq,ct.POINTER(ct.c_uint32))[0] = completed//2
    return 0


def stats(h, out):
    model,count = handles[h.value]
    result = ct.cast(out,ct.POINTER(nb.GraphStats)).contents
    result.uploads = 1
    result.hits = result.references = count-1
    result.misses = int(evicted)
    result.packet_bytes = len(model)+count*(80+4+4)
    return 0


dll.SunxiNpuEpOpen = Call(attach)
dll.SunxiNpuEpClose = Call(lambda h: handles.pop(h.value))
dll.SunxiNpuEpQueryDeviceInfo = Call(info)
dll.SunxiNpuEpRunNbg = Call(infer)
dll.SunxiNpuEpQueryGraphStats = Call(stats)
first, second = header(1), bytearray(header(1))
second[12] = 0x7f
cases = [(first,b"abcd"),(bytes(second),b"abcd")]
answers = [b"abcd",bytes(v ^ 0x7f for v in b"abcd")]
with contextlib.redirect_stdout(io.StringIO()):
    switch(dll,cases,4,answers)
    assert not handles and completed == 16
    evicted = True
    try:
        switch(dll,cases,4,answers)
    except RuntimeError as error:
        assert "transfer counts" in str(error)
    else:
        raise AssertionError("Eviction was not detected")
    assert not handles
print("PASS two-handle NBG probe bindings, independent outputs, cache misses and cleanup")
