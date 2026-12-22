# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the unmodified Model Zoo MNIST-12 classifier on Windows ARM64."""
import argparse
import ctypes as ct
import hashlib
import json
from pathlib import Path
import time

import numpy as np
import onnxruntime as ort
from run_qconv import NAME, DeviceInfo, counters


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('dll',type=Path)
    cli.add_argument('model',type=Path)
    cli.add_argument('image',nargs='+',type=Path)
    args = cli.parse_args()
    blob = args.model.read_bytes()
    if hashlib.sha256(blob).hexdigest() != '5c688690f8bacf667d4c2074af5ad0646ca328d7ab03eccf944a65b320171bdd':
        raise ValueError("Expected original ONNX Model Zoo mnist-12.onnx")
    path = str(args.dll.resolve(strict=True))
    dll = ct.CDLL(path)
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p,ct.POINTER(DeviceInfo)]
    ort.register_execution_provider_library(NAME,path)
    device, = [d for d in ort.get_ep_devices() if d.ep_name==NAME]
    cpu,npu = ort.SessionOptions(),ort.SessionOptions()
    for opt in (cpu,npu):
        opt.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
        opt.intra_op_num_threads = 1
    npu.enable_profiling = True
    npu.add_provider_for_devices([device],{})
    npu.add_session_config_entry('session.disable_cpu_ep_fallback','1')
    ref = ort.InferenceSession(blob,cpu,providers=['CPUExecutionProvider'])
    test = ort.InferenceSession(blob,npu)
    test.disable_fallback()
    if NAME not in test.get_providers():
        raise RuntimeError('Missing VIP9000 EP')
    inputs = []
    for image in args.image:
        data = image.read_bytes()
        if len(data)==784:
            inputs.append((image.name,None,np.frombuffer(data,dtype=np.uint8)))
        elif hashlib.sha256(data).hexdigest()=='e28541ffdcec49ebb5f8a5a0e8c7009302dfa2c992a0abf5cd3168dda55858c8':
            digits = np.frombuffer(data,dtype=np.uint8).reshape(100,785)
            for label in range(10):
                row = digits[digits[:,0]==label][0]
                inputs.append((image.name,label,row[1:]))
        else:
            raise ValueError("Supply a 28x28 byte image or the pinned MNIST sample set")
    for image,label,pixels in inputs:
        x = pixels.astype(np.float32).reshape(1,1,28,28)/255
        feed = {'Input3':x}
        expected = ref.run(None,feed)[0]
        before = counters(dll)
        start = time.perf_counter()
        result = test.run(None,feed)[0]
        elapsed = time.perf_counter()-start
        after = counters(dll)
        n = after.completed-before.completed
        diff = np.abs(result-expected)
        print(f'{image} label={label} CPU={expected.argmax()} VIP={result.argmax()} error={diff.max():g} '
              f'seconds={elapsed:.5f} completions={n} faults={after.faults-before.faults}')
        if (n < 2 or n != after.submitted-before.submitted or after.faults != before.faults or
                after.luid != before.luid or result.argmax()!=expected.argmax()):
            raise AssertionError('Invalid classification or hardware counters')
        np.testing.assert_allclose(result,expected,rtol=1.e-4,atol=1.e-4)
    profile = Path(test.end_profiling())
    nodes = [e['args']['provider'] for e in json.loads(profile.read_text())
             if e.get('cat')=='Node' and 'provider' in e['args']]
    profile.unlink()
    # ORT basic folds the constant reshape, fuses both Conv + Add
    # pairs and emits Gemm for MatMul + Add in this pinned graph.
    if set(nodes)!={NAME} or len(nodes) != len(inputs)*8:
        raise RuntimeError(('Incomplete assignment',nodes))
    print(f'PASS {len(nodes)} runtime nodes assigned to VIP, 8 per image, CPU fallback disabled')


if __name__ == '__main__':
    main()
