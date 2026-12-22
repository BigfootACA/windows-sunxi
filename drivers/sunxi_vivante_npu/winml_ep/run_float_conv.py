# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare FP16/FP32 convolutions on the actual NPU to a CPU reference."""
import numpy as np

from vip_test import graph, init, node, check


def expected(x, weight, bias, groups, stride, dilation, pads):
    n,c,h,w = x.shape
    m,depth,k,_ = weight.shape
    ext = [(k-1)*delta+1 for delta in dilation]
    if isinstance(pads,str):
        extra = [max(0,(d-1)//s*s+e-d) for d,s,e in zip((h,w),stride,ext)]
        first = [(value+(pads=="SAME_LOWER"))//2 for value in extra]
        pads = first + [total-left for total,left in zip(extra,first)]
    x = np.pad(x.astype(np.float64),((0,0),(0,0),(pads[0],pads[2]),(pads[1],pads[3])))
    windows = np.lib.stride_tricks.sliding_window_view(x,ext,axis=(2,3))
    patches = windows[:,:,::stride[0],::stride[1],::dilation[0],::dilation[1]]
    result = []
    for group in range(groups):
        data = patches[:,group*depth:(group+1)*depth]
        filters = weight[group*(m//groups):(group+1)*(m//groups)].astype(np.float64)
        result.append(np.einsum("nchwkl,mckl->nmhw",data,filters))
    return (np.concatenate(result,axis=1)+bias[None,:,None,None]).astype(weight.dtype)


def run(board):
    rng = np.random.default_rng(0x9000)
    for dtype, kind in [(np.float32, 1), (np.float16, 10)]:
        def data(*size):
            return rng.integers(-4,5,size).astype(dtype) / dtype(2)
        for c, m, k, groups, stride, dilation, pads, dynamic_weights in [
                (2,2,3,1,[1,1],[1,1],[1]*4,False),
                (6,4,3,2,[1,2],[2,1],[1,1,2,0],True),
                (3,3,3,3,[2,2],[1,1],"SAME_UPPER",False),
                (17,3,1,1,[2,1],[1,1],[0]*4,True),
                (2,2,3,2,[2,2],[1,1],"SAME_LOWER",True)]:
            w = data(m,c//groups,k,k)
            bias = data(m)
            args = [("x",kind,["N",c,"H","W"])]
            initializers = []
            if dynamic_weights:
                args.extend([("bias",kind,[m]),("w",kind,list(w.shape))])
            else:
                initializers = [init("w",w),init("bias",bias)]
            attr = {"auto_pad":pads} if isinstance(pads,str) else {"pads":pads}
            conv = node("Conv",["x","w","bias"],kernel_shape=[k,k],strides=stride,
                        dilations=dilation,group=groups,**attr)
            model = graph([conv],initializers,args,[("y",kind,["N",m,"OH","OW"])])
            pair = board.sessions(model)
            for n,h,width in [(1,9,11),(2,5,4)]:
                feed = {"x":data(n,c,h,width)}
                if dynamic_weights:
                    feed.update(w=data(*w.shape),bias=data(m))
                reference = expected(feed["x"],feed.get("w",w),feed.get("bias",bias),groups,stride,dilation,pads)
                board.compare(f"{dtype.__name__} {c}->{m} k{k} groups={groups} runtime_weights={dynamic_weights}",
                              pair,feed,oracle=reference)
            if dynamic_weights:
                before = board.stats()
                feed["w"].flat[-1] = np.nan
                try:
                    pair[1].run(None,feed)
                except Exception as exc:
                    if "nonfinite floating convolution" not in str(exc):
                        raise
                else:
                    raise AssertionError("Accepted non-finite filter")
                if board.stats() != before:
                    raise AssertionError("Non-finite input reached hardware")
                feed["w"].fill(0)
                reference = expected(feed["x"],feed["w"],feed["bias"],groups,stride,dilation,pads)
                board.compare("zero weights after rejection",pair,feed,oracle=reference)


if __name__ == "__main__":
    check(run)
