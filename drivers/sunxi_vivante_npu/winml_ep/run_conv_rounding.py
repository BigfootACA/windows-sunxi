# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare CM-A7 CPU and VIP convolution results with two rounding orders."""
import numpy as np
import onnxruntime as ort
from vip_test import check, graph, init, node


def run(board):
    rng = np.random.default_rng(2601)
    # Preserve the exact operand stream used by run_float_ops.
    for dtype in (np.float32,np.float16):
        def values(shape):
            return (rng.integers(-127,128,size=shape)/16).astype(dtype)
        for shape in ((2,3,11,17),(3,1,1),(1,3,1,17)):
            values(shape)
        for side in (5,7):
            x = values((1,2,10,13))
            w = values((4,1,side,side))
            if dtype!=np.float16:
                continue
            # Multiples of 1/16 have products and sums exactly
            # representable in float64 for the sizes in this check.
            patches = np.lib.stride_tricks.sliding_window_view(x.astype(np.float64),
                      (side,side),axis=(2,3)).repeat(2,axis=1)
            products = (patches*w[:,0][None,:,None,None,:,:]).reshape(1,4,11-side,14-side,-1)
            once = products.sum(axis=-1).astype(dtype)
            each = np.zeros(once.shape,dtype=dtype)
            separate = np.zeros_like(each)
            for tap in range(side*side):
                each = (each.astype(np.float64)+products[...,tap]).astype(dtype)
                separate = (separate+products[...,tap].astype(dtype)).astype(dtype)
            model = graph([node('Conv',['x','w'],group=2,kernel_shape=[side,side])],
                          [init('w',w)],[('x',10,x.shape)],[('y',10,once.shape)])
            pair = board.sessions(model)
            cpu = pair[0].run(None,{'x':x})[0]
            vip = board.compare(f'FP16 {side}x{side} single rounding',pair,{'x':x},oracle=once)
            print(f'ORT {ort.__version__} CPU mismatches for one rounding={np.count_nonzero(cpu!=once)} '
                  f'per-FMA rounding={np.count_nonzero(cpu!=each)} '
                  f'per-multiply and per-add rounding={np.count_nonzero(cpu!=separate)}')
            if not np.array_equal(vip,once):
                raise AssertionError('VIP result failed the FP64 reference')


if __name__=='__main__':
    check(run)
