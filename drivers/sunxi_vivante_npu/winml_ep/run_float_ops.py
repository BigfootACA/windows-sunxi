# SPDX-License-Identifier: GPL-2.0-or-later
"""Check unfused FP16 and FP32 vector paths against exact dyadic inputs."""
import numpy as np
from vip_test import check, graph, init, node


def run(board):
    rng = np.random.default_rng(2601)
    for dtype,code in ((np.float32,1),(np.float16,10)):
        def sample(shape):
            return (rng.integers(-127,128,size=shape)/16).astype(dtype)
        shape = (2,3,11,17)
        tag = dtype.__name__
        x = sample(shape)
        bias = sample((3,1,1))
        y = sample((1,3,1,17))
        for op in ('Add','Sub','Mul'):
            for constant in (False,True):
                b = bias if constant else y
                args = [('x',code,x.shape)]
                feed = {'x':x}
                if not constant:
                    # Runtime graph input order differs from the operand order.
                    args.insert(0,('b',code,b.shape))
                    feed['b'] = b
                constants = [init('b',b)] if constant else []
                inputs = ['b','x'] if op in ('Add','Mul') and constant else ['x','b']
                model = graph([node(op,inputs)],constants,args,[('y',code,x.shape)])
                sessions = board.sessions(model)
                exact = {'Add':np.add,'Sub':np.subtract,'Mul':np.multiply}[op](x,b).astype(dtype)
                board.compare(f'{tag} {op} constant={constant}',sessions,feed,oracle=exact)
        model = graph([node('Mul',['x','x'])],[],[('x',code,x.shape)],[('y',code,x.shape)])
        board.compare(f'{tag} Mul repeated input',board.sessions(model),{'x':x},oracle=x*x)
        model = graph([node('Relu',['x'])],[],[('x',code,x.shape)],[('y',code,x.shape)])
        board.compare(f'{tag} Relu',board.sessions(model),{'x':x},oracle=np.maximum(x,0))
        constants = [init('lo',dtype(-1.5)),init('hi',dtype(3.25))]
        model = graph([node('Clip',['x','lo','hi'])],constants,[('x',code,x.shape)],
                      [('y',code,x.shape)])
        board.compare(f'{tag} Clip',board.sessions(model),{'x':x},oracle=np.clip(x,-1.5,3.25))
        for h,w in [(2,2),(3,3),(2,5)]:
            img = -np.abs(x)-dtype(1)
            img.flat[:8] = [1.,1.0009765625,-1.,-1.0009765625,127.,128.,0.,-0.]
            pad = [1,0,0,1]
            stride = [2,3]
            tiles = np.lib.stride_tricks.sliding_window_view(
                np.pad(img,((0,0),(0,0),(1,0),(0,1)),constant_values=-np.inf),
                (h,w),axis=(2,3))
            ref = tiles[:,:,::2,::3].max(axis=(-2,-1))
            op = node('MaxPool',['x'],kernel_shape=[h,w],strides=stride,pads=pad)
            model = graph([op],[],[('x',code,img.shape)],[('y',code,ref.shape)])
            board.compare(f'{tag} MaxPool {h}x{w}',board.sessions(model),{'x':img},oracle=ref)
        flat = np.maximum(x,0).reshape(6,-1)
        model = graph([node('Relu',['x'],'z'),node('Flatten',['z'],axis=-2)],[],
                      [('x',code,x.shape)],[('y',code,flat.shape)])
        board.compare(f'{tag} Relu Flatten',board.sessions(model),{'x':x},oracle=flat)
        for side in [5,7]:
            img = sample((1,2,10,13))
            wgt = sample((4,1,side,side))
            patches = np.lib.stride_tricks.sliding_window_view(img,(side,side),axis=(2,3))
            ref = np.einsum('nchwkl,cokl->ncohw',patches.astype(np.float64),
                            wgt.astype(np.float64).reshape(2,2,side,side))
            ref = ref.reshape(1,4,11-side,14-side).astype(dtype)
            model = graph([node('Conv',['x','w'],group=2,kernel_shape=[side,side])],
                          [init('w',wgt)],[('x',code,img.shape)],[('y',code,ref.shape)])
            board.compare(f'{tag} Conv {side}x{side}',board.sessions(model),{'x':img},oracle=ref)


if __name__ == '__main__':
    check(run)
