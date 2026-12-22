# SPDX-License-Identifier: GPL-2.0-or-later
"""Cross-check the decoded layers with ONNX Runtime's CPU ConvInteger.

The network construction here does not call the NumPy forward functions.
All intermediates are local. No model or sample is distributed with the test.
"""
import numpy as np
import onnx
from onnx import helper as oh, numpy_helper as arrays, TensorProto as T
import onnxruntime as ort


class Network:
    def __init__(self, layers):
        self.layers = layers
        self.nodes = []
        self.constants = []
        self.layers_used = []
        self.intermediates = {}

    def const(self, value, dtype):
        name = f"init{len(self.constants)}"
        self.constants.append(arrays.from_array(np.asarray(value,dtype=dtype), name))
        return name

    def op(self, kind, *inputs, count=1, **attributes):
        outputs = [f"op{len(self.nodes)}_{i}" for i in range(count)]
        self.nodes.append(oh.make_node(kind, list(inputs), outputs, **attributes))
        return outputs[0] if count == 1 else outputs

    def reshape(self, x, *dims):
        return self.op("Reshape", x, self.const([0,*dims],np.int64))

    def conv(self, x, index):
        layer = self.layers[index]
        self.layers_used.append(index)
        w = self.const(layer.weights + layer.wzero, np.uint8)
        bias = self.const(layer.bias.reshape(1,-1,1,1),np.int32)
        acc = self.op("ConvInteger",x,w,self.const(layer.xzero,np.uint8),self.const(layer.wzero,np.uint8),
                      group=len(layer.weights) if layer.depthwise else 1,
                      strides=[layer.stride]*2,pads=[layer.pad]*4)
        x = self.op("Cast",self.op("Add",acc,bias),to=T.DOUBLE)
        x = self.op("Round",self.op("Mul",x,self.const(layer.factor,np.float64)))
        x = self.op("Add",x,self.const(layer.yzero,np.float64))
        x = self.op("Clip",x,self.const(0,np.float64),self.const(255,np.float64))
        x = self.op("Cast",x,to=T.UINT8)
        if layer.pool:
            x = self.op("MaxPool",x,kernel_shape=[2,2],strides=[2,2])
        self.intermediates[index] = x
        return x

    def session(self, output, shape, classes):
        assert sorted(self.layers_used) == list(range(len(self.layers)))
        graph = oh.make_graph(self.nodes,"DecodedVPMN",
                              [oh.make_tensor_value_info("x",T.UINT8,["batch",*shape])],
                              [oh.make_tensor_value_info(output,T.UINT8,["batch",classes])],
                              self.constants)
        model = oh.make_model(graph, ir_version=9, opset_imports=[oh.make_opsetid("",13)])
        model = onnx.shape_inference.infer_shapes(model)
        shapes = {info.name:info for info in model.graph.value_info}
        for index in range(len(self.layers)):
            value = self.intermediates[index]
            model.graph.output.append(shapes[value])
        onnx.checker.check_model(model)
        options = ort.SessionOptions()
        options.intra_op_num_threads = 1
        options.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
        return ort.InferenceSession(model.SerializeToString(), options, providers=["CPUExecutionProvider"])

    def lenet(self):
        x = self.conv(self.conv("x",0),1)
        x = self.conv(self.reshape(x,8,10,10),2)
        x = self.conv(self.reshape(x,5,10,10),3)
        return self.session(self.op("Flatten",x),(1,28,28),10)

    def shuffle(self):
        x = self.conv("x",0)
        cursor = 1
        for channels, side, blocks in [(58,56,4),(116,28,8),(232,14,4)]:
            for block in range(blocks):
                if block == 0:
                    left = self.conv(self.conv(x,cursor),cursor+1)
                    right = x
                    cursor += 2
                else:
                    left,right = self.op("Split",x,axis=1,count=2)
                for _ in range(3):
                    right = self.conv(right,cursor)
                    cursor += 1
                if cursor == 26:
                    left = self.conv(left,26)
                x = self.op("Concat",left,right,axis=1)
                if cursor == 26:
                    x = self.conv(self.reshape(x,2,channels,side*side),27)
                    cursor += 2
                x = self.reshape(x,2,channels,side,side)
                x = self.op("Transpose",x,perm=[0,2,1,3,4])
                x = self.reshape(x,2*channels,side,side)
        assert cursor == 57
        x = self.conv(self.conv(x,57),58)
        x = self.conv(self.reshape(x,16,8,8),59)
        return self.session(self.op("Flatten",x),(3,224,224),2)
