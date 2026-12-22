# SPDX-License-Identifier: GPL-2.0-or-later
"""Wrap a VIP9000 VPMN file in one ONNX Runtime EPContext node."""
import argparse
import hashlib
import math
from pathlib import Path
import struct

from run_qconv import NAME
from run_tiles import b, u
from vip_test import graph

# VIPLite code -> ONNX element type and element width.
FORMATS = {0: (1, 4), 1: (10, 2), 2: (2, 1), 3: (3, 1), 4: (4, 2), 5: (5, 2),
           7: (16, 2), 8: (6, 4), 9: (12, 4), 10: (7, 8), 11: (13, 8),
           12: (11, 8), 16: (9, 1)}


def describe(blob):
    if not 592 <= len(blob) <= 6 << 20:
        raise ValueError("NBG length out of bounds")
    magic, version, cid = struct.unpack_from("<4sII", blob)
    if magic != b"VPMN" or cid != 0x1000003b or version not in (0x1001e, 0x10020):
        raise ValueError("Expected a V3 model for VIP9000 CID 0x1000003b")
    count = 34 if version == 0x10020 else 27
    fixed = 376 + 8*count
    if len(blob) < fixed:
        raise ValueError("Truncated VPMN header")
    directory = [struct.unpack_from("<2I", blob, 376+8*i) for i in range(count)]
    end = fixed
    for start, length in sorted(directory):
        if not length:
            continue
        if start < end or start%4 or start+length > len(blob):
            raise ValueError("Invalid VPMN section")
        end = start + length
    ports = ([], [])
    for direction, n in enumerate(struct.unpack_from("<2I", blob, 84)):
        start, size = directory[direction]
        if not 1 <= n <= 16 or size != n*116:
            raise ValueError("Invalid VPMN tensor count")
        total = 0
        for i in range(n):
            desc = struct.unpack_from("<8I", blob, start+116*i)
            rank, kind = desc[0], desc[7]
            if rank not in range(1, 7) or kind not in FORMATS:
                raise ValueError("Unsupported VPMN tensor type or rank")
            shape = tuple(reversed(desc[1:rank+1]))
            onnx_type, width = FORMATS[kind]
            total += (width*math.prod(shape)+255) & ~255
            capacity = (2 << 20, 9 << 20)[direction] if len(blob) > (2 << 20) else 262144
            if not all(shape) or total > capacity:
                raise ValueError("VPMN tensor does not fit the device window")
            name = ("input" if not direction else "output") + str(i)
            ports[direction].append((name, onnx_type, shape))
    return ports


def context_node(inputs, outputs, payload, source=NAME, embed=1):
    attrs = {"source": source, "embed_mode": embed, "main_context": 1,
             "partition_name": "vip9000", "ep_cache_context": payload}
    node = b"".join(b(1, x[0]) for x in inputs) + b"".join(b(2, y[0]) for y in outputs)
    node += b(3, "vip9000") + b(4, "EPContext") + b(7, "com.microsoft")
    for key, value in attrs.items():
        encoded = u(20, 2)+u(3, value) if isinstance(value, int) else u(20, 3)+b(4, value)
        node += b(5, b(1, key)+encoded)
    return b(1, node)


def wrap(blob, source=NAME):
    inputs, outputs = describe(blob)
    payload = b"VIPNBG01" + struct.pack("<I", len(blob)) + blob
    return graph([context_node(inputs, outputs, payload, source)], [], inputs, outputs, ms=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("model", type=Path)
    cli.add_argument("onnx", type=Path)
    args = cli.parse_args()
    if args.model.resolve() == args.onnx.resolve():
        cli.error("The destination must be a separate ONNX file")
    blob = args.model.read_bytes()
    serialized = wrap(blob)
    for ports in describe(blob):
        for name, kind, shape in ports:
            print(f"{name} ONNX type={kind} shape={shape}")
    print("Original VPMN SHA-256", hashlib.sha256(blob).hexdigest())
    args.onnx.write_bytes(serialized)
    print(f"Wrote {len(serialized)} bytes. The original model needs driver approval at execution time.")


if __name__ == "__main__":
    main()
