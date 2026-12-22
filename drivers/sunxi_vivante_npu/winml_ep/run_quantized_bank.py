# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise banked QLinearMatMul against exact independent integer products."""
from vip_test import graph, init, node, check
from run_qconv import counters
import numpy as np


def run(board):
    if not counters(board.dll).caps & (1 << 17):
        raise RuntimeError("This regression requires bank support")
    rng = np.random.default_rng(2312)
    for rows,depth,cols,signed in [
            (1,3,2,False), (1,17,9,True), (1,1440,17,True), (1,1280,1000,False),
            (33,64,15,False), (257,19,16,True), (9,1440,8,True), (33,16,1,False)]:
        code,dtype,mid = (3,np.int8,0) if signed else (2,np.uint8,128)
        xz,oz = mid+7,mid-9
        w = rng.integers(-6,7,size=(depth,cols),dtype=np.int32)
        bzero = np.full(cols,mid,dtype=dtype)
        scales = np.exp2(-((np.arange(cols,dtype=np.float32)%4)+4))
        constants = [init('as',np.float32(1)),init('az',dtype(xz)),
                     init('b',(w+mid).astype(dtype)),init('bs',scales),init('bz',bzero),
                     init('ys',np.float32(1)),init('yz',dtype(oz))]
        matrix = node('QLinearMatMul',['x','as','az','b','bs','bz','ys','yz'])
        model = graph([matrix],constants,[('x',code,[rows,depth])],[('y',code,[rows,cols])])
        pair = board.sessions(model)
        for iteration in range(2):
            x = rng.integers(-36,37,size=(rows,depth),dtype=np.int32)
            target = np.rint((x@w)*scales)+oz
            expected = np.clip(target,np.iinfo(dtype).min,np.iinfo(dtype).max).astype(dtype)
            before = counters(board.dll)
            minimum = 2*((cols+7)//8)
            board.compare(f'{dtype.__name__} {rows}x{depth}x{cols}',pair,
                          {'x':(x+xz).astype(dtype)},minimum=minimum,oracle=expected)
            end = counters(board.dll)
            if iteration and rows == 1 and (end.completed-before.completed != minimum or
                                            end.submitted-before.submitted != minimum):
                raise RuntimeError('Column banks did not retire exactly once')


if __name__ == '__main__':
    check(run)
