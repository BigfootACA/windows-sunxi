# SPDX-License-Identifier: GPL-2.0-or-later
"""Reject excessive dynamic requests before allocating device work, then recover."""
import numpy as np
from vip_test import check, graph, init, node
from run_qconv import counters


def run(board):
    constants = [init('s', np.float32(1)), init('z', np.uint8(128)),
                 init('w', np.full((5,1,1,1), 129, dtype=np.uint8))]
    model = graph([node('QLinearConv', ['x','s','z','w','s','z','s','z'])], constants,
                  [('x', 2, ['n', 1, 'h', 'w'])], [('y', 2, ['n', 5, 'h', 'w'])])
    board.npu.log_severity_level = 4
    pair = board.sessions(model)
    for shape in [(65,1,1,1), (1,1,1,4097), (1,1,4097,1), (1,1,3664,3664)]:
        x = np.zeros(shape, dtype=np.uint8)
        before = counters(board.dll)
        try:
            pair[1].run(None, {'x': x})
        except Exception as error:
            if 'NPU input dimensions' not in str(error) and 'tensor limits' not in str(error):
                raise
        else:
            raise AssertionError(f'Accepted invalid request {shape}')
        after = counters(board.dll)
        if (after.luid != before.luid or after.faults != before.faults or
                after.submitted != before.submitted or after.completed != before.completed):
            raise AssertionError('Unexpected hardware activity on rejected shape')
        print('PASS rejected before hardware submission', shape)
    for shape in [(1,1,1,4096), (64,1,1,1), (1,1,3,5)]:
        x = np.arange(np.prod(shape), dtype=np.int64).astype(np.uint8).reshape(shape)
        # All five filters consume the same input. Up to 4096
        # positions fit in five 30x30 tiles, one bank per image.
        bank = bool(counters(board.dll).caps & (1 << 17))
        minimum = shape[0] * (2 if bank else 10)
        board.compare('QConv recovery', pair, {'x': x}, minimum=minimum)
        if bank:
            start = counters(board.dll)
            board.compare('QConv repeated bank', pair, {'x': 255-x}, minimum=minimum)
            end = counters(board.dll)
            if (end.completed-start.completed != minimum or
                    end.submitted-start.submitted != minimum):
                raise AssertionError('Expected exactly one bank per image')


if __name__ == '__main__':
    check(run)
