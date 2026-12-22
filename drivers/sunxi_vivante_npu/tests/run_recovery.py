# SPDX-License-Identifier: GPL-2.0-or-later
"""Exclusive, on-board regression for the temporary SunxiNpuBoardVerify build."""
from contextlib import contextmanager
import ctypes as ct
from pathlib import Path
import os
import re
import secrets
import struct
import time
import winreg

import numpy as np

from run_stress import Tile
from run_nbg import GraphStats
from vip_test import check, graph, init, node

COMPACT, REUSE, BANK = 12, 14, 16
TIMEOUT, PARTIAL, NO_ARENA = 1, 2, 3
VERIFY_BUILD = 0x10


class Health(ct.Structure):
    _fields_ = [('header',ct.c_uint32*6)]
    _fields_ += [(k,ct.c_uint64) for k in ('submitted','completed','faults','timeouts',
                 'bad','recovered','failed','fallbacks')]
    _fields_ += [(k,ct.c_uint32) for k in ('op','cause','repair','flags','sequence','reserved')]


@contextmanager
def one_shot(op, case):
    """The device driver key must not have a pending test."""
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,r'SYSTEM\CurrentControlSet\Enum\ACPI\RADXA920\0') as dev:
        driver = winreg.QueryValueEx(dev,'Driver')[0]
        service = winreg.QueryValueEx(dev,'Service')[0]
    if service!='sunxi_vivante_npu' or not re.fullmatch(
            r'\{f01a9d53-3ff6-48d2-9f97-c8a7004be10c\}\\[0-9]{4}',driver,re.I):
        raise RuntimeError('Unexpected accelerator')
    path = 'SYSTEM\\CurrentControlSet\\Control\\Class\\'+driver
    name = 'Vip9000BoardVerifyOnce'
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,path,0,winreg.KEY_QUERY_VALUE|winreg.KEY_SET_VALUE) as key:
        try:
            winreg.QueryValueEx(key,name)
        except FileNotFoundError:
            pass
        else:
            raise RuntimeError('Existing verification request')
        data = struct.pack('<4I',os.getpid(),op,secrets.randbelow(0xffffffff)+1,case)
        winreg.SetValueEx(key,name,0,winreg.REG_BINARY,data)
        try:
            yield
        finally:
            if winreg.QueryValueEx(key,name)!=(data,winreg.REG_BINARY):
                raise RuntimeError('Request changed during test')
            winreg.DeleteValue(key,name)


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def run(board):
    dll = board.dll
    dll.SunxiNpuEpQueryHealth.argtypes = [ct.c_void_p,ct.POINTER(Health)]
    dll.SunxiNpuEpRunWide.argtypes = [ct.c_void_p,ct.POINTER(Tile),ct.c_void_p,
                                    ct.c_size_t,ct.POINTER(ct.c_uint32)]
    dll.SunxiNpuEpRunNbg.argtypes = [ct.c_void_p,ct.c_char_p,ct.c_size_t,ct.c_char_p,ct.c_size_t,
                                    ct.c_void_p,ct.c_size_t,ct.POINTER(ct.c_uint32)]
    dll.SunxiNpuEpQueryGraphStats.argtypes = [ct.c_void_p,ct.POINTER(GraphStats)]
    h = ct.c_void_p()
    require(dll.SunxiNpuEpOpen(ct.byref(h))==0 and h,'Failed to open device')

    def state(label):
        s = Health()
        require(dll.SunxiNpuEpQueryHealth(h,ct.byref(s))==0,'Cannot read health')
        print(f'{label} submitted={s.submitted} completed={s.completed} faults={s.faults} '
              f'timeouts={s.timeouts} mismatch={s.bad} recovered={s.recovered} failed={s.failed} '
              f'fallbacks={s.fallbacks} op={s.op} cause={s.cause:#x} repair={s.repair:#x} '
              f'flags={s.flags:#x} sequence={s.sequence}',flush=True)
        require(s.flags & VERIFY_BUILD,'Refusing to arm tests on a production driver')
        require(not s.flags & 12,'Faulted or still running after request')
        return s

    def verify_fault(a,b,op,timeout):
        cause = 0xc00000b5 if timeout else 0xc000009c
        require(b.submitted-a.submitted==2 and b.completed-a.completed==2-int(timeout),
                'Missing work or unexpected replay')
        require(b.faults-a.faults==1 and b.recovered-a.recovered==1 and b.failed==a.failed and
                b.timeouts-a.timeouts==int(timeout) and b.bad-a.bad==int(not timeout) and
                (b.op,b.cause,b.repair,b.sequence)==(op,cause,0,a.sequence),
                'Incorrect failure or recovery state')

    job = Tile(8,8,1.,0,128,128,128,0)
    ct.memset(ct.addressof(job.weights),128,len(job.weights))
    job.weights[4] = 129
    seq = ct.c_uint32()
    out = (ct.c_ubyte*36)()

    def tile(value):
        seq.value = 0
        ct.memset(ct.addressof(job.input),value,len(job.input))
        ct.memset(out,0xda,len(out))
        return dll.SunxiNpuEpRunWide(h,ct.byref(job),out,len(out),ct.byref(seq))

    try:
        start = state('start')
        require(start.failed==0 and not start.faults,'Use a freshly installed verification build')
        weights = np.array([129,127,130],dtype=np.uint8).reshape(3,1,1,1)
        args = ['x','s','z','w','s','z','s','z']
        model = graph([node('QLinearConv',args)], [init('s',np.float32(1)),init('z',np.uint8(128)),
                      init('w',weights)],[('x',2,[1,1,8,8])],[('y',2,[1,3,8,8])])
        _,session = board.sessions(model)
        x = np.full((1,1,8,8),137,dtype=np.uint8)
        y = np.full((1,3,8,8),0xee,dtype=np.uint8)
        expected = np.broadcast_to(np.array([137,119,146],np.uint8).reshape(1,3,1,1),y.shape)
        binding = session.io_binding()
        binding.bind_cpu_input('x',x)
        binding.bind_output('y','cpu',0,np.uint8,y.shape,y.ctypes.data)
        require(tile(81)==0 and seq.value and bytes(out)==bytes([81])*36,'Tile warmup')
        first = state('tile warmup')
        with one_shot(BANK,NO_ARENA):
            session.run_with_iobinding(binding)
        fallback = state('allocation refused')
        np.testing.assert_array_equal(y,expected)
        require(fallback.fallbacks-first.fallbacks==1 and fallback.faults==first.faults and
                fallback.submitted-first.submitted==6 and fallback.completed-first.completed==6 and
                fallback.sequence-first.sequence==3,'Expected exactly three smaller, double-checked requests')
        print('PASS bank allocation declined before dispatch, three small commands, 192 correct outputs')
        session.run_with_iobinding(binding)
        normal = state('bank ready')
        np.testing.assert_array_equal(y,expected)
        session.run_with_iobinding(binding)
        before = state('warm bank')
        require(before.sequence-normal.sequence==1 and before.completed-normal.completed==2,'Not using a bank')
        y.fill(0xee)
        with one_shot(BANK,PARTIAL):
            try:
                session.run_with_iobinding(binding)
            except Exception as err:
                require('filter bank did not complete' in str(err),'Unexpected failure '+str(err))
            else:
                raise RuntimeError('Incomplete bank accepted')
        after = state('partial second write')
        verify_fault(before,after,BANK,False)
        require(np.all(y==0xee),'Failed bank published output')
        session.run_with_iobinding(binding)
        np.testing.assert_array_equal(y,expected)
        ready = state('bank resumed')
        require(ready.sequence-after.sequence==1 and ready.faults==after.faults and
                ready.completed-after.completed==5,'Expected init, two depth tests and two bank passes')
        print('PASS second-pass last filter missing, bound output untouched, same ORT session recovered')
        require(tile(41)==0 and bytes(out)==bytes([41])*36,'Warm compact command')
        before = state('before tile')
        with one_shot(COMPACT,TIMEOUT):
            t = time.monotonic()
            result = tile(203)
            elapsed = time.monotonic()-t
        after = state('tile IRQ lost')
        verify_fault(before,after,COMPACT,True)
        require(elapsed>=1.4 and result and not seq.value and bytes(out)==b'\xda'*36,
                'Timeout hidden or incomplete tile published')
        require(tile(133)==0 and seq.value and bytes(out)==bytes([133])*36,'Tile after timeout')
        ready = state('tile resumed')
        require(ready.sequence-after.sequence==1 and ready.completed-after.completed==5 and
                ready.faults==after.faults,'Missing compact recovery')
        print(f'PASS tile timeout {elapsed:.4f}s, zero sequence, unchanged output, same handle recovered')
        blob,data = Path('l3.nb').read_bytes(),Path('l3.dat').read_bytes()
        result = ct.create_string_buffer(20)
        def graph_call():
            ct.memset(result,0xe9,len(result))
            seq.value=0
            return dll.SunxiNpuEpRunNbg(h,blob,len(blob),data,len(data),result,len(result),ct.byref(seq))
        def graph_stats():
            s = GraphStats()
            require(not dll.SunxiNpuEpQueryGraphStats(h,ct.byref(s)),'Missing graph stats')
            return s.uploads,s.references,s.hits,s.misses
        require(graph_call()==0 and seq.value,'Cannot run approved LeNet')
        reference = result.raw
        require(graph_call()==0 and result.raw==reference and graph_stats()==(1,1,1,0),'No graph hit')
        before = state('before graph')
        with one_shot(REUSE,TIMEOUT):
            t = time.monotonic()
            rc = graph_call()
            elapsed = time.monotonic()-t
        after = state('graph IRQ lost')
        verify_fault(before,after,REUSE,True)
        require(rc and not seq.value and elapsed>=1.4 and result.raw==b'\xe9'*20 and
                graph_stats()==(1,2,1,0),'Graph failure replayed or published')
        require(graph_call()==0 and seq.value and result.raw==reference and
                graph_stats()==(2,2,1,0),'Graph failed to reload')
        end = state('graph resumed')
        require(end.sequence-after.sequence==1 and end.completed-after.completed==3 and
                end.faults==after.faults,'Graph recovery counter mismatch')
        print(f'PASS cached graph timeout {elapsed:.4f}s, no replay, one reupload, output identical')
        require(end.faults-start.faults==3 and end.recovered-start.recovered==3 and
                end.failed==0 and end.fallbacks-start.fallbacks==1,'Unexpected total')
    finally:
        dll.SunxiNpuEpClose(h)


if __name__ == '__main__':
    check(run)
