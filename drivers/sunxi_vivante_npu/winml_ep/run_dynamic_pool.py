# SPDX-License-Identifier: GPL-2.0-or-later
"""Check dynamic pooling and runtime reshape on a Windows NPU."""
import numpy as np
from vip_test import check, graph, node
from run_dynamic_vector import reject


def reference(x, op, kernel_shape, strides, pads=None, auto_pad='', dilations=(1,1),
              ceil_mode=0, count_include_pad=0):
    h,w = x.shape[-2:]
    step = np.array(strides)
    span = (np.array(kernel_shape)-1)*dilations+1
    actual = np.array([h,w])
    if auto_pad.startswith('SAME_'):
        out = (actual+step-1)//step
        missing = np.maximum((out-1)*step+span-actual,0)
        before = (missing+int(auto_pad=='SAME_LOWER'))//2
        after = missing-before
    else:
        before = np.array((pads or [0]*4)[:2])
        after = np.array((pads or [0]*4)[2:])
        out = (actual+before+after-span+(step-1)*ceil_mode)//step+1
        out -= ((out-1)*step >= before+actual)*ceil_mode
    result = np.empty((*x.shape[:2],*out),x.dtype)
    for row,col in np.ndindex(*out):
        samples = []
        for yy,xx in np.ndindex(*kernel_shape):
            y0,x0 = (row,col)*step+(yy,xx)*np.array(dilations)-before
            if 0 <= y0 < h and 0 <= x0 < w:
                samples.append(x[:,:,y0,x0])
            elif count_include_pad and y0 < h+after[0] and x0 < w+after[1]:
                samples.append(np.zeros(x.shape[:2]))
        block = np.asarray(samples,dtype=np.float64)
        result[:,:,row,col] = block.mean(axis=0) if op=='AveragePool' else block.max(axis=0)
    return result


def run(board):
    rng = np.random.default_rng(2702)
    shape = ['N','C','H','W']
    out = ['N','C','OH','OW']
    board.npu.log_severity_level = 4
    for dtype,code in [(np.float16,10),(np.float32,1)]:
        def data(*dims):
            return (rng.integers(-31,32,size=dims)/8).astype(dtype)
        for op in ['MaxPool','AveragePool']:
            cases = [dict(kernel_shape=[3,2],strides=[2,3],pads=[1,0,1,1]),
                     dict(kernel_shape=[3,3],strides=[2,2],auto_pad='SAME_UPPER'),
                     dict(kernel_shape=[2,3],strides=[2,2],auto_pad='SAME_LOWER'),
                     dict(kernel_shape=[3,2],strides=[2,3],ceil_mode=1)]
            if op=='AveragePool':
                cases.append(dict(kernel_shape=[2,4],strides=[2,2],pads=[1,2,0,1],count_include_pad=1))
                cases.append(dict(kernel_shape=[7,7],strides=[2,2]))
            else:
                cases.append(dict(kernel_shape=[3,3],strides=[1,2],dilations=[2,2],pads=[1,1,1,1]))
            for i,attrs in enumerate(cases):
                pair = board.sessions(graph([node(op,['x'],**attrs)],[],[('x',code,shape)],[('y',code,out)]))
                for dims in [(1,1,9,8),(2,3,10,11)]:
                    x = data(*dims)
                    answer = reference(x,op,**attrs)
                    board.compare(f'{dtype.__name__} {op} case={i}',pair,{'x':x},oracle=answer)
        for op in ['GlobalAveragePool','GlobalMaxPool']:
            pair = board.sessions(graph([node(op,['x'])],[],[('x',code,shape)],[('y',code,['N','C',1,1])]))
            for dims in [(1,3,1,1),(2,4,13,17),(1,2,33,32)]:
                x = data(*dims)
                fn = np.average if op=='GlobalAveragePool' else np.max
                ref = fn(x.astype(np.float64),axis=(2,3),keepdims=True).astype(dtype)
                board.compare(f'{dtype.__name__} {op}',pair,{'x':x},oracle=ref)
        pair = board.sessions(graph([node('Reshape',['x','shape'],'z'),node('Relu',['z'])],[],
            [('shape',7,[2]),('x',code,shape)],[('y',code,['M','K'])]))
        x = data(2,3,4,5)
        for dims in [[0,-1],[4,30],[6,20],[-1,3]]:
            ref = np.maximum(x,0).reshape([x.shape[i] if not dim else dim for i,dim in enumerate(dims)])
            board.compare(f'{dtype.__name__} runtime Reshape {dims}',pair,
                          {'x':x,'shape':np.array(dims,np.int64)},oracle=ref)
        for dims in [[-1,-1],[3,41],[0,-3],[2**62,4]]:
            reject(board,pair,{'x':x,'shape':np.array(dims,np.int64)})
        board.compare(f'{dtype.__name__} runtime Reshape after rejection',pair,
                      {'x':x,'shape':np.array([12,10],np.int64)})


if __name__ == '__main__':
    check(run)
