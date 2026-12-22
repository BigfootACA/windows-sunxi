# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise filter-bank boundaries on an exclusive VIP9000 device."""
import numpy as np
from vip_test import check, graph, init, node
from run_qconv import counters


def run(board):
    if not counters(board.dll).caps & (1 << 17):
        raise RuntimeError("Active KMD does not support filter banks")
    rng = np.random.default_rng(922)
    for depth, filters, groups, h, w, signed in [
            (3, 2, 1, 1, 1, False),
            (24, 8, 1, 1, 1, True),
            (24, 9, 2, 1, 1, False),
            (1440, 17, 1, 1, 1, True),
            (320, 8, 2, 7, 7, True),
            (24, 144, 1, 56, 56, False)]:
        ci, co = depth*groups, filters*groups
        dtype, code, mid = (np.int8, 3, 0) if signed else (np.uint8, 2, 128)
        wz, xz, yz = mid, mid-3, mid+9
        x = rng.integers(-22, 23, (2, ci, h, w), dtype=np.int32) + xz
        wgt = rng.integers(-6, 7, (co,depth,1,1), dtype=np.int32)
        bias = 8*np.arange(co,dtype=np.int32) - 120
        scales = np.exp2(-np.arange(co,dtype=np.float32)%4-5)
        constants = [
            init('xs',np.float32(1)), init('xz',dtype(xz)),
            init('w',(wgt+wz).astype(dtype)), init('ws',scales),
            init('wz',np.full(co,wz,dtype=dtype)), init('ys',np.float32(1)),
            init('yz',dtype(yz)), init('b',bias)]
        inputs = ['x','xs','xz','w','ws','wz','ys','yz','b']
        model = graph([node('QLinearConv',inputs,group=groups)],constants,
                      [('x',code,[2,ci,h,w])],[('y',code,[2,co,h,w])])
        sessions = board.sessions(model)
        # Counts include independently checked output pairs and an
        # additional pair per spatial packet when the image spans tiles.
        minimum = 2*2*groups*((filters+7)//8)
        for repeat in range(2):
            values = (x if not repeat else x[:,:,::-1,::-1]+1).astype(dtype)
            feed = {'x':values}
            dot = np.matmul(wgt.reshape(groups,filters,depth),
                            (values.astype(np.int32)-xz).reshape(2,groups,depth,h*w))
            acc = dot.reshape(2,co,h,w)+bias[None,:,None,None]
            output = np.rint(acc*scales[None,:,None,None])+yz
            expected = np.clip(output,np.iinfo(dtype).min,np.iinfo(dtype).max).astype(dtype)
            start = counters(board.dll)
            board.compare(f'bank {depth}x{filters} g{groups} {h}x{w} {dtype.__name__}',
                          sessions,feed,minimum=minimum,oracle=expected)
            end = counters(board.dll)
            delta = end.completed-start.completed
            if delta != end.submitted-start.submitted or end.faults != start.faults:
                raise RuntimeError('Unretired or failed work')
            if repeat and h*w == 1 and delta != minimum:
                raise RuntimeError(f'Expected exactly {minimum} completions, got {delta}')


if __name__ == '__main__':
    check(run)
