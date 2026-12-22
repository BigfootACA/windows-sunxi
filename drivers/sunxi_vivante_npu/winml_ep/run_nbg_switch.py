# SPDX-License-Identifier: GPL-2.0-or-later
"""Alternate two approved single-input graphs on independent KMT handles."""
import argparse
import ctypes as ct
import hashlib
from pathlib import Path
import time

from run_nbg import GraphStats, compare, tensors
from run_qconv import DeviceInfo, counters


class ClockTrace(ct.Structure):
    _fields_ = [('header', ct.c_uint32*6), ('hz',ct.c_uint32), ('scale',ct.c_uint32),
                ('flags',ct.c_uint32), ('reserved',ct.c_uint32),
                ('idle',ct.c_uint64), ('restores',ct.c_uint64), ('errors',ct.c_uint64),
                ('idle_scale',ct.c_uint32), ('restore_scale',ct.c_uint32),
                ('last_idle',ct.c_uint64), ('suspends',ct.c_uint64), ('resumes',ct.c_uint64)]


def clock_snapshot(dll,handle):
    trace = ClockTrace()
    dll.SunxiNpuEpQueryClockTrace.argtypes = [ct.c_void_p,ct.POINTER(ClockTrace)]
    if dll.SunxiNpuEpQueryClockTrace(handle,ct.byref(trace)):
        raise RuntimeError('Need clock transition statistics')
    return trace


def switch(dll, models, repeat, expected=(), idle_seconds=0, between=None):
    if len(models) != 2 or models[0][0] == models[1][0] or repeat < 2:
        raise ValueError("Two distinct models and at least two rounds are required")
    if expected and len(expected) != 2:
        raise ValueError("Supply two independent output files")
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    dll.SunxiNpuEpRunNbg.argtypes = [ct.c_void_p, ct.c_char_p, ct.c_size_t, ct.c_char_p, ct.c_size_t,
                                      ct.c_void_p, ct.c_size_t, ct.POINTER(ct.c_uint32)]
    dll.SunxiNpuEpQueryGraphStats.argtypes = [ct.c_void_p,ct.POINTER(GraphStats)]
    outputs, handles, previous = [], [], [None,None]
    for i,(model,data) in enumerate(models):
        print(f"graph {i} sha256={hashlib.sha256(model).hexdigest()} input={hashlib.sha256(data).hexdigest()}")
        src, dst = tensors(dll,model)
        if len(src) != 1 or len(dst) != 1 or src[0][1] != len(data):
            raise ValueError("Expected one input and one output with the declared sizes")
        outputs.append(ct.create_string_buffer(dst[0][1]))
        if expected and len(expected[i]) != dst[0][1]:
            raise ValueError("Invalid reference length")
    start = counters(dll)
    if not start.caps & (1 << 14):
        raise RuntimeError("The selected driver has no graph reuse capability")
    try:
        for _ in range(2):
            handle = ct.c_void_p()
            if dll.SunxiNpuEpOpen(ct.byref(handle)) or not handle:
                raise RuntimeError("Cannot open NPU")
            handles.append(handle)
        last = 0
        seq = ct.c_uint32()
        if idle_seconds:
            before = clock_snapshot(dll,handles[0])
        begin = time.perf_counter()
        for iteration in range(repeat):
            if iteration and idle_seconds:
                time.sleep(idle_seconds)
            for i,(model,data) in enumerate(models):
                buf = outputs[i]
                ct.memset(buf,0x5a if iteration&1 else 0xa5,len(buf))
                rc = dll.SunxiNpuEpRunNbg(handles[i],model,len(model),data,len(data),buf,len(buf),ct.byref(seq))
                if rc or not seq.value or seq.value == last:
                    raise RuntimeError(f"Run {iteration} graph {i} rc={rc&0xffffffff:#x} seq={seq.value}")
                last = seq.value
                if expected:
                    compare(i,buf.raw,expected[i])
                if previous[i] is not None:
                    compare(i,buf.raw,previous[i])
                previous[i] = buf.raw
                if between:
                    between(iteration,i)
        elapsed = time.perf_counter()-begin
        if idle_seconds:
            after = clock_snapshot(dll,handles[0])
            dx, d0 = after.suspends-before.suspends, after.resumes-before.resumes
            print(f"Runtime power transitions Dx={dx} D0={d0} errors={after.errors-before.errors}")
            if min(dx,d0) < repeat-1 or before.errors != after.errors:
                raise RuntimeError("Missing clean device power transitions between runs")
        for i,h in enumerate(handles):
            info = GraphStats()
            if dll.SunxiNpuEpQueryGraphStats(h,ct.byref(info)):
                raise RuntimeError("Missing graph transfer statistics")
            model,data = models[i]
            actual = (info.uploads,info.references,info.hits,info.misses,info.packet_bytes)
            want = (1,repeat-1,repeat-1,0,len(model)+repeat*(80+len(data)+len(outputs[i])))
            print(f"graph {i} uploads={info.uploads} hits={info.hits} misses={info.misses} packet_bytes={info.packet_bytes}")
            if actual != want:
                raise RuntimeError(f"Graph {i} transfer counts {actual}, expected {want}")
    finally:
        for h in handles:
            dll.SunxiNpuEpClose(h)
    end = counters(dll)
    if (start.luid != end.luid or end.faults != start.faults or
            end.completed-start.completed < 4*repeat or end.submitted-start.submitted < 4*repeat):
        raise RuntimeError("Device counters failed the two-graph check")
    print(f"PASS {repeat*2} alternating runs in {elapsed:.6f}s, {len(expected)} independent references")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("dll",type=Path)
    cli.add_argument("--case",type=Path,nargs=2,action="append",required=True,metavar=("NBG","INPUT"))
    cli.add_argument("--reference",type=Path,action="append")
    cli.add_argument("--repeat",type=int,default=100)
    cli.add_argument("--idle-seconds",type=float,default=0,help="Require one clean runtime Dx/D0 per gap")
    args = cli.parse_args()
    if not 0 <= args.idle_seconds <= 60:
        cli.error("Idle interval must be within 0..60 seconds")
    models = [(model.read_bytes(),data.read_bytes()) for model,data in args.case]
    refs = [ref.read_bytes() for ref in args.reference or []]
    switch(ct.CDLL(str(args.dll.resolve(strict=True))),models,args.repeat,refs,args.idle_seconds)


if __name__ == "__main__":
    main()
