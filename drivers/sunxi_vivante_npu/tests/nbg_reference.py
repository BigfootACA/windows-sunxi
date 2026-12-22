# SPDX-License-Identifier: GPL-2.0-or-later
"""Host numerical reference for two fixed A733 V3 networks.

This reconstructs the *logical* layers of the pinned files. It neither
submits NPU commands nor attempts to load an arbitrary graph. It has no
dependency on the miniport, EP, board output or an SDK runtime.
"""
import argparse
from dataclasses import dataclass
import hashlib
import os
from pathlib import Path
import struct

os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")
import numpy as np

SHUFFLE = "fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f"
LENET = "e5ecb51bdbea030e3a2c21af7f03df702b0e89e55b15fb9115a054382077136b"
SAMPLE = "d38c22c2007db314572c9ddfeb513a9f3d11ec99e8deec0f65bc91481502f1b9"
DIGITS = "e28541ffdcec49ebb5f8a5a0e8c7009302dfa2c992a0abf5cd3168dda55858c8"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def require(condition, message):
    if not condition:
        raise ValueError(message)


class Reader:
    """LSB-first interleaved two-lane stream with a record-specific codebook."""

    def __init__(self, data, length):
        self.data = data
        self.end = length
        self.pos = 0
        require(0 < length <= len(data) * 8, "Invalid coefficient bit count")

    def take(self, n):
        if not n:
            return 0
        if self.pos+n > self.end:
            raise ValueError("Truncated coefficient code")
        byte, shift = divmod(self.pos, 8)
        word = self.data[byte]
        if shift + n > 8:
            word |= self.data[byte+1] << 8
        self.pos += n
        return (word >> shift) & ((1 << n)-1)

    def read(self, widths, repeats):
        # The low bit for codebook slots 0, 1 and 5 is stored in
        # their tags. Extension bits follow the next pair of tags.
        pairs = []
        result = []
        tags = {0:0, 4:0, 1:1, 5:1, 7:2, 3:3, 6:4, 10:5, 26:5, 18:6, 2:7}
        while self.pos < self.end:
            pair = [self.take(3), self.take(3)]
            if pairs:
                for i, tag in enumerate(pairs[-1]):
                    if tag == 2:
                        pairs[-1][i] += self.take(2) << 3
            pairs.append(pair)
            if len(pairs) < 3:
                continue
            for tag in pairs.pop(0):
                slot = tags[tag]
                width = widths[slot]
                if width == 8:
                    require(bool(repeats), "Run code without a table")
                    count = (len(repeats)-1).bit_length()
                elif width == 7 and repeats:
                    count = 8
                else:
                    count = max(width, 1)
                if slot in (0, 1, 5):
                    value = (self.take(count-1) << 1) | int(tag in (4, 5, 26))
                else:
                    value = self.take(count)
                if repeats and width in (0, 8):
                    run = value if width == 0 else repeats[value]
                    result.extend([0]*(run+1))
                elif repeats and width == 7:
                    result.append(value if value < 128 else value-256)
                else:
                    magnitude = (1 << (width-1)) + (value >> 1) if width else 0
                    if value & 1:
                        magnitude = -magnitude if repeats else -magnitude-1
                    result.append(magnitude)
        require(len(result) >= 2, "Missing stream kernel count")
        kernels = (result[0] & 255) | ((result[1] & 255) << 8)
        return kernels, np.array(result[2:], dtype=np.int32)


@dataclass
class Layer:
    weights: np.ndarray
    bias: np.ndarray
    factor: float
    xzero: int
    wzero: int
    yzero: int
    stride: int
    pad: int
    pool: bool
    depthwise: bool


def read_layer(record, desc, identity=False):
    header = struct.unpack_from("<16I", record)
    require(header[0] & 255 == 16, "Unexpected coefficient mode")
    widths = tuple((header[5] >> (i*4)) & 15 for i in range(8))
    run_mode = header[0] >> 24
    run_count = ((header[0] >> 8) & 255) - 2 if run_mode else 0
    require(run_mode in (0,1) and run_count in (0,2,4,8), "Unknown run length codebook")
    repeats = record[4:4+run_count]
    count = desc[4] & 16383
    depthwise = bool(desc[22] & (1 << 17))
    depth = (desc[0] >> 6) & 16383
    side = 1 if identity else (desc[0] >> 2) & 15
    require(identity or side == (desc[8] >> 12) & 15, "Expected a square kernel")
    group_size = (desc[0] >> 20) & 127
    taps = depth * side * side
    block = 9 - ((header[0] >> 16) & 255)
    require(block > 0 and taps and group_size, "Invalid filter geometry")
    padded = ((taps + block - 1) // block) * block
    if depthwise:
        block = padded
    xz = (desc[15] >> 2) & 255
    wz = desc[22] & 255
    yz = (desc[22] >> 8) & 255
    end = 64
    cores = []
    for bits in header[7:15]:
        if not bits:
            continue
        span = ((bits+511)//512)*64
        data = record[end:end+span]
        end += span
        n, codes = Reader(data, bits).read(widths, repeats)
        require(n > 0 and n*padded <= codes.size <= n*padded+1, "Unexpected stream length")
        require(not np.any(codes[n*padded:]), "Nonzero final weight code")
        groups = []
        for first in range(0, n, group_size):
            size = min(n-first, group_size)
            group = codes[first*padded:(first+size)*padded].reshape(-1,size,block)
            dense = group.transpose(1,0,2).reshape(size,padded)
            require(not np.any(dense[:,taps:]), "Unexpected kernel padding")
            # Codes carry byte differences relative to the filter zero.
            groups.append(((dense[:,:taps] + wz) % 256) - wz)
        cores.append(groups)
    weights = []
    for g in range(max(map(len, cores))):
        batches = [core[g] for core in cores if g < len(core)]
        if depthwise:
            # Depthwise channels are striped in reverse core order.
            for r in range(max(map(len, batches))):
                weights.extend(batch[r] for batch in reversed(batches) if r < len(batch))
        else:
            for batch in batches:
                weights.extend(batch)
    require(len(weights) == count and len(record)-end == ((4*count+63)//64)*64,
            "Wrong number of filters or bias words")
    w = np.stack(weights)
    packed = np.frombuffer(record, dtype="<i4", count=count, offset=end).astype(np.int64)
    bias = packed - (128-xz)*w.sum(axis=1, dtype=np.int64)
    factor_bits = ((desc[2] >> 26) & 1) | (((desc[15] >> 22) & 63) << 1)
    factor_bits |= (desc[17] >> 24) << 7 | ((desc[22] >> 18) & 255) << 15
    factor_bits |= (desc[2] >> 27) << 23 | ((desc[15] >> 28) & 7) << 28
    scale = struct.unpack("<f", struct.pack("<I", factor_bits))[0]
    require(0 < scale < float("inf"), "Invalid scale")
    # These V3 ShuffleNet descriptors use word 20 bit 30 for decimation.
    # LeNet's max pool explicitly sets word 0 bits 27..28 to 1 instead.
    stride = 2 if desc[20] & (1 << 30) else 1
    mode = (desc[0] >> 27) & 3
    require(mode in (0, 1) and (not mode or stride == 1), "Unsupported reduction")
    if not identity:
        width = (desc[3] >> 6) & 8191
        require(width // (2 if mode else stride) == (desc[17] & 65535), "Inconsistent output stride")
    pad = 1 if (desc[2] & 63) == 63 else 0
    require((desc[2] & 63) in (0,63), "Unsupported origin")
    return Layer(w.reshape(count,depth,side,side), bias, scale, xz, wz, yz, stride, pad, bool(mode), depthwise)


def load_model(blob):
    identity = digest(blob)
    require(identity in (SHUFFLE, LENET), "No reconstructed network for this SHA-256")
    def table(i):
        start, size = struct.unpack_from("<2I",blob,376+8*i)
        return blob[start:start+size]
    descriptors, patches, index, constants = (table(i) for i in (6,9,22,23))
    layers = {}
    for op in struct.iter_unpack("<8I",table(3)):
        kind, number, _, _, start, length, _, _ = op
        if kind != 2:
            continue
        for j in range(start+1, start+length):
            _, field, src, k = struct.unpack_from("<4I",patches,40*j)
            if src != 5 or field != 20 or k in layers:
                continue
            offset, size = struct.unpack_from("<2I",index,8*k)
            desc = struct.unpack_from("<48I",descriptors,192*number)
            layers[k] = read_layer(constants[offset:offset+size],desc,
                                   identity == SHUFFLE and k in (26,27))
    require(set(layers) == set(range(60 if identity == SHUFFLE else 4)), "Unexpected layer table")
    return [layers[i] for i in range(len(layers))]


def apply(layer, data):
    # Float64 exactly represents these bounded integer sums. Requantize
    # only once, using the binary32 scale stored in the file.
    offset = data.astype(np.float64) - layer.xzero
    w = layer.weights.astype(np.float64)
    n, c, h, width = offset.shape
    outputs, depth, side, _ = w.shape
    if layer.pad:
        offset = np.pad(offset, ((0,0),(0,0),(1,1),(1,1)))
    windows = np.lib.stride_tricks.sliding_window_view(offset, (side,side), axis=(2,3))
    windows = windows[:,:,::layer.stride,::layer.stride]
    rows, cols = windows.shape[2:4]
    if layer.depthwise:
        require(c == outputs and depth == 1, "Depthwise interface mismatch")
        sums = np.einsum("nchwkl,ckl->nchw",windows,w[:,0])
    else:
        require(c == depth, "Input channel mismatch")
        a = windows.transpose(0,2,3,1,4,5).reshape(n*rows*cols,-1)
        sums = (a @ w.reshape(outputs,-1).T).reshape(n,rows,cols,outputs).transpose(0,3,1,2)
    sums += layer.bias[None,:,None,None]
    result = np.clip(np.rint(sums*layer.factor) + layer.yzero,0,255).astype(np.uint8)
    if layer.pool:
        result = result.reshape(n,outputs,rows//2,2,cols//2,2).max(axis=(3,5))
    return result


def shuffle(layers, x, fn=apply):
    # Combine repeated slice operations into their logical NCHW layers.
    # Each stage starts with two branches and interleaves their channels.
    def mix(a,b):
        return np.stack((a,b), axis=2).reshape(a.shape[0],-1,*a.shape[2:])
    def branch(data, index):
        for i in range(index,index+3):
            data = fn(layers[i],data)
        return data
    x = fn(layers[0],x)
    for k, blocks in [(1, (6,9,12)), (15, (20,23,28,31,34,37,40)), (43, (48,51,54))]:
        left = fn(layers[k+1], fn(layers[k],x))
        x = mix(left,branch(x,k+2))
        for index in blocks:
            left,right = np.split(x,2,axis=1)
            right = branch(right,index)
            if index == 23:
                # Two scalar conversion filters rescale concatenated data.
                left = fn(layers[26],left)
                x = mix(left,right)
                n,c,h,w = x.shape
                x = fn(layers[27],x.reshape(n,2,c//2,h*w)).reshape(n,c,h,w)
            else:
                x = mix(left,right)
    x = fn(layers[58],fn(layers[57],x))
    return fn(layers[59],x.reshape(x.shape[0],16,8,8)).reshape(x.shape[0],2)


def lenet(layers, x, fn=apply):
    # Stop before the stream processor's softmax. Only class scores
    # before softmax are compared here, not binary16 probabilities.
    x = fn(layers[1],fn(layers[0],x))
    x = fn(layers[2],x.reshape(len(x),8,10,10))
    x = fn(layers[3],x.reshape(len(x),5,10,10))
    return x.reshape(len(x),10)


def shuffle_cases(sample):
    """One vendor example and deterministic extra inputs for later board tests."""
    require(len(sample) == 150528 and digest(sample) == SAMPLE, "Unexpected SDK example")
    x = np.frombuffer(sample,dtype=np.uint8).reshape(1,3,224,224)
    yield "sdk", x
    for level in (0, 32, 96, 127, 128, 192, 224, 254, 255):
        yield f"level-{level}", np.full_like(x,level)
    yield "horizontal-flip", x[:,:,:,::-1].copy()
    yield "vertical-flip", x[:,:,::-1,:].copy()
    yield "channel-reverse", x[:,::-1].copy()
    yield "negative", 255-x
    yield "ramp", np.arange(x.size,dtype=np.uint8).reshape(x.shape)
    yield "checker", np.broadcast_to(((np.indices((224,224)).sum(0) & 1)*255).astype(np.uint8),x.shape).copy()


def evaluate(layers, forward, x, session):
    if session is None:
        return forward(layers,x), 0
    # The CPU EP uses ConvInteger, explicit bias and rounding, and
    # Concat/Reshape/Transpose for shuffling. Check every intermediate.
    expected = session.run(None, {"x":x})
    positions = {id(layer):index for index,layer in enumerate(layers)}
    compared = 0

    def checked(layer, data):
        nonlocal compared
        index = positions[id(layer)]
        result = apply(layer,data)
        check = result
        if forward is shuffle and index == 27:
            # The CPU EP applies a uniform conversion before channel
            # interleaving. Restore that channel order for comparison.
            check = result.reshape(len(x),116,2,784).transpose(0,2,1,3)
        np.testing.assert_array_equal(check,expected[1+index],err_msg=f"Coefficient set {index}")
        compared += check.size
        return result

    y = forward(layers,x,checked)
    np.testing.assert_array_equal(y,expected[0])
    return y, compared


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("fixtures", type=Path)
    cli.add_argument("--cross-check", action="store_true", help="Also execute reconstructed ONNX CPU graphs")
    cli.add_argument("--save", type=Path, help="Directory for raw references and the input hash manifest")
    args = cli.parse_args()
    if args.cross_check:
        from nbg_reference_ort import Network
    source = (args.fixtures/"shuffle3.nb").read_bytes()
    require(digest(source) == SHUFFLE, "Wrong ShuffleNetV2 model")
    sample = (args.fixtures/"shuffle3.dat").read_bytes()
    layers = load_model(source)
    session = Network(layers).shuffle() if args.cross_check else None
    results = {}
    turns = 0
    for name,x in shuffle_cases(sample):
        y, checked = evaluate(layers,shuffle,x,session)
        turns += checked
        results[name] = {"input_sha256":digest(x.tobytes()), "output":y.ravel().tolist()}
        print(f"ShuffleNetV2 {name} input={digest(x.tobytes())} output={y.tobytes().hex()}")
    require(len({tuple(case["output"]) for case in results.values()}) > 2,
            "Reference corpus failed to exercise distinct output scores")
    print(f"PASS ShuffleNetV2 {len(results)} inputs, 60 coefficient sets, {turns} intermediate bytes cross-checked")
    digits_path = args.fixtures/"digits.dat"
    if digits_path.is_file() and (args.fixtures/"l3.nb").is_file():
        data = digits_path.read_bytes()
        require(digest(data) == DIGITS, "Unexpected MNIST subset")
        digits = np.frombuffer(data,dtype=np.uint8).reshape(100,785)
        blob = (args.fixtures/"l3.nb").read_bytes()
        require(digest(blob) == LENET, "Wrong LeNet model")
        layers = load_model(blob)
        session = Network(layers).lenet() if args.cross_check else None
        scores, checked = evaluate(layers,lenet,digits[:,1:].reshape(100,1,28,28),session)
        correct = int(np.count_nonzero(scores.argmax(axis=1) == digits[:,0]))
        print(f"PASS LeNet 100 images, {correct} correct, {checked} intermediate bytes cross-checked")
    if args.save:
        import json
        args.save.mkdir(exist_ok=True,parents=True)
        for name,case in results.items():
            (args.save/f"shuffle3-{name}.bin").write_bytes(bytes(case["output"]))
        manifest = {"model_sha256":SHUFFLE,"checked_with_ort":args.cross_check,"cases":results}
        (args.save/"shuffle3.json").write_text(json.dumps(manifest,indent=2)+"\n",encoding="utf-8")


if __name__ == "__main__":
    main()
