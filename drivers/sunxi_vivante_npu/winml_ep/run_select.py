# SPDX-License-Identifier: GPL-2.0-or-later
"""Check exact adapter selection against the active Windows DriverStore EP."""
import argparse
import ctypes as ct

import numpy as np

from run_qconv import DeviceInfo, MODEL
from sunxi_winml import installed_library, registered_device, session


def check(ok, text):
    if not ok:
        raise RuntimeError(text)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('luid', type=lambda v: int(v, 0))
    parser.add_argument('stale', type=lambda v: int(v, 0))
    args = parser.parse_args()
    if not (0 <= args.luid < 1 << 64 and 0 <= args.stale < 1 << 64 and args.luid != args.stale):
        parser.error('Supply distinct current and retired unsigned adapter identifiers')
    dll = ct.CDLL(str(installed_library()))
    handle = ct.c_void_p()
    dll.SunxiNpuEpOpenByLuid.argtypes = [ct.c_uint64, ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]

    def read():
        snapshot = DeviceInfo()
        check(not dll.SunxiNpuEpQueryDeviceInfo(handle, ct.byref(snapshot)) and
              snapshot.luid == args.luid, 'Wrong adapter')
        return snapshot

    def reject(callback):
        try:
            callback()
        except RuntimeError as exc:
            if 'Requested VIP9000 LUID not found' not in str(exc):
                raise
        else:
            raise RuntimeError('Retired adapter was accepted')

    check(not dll.SunxiNpuEpOpenByLuid(args.luid, ct.byref(handle)) and handle, 'Missing adapter')
    try:
        before = read()
        invalid = ct.c_void_p()
        status = dll.SunxiNpuEpOpenByLuid(args.stale, ct.byref(invalid))
        if invalid:
            dll.SunxiNpuEpClose(invalid)
            raise RuntimeError('Unexpected device handle')
        check(status == -6, 'Expected an absent adapter')
        reject(lambda: session(MODEL, luid=args.stale))
        check(registered_device() is None, 'Failed lookup left a library registered')
        graph = session(MODEL, luid=args.luid)
        check(registered_device(luid=args.luid) is not None, 'Missing registration')
        reject(lambda: registered_device(luid=args.stale))
        reject(lambda: session(MODEL, luid=args.stale, registered_only=True))
        second = session(MODEL, luid=args.luid, registered_only=True)
        after = read()
        check((after.submitted, after.completed, after.faults) ==
              (before.submitted, before.completed, before.faults), 'Unexpected submission')
        print(f'PASS stale {args.stale:#018x} rejected by native and ORT, zero submissions, registration restored')
        for i in range(16):
            x = (np.arange(64, dtype=np.uint8) + i*11).reshape(1, 1, 8, 8)
            result = (second if i % 2 else graph).run(None, {'x': x})[0]
            np.testing.assert_array_equal(x[:, :, 1:-1, 1:-1], result)
        end = read()
        check(end.faults == before.faults and end.completed >= before.completed+32 and
              end.submitted-before.submitted == end.completed-before.completed, 'Hardware counters disagree')
        print(f'PASS pinned {args.luid:#018x} 2 sessions 576/576 values, '
              f'{end.completed-before.completed} completions, 0 new faults')
    finally:
        dll.SunxiNpuEpClose(handle)


if __name__ == '__main__':
    main()
