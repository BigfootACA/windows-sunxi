# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the SDK's V3 YOLOv5 detector on a 640x640 RGB CHW byte tensor."""
import argparse
import ctypes as ct
import hashlib
import time
from pathlib import Path

import numpy as np
import onnxruntime as ort

from run_epcontext import BoundGraph
from run_nbg import execute, tensors
from run_qconv import NAME, DeviceInfo, counters
from run_nbg_switch import clock_snapshot
from sunxi_winml import session
from wrap_nbg import describe, wrap


class Memory(ct.Structure):
    _fields_ = [(k,ct.c_uint64) for k in ('uploads','model_failures','dma_failures','snapshot_failures')]
    _fields_ += [(k,ct.c_uint32) for k in ('failed_bytes','block_bytes','blocks','tables','fallbacks','reserved')]


def memory_snapshot(dll,h):
    value = Memory()
    dll.SunxiNpuEpQueryMemory.argtypes = [ct.c_void_p,ct.POINTER(Memory)]
    if dll.SunxiNpuEpQueryMemory(h,ct.byref(value)) or value.reserved:
        raise RuntimeError("Cannot read extended graph allocation counters")
    return value


def sigmoid(x):
    return 1.0/(1.0+np.exp(-np.clip(x,-64,64)))


def overlap(a,b):
    area = lambda v: max(0,v[2]-v[0])*max(0,v[3]-v[1])
    common = area((max(a[0],b[0]),max(a[1],b[1]),min(a[2],b[2]),min(a[3],b[3])))
    return common/max(1.e-20,area(a)+area(b)-common)


def detect(output):
    anchors = [[(10,13),(16,30),(33,23)],[(30,61),(62,45),(59,119)],
               [(116,90),(156,198),(373,326)]]
    proposals = []
    for raw,step,sizes in zip(output,[8,16,32],anchors,strict=True):
        side = 640//step
        data = np.frombuffer(raw,dtype='<f4').reshape(3,side,side,85)
        if not np.isfinite(data).all():
            raise ValueError("Nonfinite output")
        scores = sigmoid(data[...,4])*sigmoid(data[...,5:].max(axis=-1))
        print(f"{side}x{side} sha256={hashlib.sha256(raw).hexdigest()} max={scores.max():.5f}")
        for a,y,x in zip(*np.where(scores>=.4)):
            row = data[a,y,x]
            cx,cy = (2*sigmoid(row[:2])-.5+np.array([x,y],dtype=np.float32))*step
            w,h = (2*sigmoid(row[2:4]))**2*np.array(sizes[a],dtype=np.float32)
            box = (cx-w/2,cy-h/2,cx+w/2,cy+h/2)
            proposals.append((float(scores[a,y,x]),int(row[5:].argmax()),box))
    selected = []
    for score,label,box in sorted(proposals,reverse=True):
        if all(overlap(other,box)<=.45 for _,_,other in selected):
            selected.append((score,label,box))
    # Match the SDK's post-NMS clipping and %.0f display convention.
    result = []
    for score,label,box in selected:
        clipped = tuple(float(np.clip(v,0,639)) for v in box)
        result.append((score,label,clipped))
        print(f"Class {label} confidence={score:.4f} box={tuple(round(v) for v in clipped)}")
    return result


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll',type=Path)
    cli.add_argument('model',type=Path)
    cli.add_argument('input',type=Path)
    cli.add_argument('--repeat',type=int,default=2)
    cli.add_argument('--sdk-sample',action='store_true')
    cli.add_argument('--check-resume',action='store_true',
                     help='Wait for a real device Dx/D0 between calls on the same session')
    cli.add_argument('--require-resident',action='store_true',
                     help='Check a clean device transition without a second model upload')
    args = cli.parse_args()
    if args.require_resident:
        args.check_resume = True
    blob = args.model.read_bytes()
    img = args.input.read_bytes()
    if len(img)!=640*640*3 or args.repeat<2:
        cli.error("Expected a 640x640 RGB CHW sample and at least two runs")
    print('model',hashlib.sha256(blob).hexdigest(),'input',hashlib.sha256(img).hexdigest())
    dll = ct.CDLL(str(args.dll.resolve(strict=True)))
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p,ct.POINTER(DeviceInfo)]
    src,dst = tensors(dll,blob)
    if len(src)!=1 or len(dst)!=3:
        raise ValueError("Unexpected port table")
    before = counters(dll)
    native = execute(dll,blob,[img],dst,args.repeat,False,True)
    last = counters(dll)
    if (last.luid != before.luid or last.faults != before.faults or
            last.completed-before.completed < 2*args.repeat or
            last.submitted-before.submitted != last.completed-before.completed):
        raise RuntimeError("Native counters disagree")
    found = detect(native)
    ort.register_execution_provider_library(NAME,str(args.dll.resolve()))
    bound = BoundGraph(session(wrap(blob)),describe(blob),[img])
    for _ in range(args.repeat):
        result = bound.run()
        if result!=native:
            raise AssertionError("EPContext and native outputs differ")
        end = counters(dll)
        if (end.luid!=before.luid or end.faults!=before.faults or
                end.completed-last.completed < 2 or
                end.submitted-last.submitted != end.completed-last.completed):
            raise RuntimeError("EPContext counters disagree")
        last = end
    print(f"PASS {args.repeat} native and {args.repeat} EPContext runs, {sum(map(len,native))} bytes agreed,"
          f" completions={last.completed-before.completed} new faults=0")
    if args.check_resume:
        handle = ct.c_void_p()
        if dll.SunxiNpuEpOpen(ct.byref(handle)) or not handle:
            raise RuntimeError('Cannot open transition counters')
        try:
            ready = clock_snapshot(dll,handle)
            if args.require_resident:
                cache = memory_snapshot(dll,handle)
            time.sleep(2)
            if bound.run()!=native:
                raise AssertionError('Different output after NPU power transition')
            done = clock_snapshot(dll,handle)
            resumed = counters(dll)
            if (done.suspends <= ready.suspends or done.resumes <= ready.resumes or
                    done.errors != ready.errors or resumed.luid != last.luid or
                    resumed.faults != last.faults or resumed.completed < last.completed+2 or
                    resumed.completed-last.completed != resumed.submitted-last.submitted):
                raise RuntimeError("Missing clean hardware resume and execution")
            if args.require_resident:
                after = memory_snapshot(dll,handle)
                if not cache.blocks or bytes(cache)!=bytes(after):
                    raise RuntimeError("Large model upload or allocation changed across Dx/D0")
                print(f"PASS resident image, uploads={cache.uploads}->{after.uploads},"
                      f" blocks={after.blocks} bytes_per_block={after.block_bytes}")
            print(f"PASS same EPContext after Dx={done.suspends-ready.suspends} D0={done.resumes-ready.resumes},"
                  f" all three outputs matched, completions={resumed.completed-last.completed}")
        finally:
            dll.SunxiNpuEpClose(handle)
    if args.sdk_sample:
        expected = {16:(113,249,254,594),7:(390,86,575,194),1:(88,146,462,468)}
        if len(found)!=len(expected) or {label for _,label,_ in found}!=set(expected):
            raise AssertionError("Detection classes do not match SDK README")
        hits = set()
        for _,label,box in found:
            iou = overlap(expected[label],box)
            print(f"Class {label} SDK IoU={iou:.4f}")
            if iou >= .90:
                hits.add(label)
        if hits != set(expected):
            raise AssertionError(f"SDK README box IoU below 0.90 for classes {sorted(set(expected)-hits)}")
        print("PASS SDK dog, truck and bicycle detections")


if __name__=='__main__':
    main()
