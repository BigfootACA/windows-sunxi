# SPDX-License-Identifier: GPL-2.0-or-later
"""Create the three-input Windows ML sample, with no external model data."""
from pathlib import Path


def number(n):
    if n < 128:
        return bytes([n])
    return bytes([128 | (n & 127)]) + number(n >> 7)


def integer(key,n):
    return number(key*8)+number(n)


def field(key,value):
    data = value.encode('ascii') if isinstance(value,str) else value
    return number(key*8+2)+number(len(data))+data


def tensor(name,kind,dims):
    shape = b''.join(field(1,field(2,d) if isinstance(d,str) else integer(1,d)) for d in dims)
    return field(1,name)+field(2,field(1,integer(1,kind)+field(2,shape)))


def node(op,inputs,output,**attrs):
    msg = b''.join(field(1,x) for x in inputs)+field(2,output)+field(3,output)+field(4,op)
    for key,values in attrs.items():
        msg += field(5,field(1,key)+integer(20,7)+b''.join(integer(8,v) for v in values))
    return field(1,msg)


def model():
    g = node('Add',['x','bias'],'z')
    g += node('Relu',['z'],'v')
    g += node('AveragePool',['v'],'avg',kernel_shape=[2,2],strides=[2,2])
    g += node('GlobalMaxPool',['avg'],'maximum')
    g += node('Reshape',['maximum','shape'],'y')
    g += field(2,'VIP9000Dynamic')
    g += field(11,tensor('bias',1,[1,3,1,1]))
    g += field(11,tensor('shape',7,[2]))
    g += field(11,tensor('x',1,['N',3,'H','W']))
    g += field(12,tensor('y',1,['M','K']))
    return integer(1,9)+field(7,g)+field(8,integer(2,13))


if __name__=='__main__':
    Path(__file__).with_name('dynamic.onnx').write_bytes(model())
