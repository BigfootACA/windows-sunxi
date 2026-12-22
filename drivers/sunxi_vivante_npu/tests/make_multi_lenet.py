# SPDX-License-Identifier: GPL-2.0-or-later
"""Build a multi-port board regression from the reviewed SDK V3 LeNet.

Only duplicates the fixed LeNet branch. The new digest requires a
separate device grant. The SDK model and generated file are not shipped.
"""
import argparse
import hashlib
from pathlib import Path
import struct

ORIGINAL = 'e5ecb51bdbea030e3a2c21af7f03df702b0e89e55b15fb9115a054382077136b'


def compose(model, branches=2):
    if hashlib.sha256(model).hexdigest() != ORIGINAL or not 2 <= branches <= 16:
        raise ValueError('Expected reviewed V3 LeNet and 2 to 16 branches')
    header = bytearray(model[:920])
    struct.pack_into('<4I', header, 76, 5*branches, 1+9*branches, branches, branches)

    def section(i):
        start, size = struct.unpack_from('<2I', model, 376+8*i)
        return model[start:start+size]

    tables = [bytearray() for _ in range(34)]
    # The initial setup occurs once. Branches share immutable constants
    # and run sequentially using the same scratch space. Every NN/SP
    # descriptor and constant remains exactly as in the original model.
    for i in (20, 22, 23):
        tables[i] += section(i)
    for i, length in ((3, 32), (9, 40), (26, 8)):
        tables[i] += section(i)[:length]
    # Select the existing non-final trigger from the preceding SP op
    # at branch boundaries. The single final trigger closes the graph.
    states = section(20)
    last_at, last_len = struct.unpack_from('<II', section(26), 9*8)
    prev_at, prev_len = struct.unpack_from('<II', section(26), 8*8)
    previous = states[prev_at:prev_at+prev_len]
    last = states[last_at:last_at+last_len]
    if last[-32:-12] != previous[-24:-4]:
        raise ValueError('Incompatible continuation')
    intermediate = last[:-32]+previous[-24:]
    continuation = struct.pack('<II', len(states), len(intermediate))
    tables[20] += intermediate
    for b in range(branches):
        for i, name in enumerate(('input', 'output')):
            tables[i] += section(i)[:52]+f'{name}[{b}]'.encode().ljust(64, b'\0')
        tables[2] += section(2)
        tables[6] += section(6)
        for j in range(1, 10):
            op = list(struct.unpack_from('<8I', section(3), 32*j))
            op[1] += 9*b
            op[2] += 5*b
            op[3] += 9*b
            op[4] += 41*b
            op[7] += 9*b
            tables[3] += struct.pack('<8I', *op)
            entry = section(26)[j*8:j*8+8]
            tables[26] += continuation if j == 9 and b+1 < branches else entry
        for fix in struct.iter_unpack('<10I', section(9)[40:]):
            if fix[0] == 1 and fix[2] in (1, 2):
                fix = (*fix[:3], b, *fix[4:])
            tables[9] += struct.pack('<10I', *fix)
    out = header
    for i, data in enumerate(tables):
        if i == 23:
            out += b'\0'*(-len(out) % 64)
        struct.pack_into('<2I', out, 376+8*i, len(out), len(data))
        out += data
    return bytes(out)


if __name__ == '__main__':
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('original', type=Path)
    cli.add_argument('output', type=Path)
    cli.add_argument('--branches', type=int, default=2)
    options = cli.parse_args()
    binary = compose(options.original.read_bytes(), options.branches)
    with options.output.open('xb') as dest:
        dest.write(binary)
    print('V3 branches', options.branches, 'bytes', len(binary), 'sha256', hashlib.sha256(binary).hexdigest())
