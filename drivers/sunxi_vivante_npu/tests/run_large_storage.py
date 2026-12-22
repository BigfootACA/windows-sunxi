# SPDX-License-Identifier: GPL-2.0-or-later
"""Board check of rollback and retry after actual partial DMA allocations."""
import argparse
import ctypes as ct
import hashlib
from pathlib import Path
from run_recovery import Health, REUSE, VERIFY_BUILD, one_shot, require
from run_yolo import memory_snapshot
from run_nbg import Binding, tensors


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("dll",type=Path)
    cli.add_argument("model",type=Path)
    cli.add_argument("input",type=Path)
    cli.add_argument("reference",type=Path,nargs=3)
    args = cli.parse_args()
    dll = ct.CDLL(str(args.dll.resolve(strict=True)))
    model,data = args.model.read_bytes(),args.input.read_bytes()
    src,dst = tensors(dll,model)
    expected = [f.read_bytes() for f in args.reference]
    require([len(data)]==[v[1] for v in src] and
            [len(v) for v in expected]==[v[1] for v in dst], "Unexpected detector layout")
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryHealth.argtypes = [ct.c_void_p,ct.POINTER(Health)]
    launch = dll.SunxiNpuEpRunNbgTensors
    launch.argtypes = [ct.c_void_p,ct.c_char_p,ct.c_size_t,ct.POINTER(Binding),ct.c_uint32,
                       ct.POINTER(Binding),ct.c_uint32,ct.POINTER(ct.c_uint32)]
    xs = ct.create_string_buffer(data,len(data))
    ys = [ct.create_string_buffer(len(v)) for v in expected]
    x = Binding(ct.addressof(xs),len(xs))
    y = (Binding*3)(*(Binding(ct.addressof(v),len(v)) for v in ys))
    handle = ct.c_void_p()
    seq = ct.c_uint32()

    def read():
        s = Health()
        require(not dll.SunxiNpuEpQueryHealth(handle,ct.byref(s)) and
                s.flags & VERIFY_BUILD and not s.flags & 12, "Need healthy verification build")
        return s

    def issue():
        for v in ys:
            ct.memset(v,0x71,len(v))
        return launch(handle,model,len(model),ct.byref(x),1,y,3,ct.byref(seq)) & 0xffffffff

    require(not dll.SunxiNpuEpOpen(ct.byref(handle)) and handle, "Cannot open VIP9000")
    try:
        first = read()
        require(not memory_snapshot(dll,handle).blocks, "Expected a cold large-model arena")
        with one_shot(REUSE,5):
            status = issue()
        after = read()
        failed = memory_snapshot(dll,handle)
        print(f"declined both tiers status={status:#x} blocks={failed.blocks} DMA failures={failed.dma_failures}")
        require(status==0xc000009a and not seq.value and failed.dma_failures==2 and
                not failed.blocks and not failed.tables and not failed.fallbacks and
                first.submitted==after.submitted and first.completed==after.completed and
                first.faults==after.faults and all(v.raw==b'\x71'*len(v) for v in ys),
                "Allocation refusal published data or dispatched work")
        print("PASS both allocations rolled back before submission, output unchanged")
        with one_shot(REUSE,4):
            status = issue()
        end = read()
        ok = memory_snapshot(dll,handle)
        print(f"fallback status={status:#x} blocks={ok.blocks} block_bytes={ok.block_bytes} "
              f"table_bytes={ok.tables} DMA failures={ok.dma_failures} fallback={ok.fallbacks}")
        require(not status and seq.value and ok.dma_failures==3 and ok.fallbacks==1 and
                ok.block_bytes==65536 and ok.blocks==408 and ok.tables==32768 and
                first.faults==end.faults and end.completed>=first.completed+2 and
                end.submitted-first.submitted==end.completed-first.completed, "Fallback execution failed")
        for index in range(2):
            if index:
                require(not issue() and seq.value, "Cached inference failed")
            for i,v in enumerate(ys):
                require(v.raw==expected[i],f"Output {i} differs")
                print(f"run={index} head={i} sha256={hashlib.sha256(v.raw).hexdigest()}")
        final = read()
        require(final.faults==first.faults and final.completed==end.completed+2 and
                final.submitted==end.submitted+2 and memory_snapshot(dll,handle).uploads==2,
                "The second execution failed to reuse the arena")
        print(f"PASS 64 KiB tier, {sum(map(len,ys))} bytes equal to 512 KiB tier twice, no faults")
    finally:
        dll.SunxiNpuEpClose(handle)


if __name__=='__main__':
    main()
