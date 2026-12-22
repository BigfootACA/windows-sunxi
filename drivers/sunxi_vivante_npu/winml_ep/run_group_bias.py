# SPDX-License-Identifier: GPL-2.0-or-later
"""Isolate grouped FP16 CPU-EP bias handling against the NPU and an exact oracle."""
import numpy as np
import onnxruntime as ort
from run_float_conv import expected
from vip_test import graph, node, init, check


def run(board):
    groups = 2
    stride, dilation, pads = [1,2], [2,1], [1,1,2,0]
    print("ONNX Runtime", ort.__version__)
    for kind,dtype in [(10,np.float16),(1,np.float32)]:
        for runtime in (True,False):
            x = (np.arange(6*9*11).reshape(1,6,9,11)%7-3).astype(dtype)
            w = np.zeros((4,3,3,3),dtype=dtype)
            b = np.array([1,-2,4,-8],dtype=dtype)
            conv = node("Conv",["x","w","b"],group=groups,kernel_shape=[3,3],
                        strides=stride,dilations=dilation,pads=pads)
            inputs = [("x",kind,["N",6,"H","W"])]
            if runtime:
                inputs.extend([("b",kind,[4]),("w",kind,list(w.shape))])
            model = graph([conv],[] if runtime else [init("w",w),init("b",b)],
                          inputs,[("y",kind,["N",4,"OH","OW"])])
            pair = board.sessions(model)
            for active in ([False,True] if runtime else [False]):
                if active:
                    w[:,1,1,1] = [1,2,-1,1]
                feed = {"x":x}
                if runtime:
                    feed.update(w=w,b=b)
                tag = f"{dtype.__name__} runtime={runtime} weights={int(active)}"
                ref = expected(x,w,b,groups,stride,dilation,pads)
                actual = board.compare(tag,pair,feed,oracle=ref)
                cpu = pair[0].run(None,feed)[0]
                print(tag,"CPU",cpu[0,:,0,0].tolist(),"VIP",actual[0,:,0,0].tolist(),
                      "reference",ref[0,:,0,0].tolist())
                if not np.array_equal(cpu,ref):
                    if kind != 10:
                        raise AssertionError("Unexpected FP32 CPU discrepancy")
                    repeated = expected(x,w,np.tile(b[:2],2),groups,stride,dilation,pads)
                    np.testing.assert_array_equal(cpu,repeated)
                    print("CPU matches repeated first group bias on every element")


if __name__ == '__main__':
    check(run)
