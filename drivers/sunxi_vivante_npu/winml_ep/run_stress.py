# SPDX-License-Identifier: GPL-2.0-or-later
"""Stress concurrent submissions, short single-plane jobs and process rundown."""
import argparse
import ctypes as ct
import multiprocessing as mp
from pathlib import Path
import time
from run_qconv import DeviceInfo, counters


class Tile(ct.Structure):
    _fields_ = [('width', ct.c_uint32), ('height', ct.c_uint32), ('scale', ct.c_float),
                ('bias', ct.c_int32), ('xz', ct.c_uint8), ('wz', ct.c_uint8),
                ('yz', ct.c_uint8), ('extra', ct.c_uint8),
                ('weights', ct.c_uint8*1440), ('input', ct.c_uint8*2048)]


def open_dll(path):
    d = ct.CDLL(path)
    d.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    d.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    d.SunxiNpuEpClose.restype = None
    d.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    d.SunxiNpuEpRunWide.argtypes = [ct.c_void_p, ct.POINTER(Tile), ct.c_void_p,
                                    ct.c_size_t, ct.POINTER(ct.c_uint32)]
    return d


def worker(path, number, seconds, ready, start, counts):
    dll = open_dll(path)
    h = ct.c_void_p()
    if dll.SunxiNpuEpOpen(ct.byref(h)):
        raise RuntimeError('Open failed')
    try:
        out, seq = (ct.c_uint8*900)(), ct.c_uint32()
        done = 0
        ready.set()
        if not start.wait(90):
            raise RuntimeError('Missing start signal')
        t = time.monotonic()
        while True:
            shapes = [(8, 3, 1), (3, 3, 1), (32, 6, 1), (8, 8, 16),
                      (5, 5, 64), (3, 3, 160), (32, 32, 2)]
            w, height, c = shapes[(number+done//512) % len(shapes)]
            p = Tile(w, height, 1., 0, 128, 128, 128, c-1)
            ct.memset(ct.addressof(p.weights), 128, len(p.weights))
            ct.memset(ct.addressof(p.input), 128, len(p.input))
            p.weights[9*(c-1)+4] = 129
            n = (w-2)*(height-2)
            for _ in range(512):
                value = 24 + ((number*11 + done) % 192)
                ct.memset(ct.addressof(p.input) + (c-1)*w*height, value, w*height)
                rc = dll.SunxiNpuEpRunWide(h, ct.byref(p), out, n, ct.byref(seq))
                if rc or not seq.value or bytes(out)[:n] != bytes([value])*n:
                    raise RuntimeError((number, done, w, height, c, rc, seq.value))
                done += 1
            counts[number] = done
            if time.monotonic()-t >= seconds:
                break
    finally:
        dll.SunxiNpuEpClose(h)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('dll', type=Path, nargs='?', default=Path(__file__).with_name('sunxi_npu_ep.dll'))
    p.add_argument('--workers', type=int, default=4)
    p.add_argument('--seconds', type=int, default=180)
    args = p.parse_args()
    if not 1 <= args.workers <= 16 or args.seconds < 2:
        p.error('Expect 1..16 workers and at least two seconds')
    path = str(args.dll.resolve(strict=True))
    dll = open_dll(path)
    before = counters(dll)
    start = mp.Event()
    ready = [mp.Event() for _ in range(args.workers + 1)]
    counts = mp.Array('Q', args.workers + 1, lock=False)
    workers = [mp.Process(target=worker, args=(path, i, args.seconds, event, start, counts))
               for i, event in enumerate(ready)]
    try:
        for w in workers:
            w.start()
        if not all(event.wait(60) for event in ready):
            raise RuntimeError('Workers failed to open')
        start.set()
        deadline = time.monotonic() + args.seconds + 30
        while not counts[-1] and time.monotonic() < deadline and workers[-1].is_alive():
            time.sleep(.01)
        # End only the disposable test client with an open handle and
        # outstanding work. The remaining clients must finish normally.
        if not counts[-1] or not workers[-1].is_alive():
            raise RuntimeError('No live client to exercise rundown')
        workers[-1].terminate()
        workers[-1].join(10)
        for w in workers[:-1]:
            w.join(max(1, deadline-time.monotonic()))
            if w.exitcode != 0:
                raise RuntimeError(('Worker failed', w.pid, w.exitcode))
    finally:
        for w in workers:
            if w.is_alive():
                w.terminate()
                w.join(5)
    after = counters(dll)
    delta = after.completed - before.completed
    print(f'workers={args.workers} seconds={args.seconds} validated={counts[:-1]} '
          f'rundown_after={counts[-1]} completions={delta} faults={after.faults-before.faults}')
    if (before.luid != after.luid or after.faults != before.faults or delta < 2*sum(counts) or
            after.submitted - before.submitted != delta):
        raise RuntimeError('Adapter changed, faulted or left work outstanding')
    print('PASS concurrent clients and process rundown')


if __name__ == '__main__':
    main()
