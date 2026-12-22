# SPDX-License-Identifier: GPL-2.0-or-later
"""Temporarily remove one previously approved graph, then restore its grant."""
import argparse
import ctypes as ct
import hashlib
from pathlib import Path
import re
import winreg

from run_nbg import Binding, GraphStats, tensors
from run_qconv import DeviceInfo, counters


def run(d, model, inputs, output_sizes, key, original, reduced):
    h, seq = ct.c_void_p(), ct.c_uint32()
    d.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    d.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    d.SunxiNpuEpClose.restype = None
    d.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p,ct.POINTER(DeviceInfo)]
    d.SunxiNpuEpQueryGraphStats.argtypes = [ct.c_void_p,ct.POINTER(GraphStats)]
    launch = d.SunxiNpuEpRunNbgTensors
    launch.argtypes = [ct.c_void_p,ct.c_char_p,ct.c_size_t,ct.POINTER(Binding),ct.c_uint32,
                       ct.POINTER(Binding),ct.c_uint32,ct.POINTER(ct.c_uint32)]
    data = [ct.create_string_buffer(s,len(s)) for s in inputs]
    results = [ct.create_string_buffer(s) for s in output_sizes]

    def bind(bufs):
        return (Binding*len(bufs))(*(Binding(ct.addressof(v),len(v)) for v in bufs))

    x, y = bind(data), bind(results)

    def submit():
        seq.value = 0
        return launch(h,model,len(model),x,len(x),y,len(y),ct.byref(seq)) & 0xffffffff

    def statistics():
        values = GraphStats()
        if d.SunxiNpuEpQueryGraphStats(h,ct.byref(values)):
            raise RuntimeError('Cannot read graph statistics')
        return values.uploads,values.references,values.hits,values.misses

    if d.SunxiNpuEpOpen(ct.byref(h)) or not h:
        raise RuntimeError('Open failed')
    try:
        before = counters(d)
        if submit() or not seq.value:
            raise RuntimeError('Initial inference failed')
        expected = tuple(hashlib.sha256(v.raw).digest() for v in results)
        if submit() or statistics() != (1,1,1,0):
            raise RuntimeError('Missing live grant')
        active = counters(d)
        if active.completed < before.completed+4 or active.faults != before.faults:
            raise RuntimeError('Missing completed inference')
        for v in results:
            ct.memset(v,0x71,len(v))
        field = 'NbgSha256'
        if winreg.QueryValueEx(key,field) != (original,winreg.REG_BINARY):
            raise RuntimeError('Approval list changed before test')
        winreg.SetValueEx(key,field,0,winreg.REG_BINARY,reduced)
        try:
            code = submit()
            after = counters(d)
            if code != 0xc0000022 or seq.value or statistics() != (1,2,1,0):
                raise RuntimeError(f'Expected live reference denial, got {code:#x} {statistics()}')
            if any(v.raw != b'\x71'*len(v) for v in results):
                raise RuntimeError('Rejected operation published data')
            if (after.submitted,after.completed,after.faults) != (active.submitted,active.completed,active.faults):
                raise RuntimeError('Rejected operation reached hardware')
            print(f'PASS cached access denied, code={code:#x}, unchanged output bytes={sum(output_sizes)}, zero submissions')
        finally:
            if winreg.QueryValueEx(key,field) != (reduced,winreg.REG_BINARY):
                raise RuntimeError('Approval list changed during test, preserving external change')
            winreg.SetValueEx(key,field,0,winreg.REG_BINARY,original)
        if submit() or not seq.value or statistics() != (2,2,1,0):
            raise RuntimeError('Model reauthorization failed')
        if tuple(hashlib.sha256(v.raw).digest() for v in results) != expected:
            raise RuntimeError('Reauthorization changed inference results')
        end = counters(d)
        if (end.luid != before.luid or end.completed < after.completed+2 or
                end.submitted-before.submitted != end.completed-before.completed or end.faults != before.faults):
            raise RuntimeError('Restored model counter mismatch')
        print('PASS same handle after restoration, identical outputs, uploads=2 hits=1 denied=1 new faults=0')
    finally:
        d.SunxiNpuEpClose(h)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll',type=Path)
    cli.add_argument('model',type=Path)
    cli.add_argument('input',type=Path,nargs='+')
    cli.add_argument('--test-existing-sha256',required=True)
    args = cli.parse_args()
    blob = args.model.read_bytes()
    digest = hashlib.sha256(blob).digest()
    if digest.hex() != args.test_existing_sha256.lower():
        cli.error('Digest differs from the approved test subject')
    dll = ct.CDLL(str(args.dll.resolve(strict=True)))
    src,dst = tensors(dll,blob)
    data = [p.read_bytes() for p in args.input]
    if [len(v) for v in data] != [v[1] for v in src]:
        cli.error('Incorrect input tensor sizes')
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,r'SYSTEM\CurrentControlSet\Enum\ACPI\RADXA920\0') as dev:
        driver = winreg.QueryValueEx(dev,'Driver')[0]
        service = winreg.QueryValueEx(dev,'Service')[0]
    if service != 'sunxi_vivante_npu' or not re.fullmatch(
            r'\{f01a9d53-3ff6-48d2-9f97-c8a7004be10c\}\\[0-9]{4}',driver,re.I):
        raise RuntimeError('Unexpected device class')
    access = winreg.KEY_QUERY_VALUE | winreg.KEY_SET_VALUE
    with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,'SYSTEM\\CurrentControlSet\\Control\\Class\\'+driver,0,access) as key:
        original,kind = winreg.QueryValueEx(key,'NbgSha256')
        if kind != winreg.REG_BINARY or len(original)%32 or len(original)>512:
            raise RuntimeError('Malformed approval list')
        entries = [original[i:i+32] for i in range(0,len(original),32)]
        if entries.count(digest)!=1:
            raise RuntimeError('Expected one matching existing approval')
        reduced = b''.join(v for v in entries if v!=digest)
        run(dll,blob,data,[v[1] for v in dst],key,original,reduced)
        if winreg.QueryValueEx(key,'NbgSha256') != (original,kind):
            raise RuntimeError('Original approval list was not restored')


if __name__ == '__main__':
    main()
