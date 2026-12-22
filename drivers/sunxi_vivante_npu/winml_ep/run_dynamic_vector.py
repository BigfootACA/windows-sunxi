# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise symbolic vector operations on the installed Windows driver."""
from concurrent.futures import ThreadPoolExecutor
import numpy as np
from vip_test import check, graph, init, node


def reject(board, pair, feed):
    before = board.stats()
    try:
        pair[1].run(None, feed)
    except Exception as error:
        if 'VIP9000' not in str(error):
            raise
    else:
        raise AssertionError("Invalid dimensions were accepted")
    if board.stats() != before:
        raise AssertionError("Invalid shape reached hardware")
    print('PASS rejected before hardware', [a.shape for a in feed.values()])


def run(board):
    rng = np.random.default_rng(2701)
    board.npu.log_severity_level = 4
    dims = ['N', 'C', 'H', 'W']
    out = ['B', 'D', 'Y', 'X']
    for dtype,kind in ((np.float32,1),(np.float16,10)):
        tag = dtype.__name__
        def data(*shape):
            return (rng.integers(-32,33,size=shape)/8).astype(dtype)

        for op,calc in [('Add',np.add),('Sub',np.subtract),('Mul',np.multiply)]:
            pair = board.sessions(graph([node(op,['x','b'])],[],
                [('b',kind,['M','E','R','S']),('x',kind,dims)],[('y',kind,out)]))
            for a,b in [((2,3,4,11),(1,3,1,1)), ((1,1,1,7),(4,2,3,7)),
                        ((1,2,1,17),(2,1,19,1))]:
                x,w = data(*a), data(*b)
                board.compare(tag+' '+op, pair, {'x':x,'b':w}, oracle=calc(x,w))
            reject(board,pair,{'x':data(1,2,3,5),'b':data(1,3,3,5)})
            # Each input is small but their broadcast result exceeds 64 MiB.
            reject(board,pair,{'x':data(64,1,100,1),'b':data(1,64,1,100)})
            x,w = data(1,2,3,4),data(1,1,1,4)
            board.compare(tag+' '+op+' recovery',pair,{'x':x,'b':w},oracle=calc(x,w))
            if op == 'Add':
                inputs = [(data(1,2,i,5),data(i,1,1,1)) for i in (1,2,3,4)]
                before = board.stats()
                with ThreadPoolExecutor(max_workers=4) as pool:
                    futures = [pool.submit(pair[1].run,None,{'x':x,'b':w}) for x,w in inputs]
                    for future,(x,w) in zip(futures,inputs):
                        np.testing.assert_array_equal(future.result()[0],x+w)
                after = board.stats()
                if after[0]!=before[0] or after[3]!=before[3] or after[2]-before[2]<8 or after[1]-before[1]!=after[2]-before[2]:
                    raise AssertionError('Concurrent submissions were not retired')
                print('PASS four concurrent shapes on one session',tag)
        bias = data(1,3,1,1)
        pair = board.sessions(graph([node('Sub',['bias','x'])],[init('bias',bias)],
                              [('x',kind,['N',3,'H','W'])],[('y',kind,['N',3,'H','W'])]))
        for shape in [(1,3,1,1),(2,3,5,13)]:
            x = data(*shape)
            board.compare(tag+' reversed Sub',pair,{'x':x},oracle=bias-x)
        constants = [init('bias',bias),init('low',dtype(-1.5)),init('high',dtype(2.25))]
        ops = [node('Add',['bias','x'],'z'),node('Clip',['z','low','high'],'v'),
               node('Relu',['v'],'a'),node('Flatten',['a'],axis=1)]
        pair = board.sessions(graph(ops,constants,[('x',kind,['N',3,'H','W'])],[('y',kind,['N','L'])]))
        for n,h,w in [(1,3,3),(2,5,7),(3,13,15)]:
            x = data(n,3,h,w)
            answer = np.clip(x+bias,0,2.25).reshape(n,-1)
            board.compare(tag+' bias/Clip/Relu/Flatten',pair,{'x':x},minimum=6,oracle=answer)

        pair = board.sessions(graph([node('Relu',['x'],'v'),node('Reshape',['v','shape'])],
                              [init('shape',np.array([0,-1],np.int64))],[('x',kind,dims)],[('y',kind,['N','L'])]))
        for shape in [(1,2,3,5),(3,1,7,11)]:
            x = data(*shape)
            board.compare(tag+' Reshape 0,-1',pair,{'x':x},oracle=np.maximum(x,0).reshape(shape[0],-1))

        pair = board.sessions(graph([node('MaxPool',['x'],kernel_shape=[3,2],strides=[2,1])],[],
                                    [('x',kind,dims)],[('y',kind,['N','C','Y','X'])]))
        for shape in [(2,3,11,5),(1,1,3,2)]:
            x = data(*shape)
            answer = np.lib.stride_tricks.sliding_window_view(x,(3,2),axis=(2,3))[:,:,::2].max(axis=(-1,-2))
            board.compare(tag+' dynamic MaxPool',pair,{'x':x},oracle=answer)
        reject(board,pair,{'x':data(1,2,2,2)})
        reject(board,pair,{'x':data(1,1,4097,2)})
        x = data(2,4,7,11)
        board.compare(tag+' MaxPool recovery',pair,{'x':x})


if __name__ == '__main__':
    check(run)
