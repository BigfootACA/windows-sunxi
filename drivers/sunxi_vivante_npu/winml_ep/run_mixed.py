# SPDX-License-Identifier: GPL-2.0-or-later
"""Alternate two authorized NBGs and a filter bank on one Windows adapter."""
from pathlib import Path
import numpy as np
from run_nbg_switch import switch
from run_qconv import counters
from vip_test import check, graph, init, node


def run(board):
    if not counters(board.dll).caps & (1 << 17):
        raise RuntimeError('Driver lacks shared input support')
    models = [(Path(name+'.nb').read_bytes(),Path(name+'.dat').read_bytes())
              for name in ('l3','shuffle3')]
    rng = np.random.default_rng(22)
    weights = rng.integers(-4,5,size=(8,24),dtype=np.int32)
    names = ['x','xs','xz','w','ws','wz','ys','yz']
    constants = [init('xs',np.float32(1)),init('xz',np.uint8(128)),
                 init('w',(weights+128).astype(np.uint8).reshape(8,24,1,1)),
                 init('ws',np.float32(.125)),init('wz',np.uint8(128)),
                 init('ys',np.float32(1)),init('yz',np.uint8(128))]
    model = graph([node('QLinearConv',names)],constants,
                  [('x',2,[1,24,17,19])],[('y',2,[1,8,17,19])])
    sessions = board.sessions(model)

    def bank(iteration,index):
        x = rng.integers(-32,33,size=(24,17*19),dtype=np.int32)
        expected = np.clip(np.rint((weights@x)*.125)+128,0,255).astype(np.uint8)
        feed = {'x':(x+128).astype(np.uint8).reshape(1,24,17,19)}
        before = counters(board.dll)
        board.compare(f'bank after graph {index} round {iteration}',sessions,feed,
                      oracle=expected.reshape(1,8,17,19))
        after = counters(board.dll)
        if after.completed-before.completed != 2:
            raise RuntimeError('Expected one double-checked submission')

    # Initialize the NN and validate input depth before checking exact counts.
    sessions[1].run(None,{'x':np.full((1,24,17,19),128,dtype=np.uint8)})
    switch(board.dll,models,repeat=16,between=bank)


if __name__ == '__main__':
    check(run)
