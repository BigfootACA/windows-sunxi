# SPDX-License-Identifier: GPL-2.0-or-later
"""Profile the unmodified ONNX Model Zoo MobileNetV2 INT8 model on CM-A7."""
import collections
import hashlib
import json
from pathlib import Path
import time

import numpy as np
import onnxruntime as ort

from run_qconv import NAME, counters
from vip_test import check


def run(board):
    model = Path('mobilenetv2-12-int8.onnx')
    if hashlib.sha256(model.read_bytes()).hexdigest() != 'cc028fe6cae7bc11a4ff53cfc9b79c920e8be65ce33a904ec3e2a8f66d77f95f':
        raise RuntimeError('Unexpected model')
    for opts in (board.cpu, board.npu):
        opts.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
        opts.add_free_dimension_override_by_name('batch_size', 1)
    board.npu.enable_profiling = True
    x = np.load('dog.npy', allow_pickle=False)
    labels = Path('classes.txt').read_text(encoding='utf-8').splitlines()
    ref, test = board.sessions(str(model))
    print('providers', test.get_providers(), flush=True)

    def infer(sess, which):
        start = time.perf_counter()
        cpu = time.process_time()
        y = sess.run(None, {'input': x})[0][0]
        best = np.argsort(-y)[:5]
        print(which, 'seconds', round(time.perf_counter()-start, 4), 'process seconds',
              round(time.process_time()-cpu, 4), 'top5',
              [(int(i), labels[i], round(float(y[i]), 4)) for i in best], flush=True)
        return y

    expected = infer(ref, 'CPU')
    before = counters(board.dll)
    actual = infer(test, 'VIP')
    after = counters(board.dll)
    prof = json.loads(Path(test.end_profiling()).read_text(encoding='utf-8'))
    nodes = [e for e in prof if e['cat'] == 'Node' and e['args'].get('provider')]
    assigned = collections.Counter(e['args']['provider'] for e in nodes)
    print('assignment', dict(assigned), 'hardware completions', after.completed-before.completed,
          'new faults', after.faults-before.faults)
    print('scores equal', int(np.sum(actual == expected)), 'of', actual.size,
          'max error', float(np.max(np.abs(actual-expected))),
          'cosine', float(np.dot(actual,expected)/(np.linalg.norm(actual)*np.linalg.norm(expected))))
    if set(assigned) != {NAME} or assigned[NAME] < 65 or before.luid != after.luid or after.faults != before.faults:
        raise RuntimeError('Missing provider coverage or adapter fault')
    if after.submitted - before.submitted < 2000 or after.completed - before.completed < 2000:
        raise RuntimeError('Missing hardware work')
    if np.argmax(expected) != 258 or np.argmax(actual) != np.argmax(expected):
        raise RuntimeError('Wrong ImageNet classification')
    if not np.isfinite(actual).all() or not np.allclose(expected, actual, atol=.321, rtol=0):
        raise RuntimeError('Logit difference exceeds two output quantization steps')
    board.cases = 1
    board.outputs = actual.size


if __name__ == '__main__':
    check(run)
