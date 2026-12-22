# SPDX-License-Identifier: GPL-2.0-or-later
"""Board-only tests of batched spatial filters and per-filter input planes."""
from vip_test import check, init, graph, node
from run_qconv import counters
from run_tiles import tile_groups
import numpy as np


def run(board):
    caps = counters(board.dll).caps
    if (caps & (3 << 17)) != 3 << 17:
        raise RuntimeError('Requires shared and independent input bank support')
    rng = np.random.default_rng(2301)
    # Channels, filters, groups, H, W, signed. An 8x8 bank of 32x32
    # depthwise inputs needs 65,536 bytes even before its header, so it
    # must split into seven tiles plus one tile per independent plane.
    for ci, co, groups, h, w, signed in [
            (8, 8, 8, 60, 120, False), (9, 9, 9, 33, 61, True),
            (17, 17, 17, 5, 11, False), (16, 8, 8, 60, 120, True),
            (16, 16, 8, 30, 60, False), (3, 32, 1, 55, 67, True),
            (160, 9, 1, 3, 3, False), (960, 960, 960, 7, 7, False)]:
        dtype, kind, mid = (np.int8,3,0) if signed else (np.uint8,2,128)
        depth, mult = ci//groups, co//groups
        xz, yz = mid-3, mid+1
        wgt = rng.integers(-4,5,size=(co,depth,3,3),dtype=np.int32)
        scales = np.exp2(-(np.arange(co,dtype=np.float32)%4+3))
        bias = rng.integers(-90,91,size=co,dtype=np.int32)
        bindings = ['x','xs','xz','w','ws','wz','ys','yz','b']
        constants = [init('xs',np.float32(1)),init('xz',dtype(xz)),
                     init('w',(wgt+mid).astype(dtype)),init('ws',scales),
                     init('wz',np.full(co,mid,dtype=dtype)),init('ys',np.float32(1)),
                     init('yz',dtype(yz)),init('b',bias)]
        model = graph([node('QLinearConv',bindings,group=groups,pads=[1]*4)],constants,
                      [('x',kind,[1,ci,h,w])],[('y',kind,[1,co,h,w])])
        sessions = board.sessions(model)
        _,packets = tile_groups(depth,co,h,w,caps,groups)
        for repeat in range(2):
            x = rng.integers(-36,37,size=(ci,h,w),dtype=np.int32)
            padded = np.pad(x,((0,0),(1,1),(1,1)))
            windows = np.lib.stride_tricks.sliding_window_view(padded,(3,3),axis=(1,2))
            acc = np.einsum('gchwij,gmcij->gmhw',windows.reshape(groups,depth,h,w,3,3),
                            wgt.reshape(groups,mult,depth,3,3)).reshape(co,h,w)
            q = np.rint((acc+bias[:,None,None])*scales[:,None,None])+yz
            expected = np.clip(q,np.iinfo(dtype).min,np.iinfo(dtype).max).astype(dtype)[None]
            before = counters(board.dll)
            board.compare(f'spatial {ci}->{co} groups={groups} packets={packets}',sessions,
                          {'x':(x+xz).astype(dtype)[None]},minimum=2*packets,oracle=expected)
            after = counters(board.dll)
            if repeat and (after.submitted-before.submitted != 2*packets or
                           after.completed-before.completed != 2*packets):
                raise AssertionError('Unexpected number of spatial packets')


if __name__ == '__main__':
    check(run)
