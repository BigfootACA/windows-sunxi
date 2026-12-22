# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure CPU and VIP in separate Windows processes against identical model bytes."""
import argparse
import ctypes as ct
import hashlib
import json
from pathlib import Path
import statistics
import subprocess
import sys
import io
import time

# The embedded ARM64 Python runtime's _pth can exclude the script directory.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import numpy as np
import onnxruntime as ort

from run_qconv import NAME, DeviceInfo, counters


class ProcessMemory(ct.Structure):
    _fields_ = [('size', ct.c_uint32), ('page_faults', ct.c_uint32),
                ('peak_working_set', ct.c_size_t), ('working_set', ct.c_size_t),
                ('remaining', ct.c_size_t*6)]


def measure(args):
    model = Path('mobilenetv2-12-int8.onnx')
    if hashlib.sha256(model.read_bytes()).hexdigest() != 'cc028fe6cae7bc11a4ff53cfc9b79c920e8be65ce33a904ec3e2a8f66d77f95f':
        raise ValueError('Model checksum mismatch')
    x = np.load('dog.npy', allow_pickle=False)
    opts = ort.SessionOptions()
    opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
    opts.intra_op_num_threads = 1
    opts.add_free_dimension_override_by_name('batch_size', 1)
    if args.backend == 'VIP':
        dll = ct.CDLL(str(args.dll))
        dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
        dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
        dll.SunxiNpuEpClose.restype = None
        dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
        ort.register_execution_provider_library(NAME, str(args.dll))
        devices = [d for d in ort.get_ep_devices() if d.ep_name == NAME]
        if len(devices) != 1:
            raise AssertionError('Missing or ambiguous NPU')
        opts.add_session_config_entry('session.disable_cpu_ep_fallback','1')
        opts.add_provider_for_devices(devices, {})
        session = ort.InferenceSession(str(model), opts)
        session.disable_fallback()
        if NAME not in session.get_providers():
            raise AssertionError('VIP missing')
        before = counters(dll)
    else:
        session = ort.InferenceSession(str(model), opts, providers=['CPUExecutionProvider'])
    seconds, cpu_time = [], 0.
    expected = None
    for _ in range(args.repeat):
        cpu = time.process_time()
        start = time.perf_counter()
        y = session.run(None, {'input': x})[0]
        seconds.append(time.perf_counter()-start)
        cpu_time += time.process_time()-cpu
        if expected is None:
            expected = y.copy()
        np.testing.assert_array_equal(y, expected)
    status = ProcessMemory()
    status.size = ct.sizeof(status)
    kernel = ct.WinDLL('kernel32', use_last_error=True)
    if not kernel.K32GetProcessMemoryInfo(ct.c_void_p(-1), ct.byref(status), status.size):
        raise ct.WinError(ct.get_last_error())
    elapsed = sum(seconds)
    metrics = dict(backend=args.backend, repetitions=args.repeat, elapsed_s=elapsed,
                   median_s=statistics.median(seconds), inferences_per_s=args.repeat/elapsed,
                   process_cpu_s=cpu_time, mean_logical_cores=cpu_time/elapsed,
                   process_peak_working_set_mib=status.peak_working_set/(1<<20))
    if args.backend == 'VIP':
        end = counters(dll)
        metrics['completions'] = end.completed-before.completed
        metrics['new_faults'] = end.faults-before.faults
        if (end.luid != before.luid or metrics['new_faults'] or
                end.submitted-before.submitted != metrics['completions'] or
                metrics['completions'] < 2000 * args.repeat):
            raise AssertionError('Device counters')
    if args.output:
        print(json.dumps(metrics), flush=True)
        np.save(args.output, expected, allow_pickle=False)
    else:
        print(json.dumps(metrics), file=sys.stderr, flush=True)
        np.save(sys.stdout.buffer, expected, allow_pickle=False)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('dll', type=Path, nargs='?', default=Path(__file__).with_name('sunxi_npu_ep.dll'))
    p.add_argument('--repeat', type=int, default=3)
    p.add_argument('--backend', choices=['CPU', 'VIP'])
    p.add_argument('--output', type=Path)
    args = p.parse_args()
    args.dll = args.dll.resolve(strict=True)
    if args.repeat < 1:
        p.error('A positive repetition count is required')
    if args.backend:
        measure(args)
    else:
        results = []
        for backend in ('CPU', 'VIP'):
            data = subprocess.check_output([sys.executable, '-Bu', __file__, str(args.dll),
                                            '--backend', backend, '--repeat', str(args.repeat)])
            results.append(np.load(io.BytesIO(data), allow_pickle=False))
        np.testing.assert_array_equal(*results)
        print('PASS', results[0].size, 'scores matched, CPU fallback disabled')
