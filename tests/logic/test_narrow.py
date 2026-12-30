# SPDX-License-Identifier: BSD-3-Clause
"""videocore.codec's 10-bit pass (videocore/src/narrow_picture.c and narrow.S, under vamos): a 10-bit column picture
narrowed to an 8-bit one, held against the same worked out here from the formats' description in libraries/videocodec.h."""
from __future__ import annotations

import numpy as np
import pytest

pytestmark = pytest.mark.logic

COLUMN, SAMPLES, MOST_COLUMNS, MOST_LINES = 128, 96, 16, 12


def counter_bytes(seed: int, count: int) -> np.ndarray:
    """The program's 10-bit picture: bits 16 to 23 of a counter's every step."""
    out = np.empty(count, np.uint8)
    for i in range(count):
        seed = (seed * 1103515245 + 12345) & 0xFFFFFFFF
        out[i] = seed >> 16 & 0xFF
    return out


def fnv(data: bytes) -> int:
    value = 2166136261
    for byte in data:
        value = (value ^ byte) * 16777619 & 0xFFFFFFFF
    return value


def narrowed(wide: np.ndarray, in_columns: int, out_columns: int, lines: int) -> bytes:
    """The 8-bit picture: sample s of a line is the top eight bits of the 10-bit picture's sample s, or 0 past its last."""
    column = lines * COLUMN
    words = wide[:in_columns * column].view("<u4").reshape(in_columns, lines, COLUMN // 4)
    samples = np.stack([(words >> shift & 0x3FF) >> 2 for shift in (0, 10, 20)], axis=3).reshape(in_columns, lines, SAMPLES)
    line = samples.transpose(1, 0, 2).reshape(lines, in_columns * SAMPLES)
    out = np.zeros((lines, out_columns * COLUMN), np.uint8)
    held = min(line.shape[1], out.shape[1])
    out[:, :held] = line[:, :held]
    return out.reshape(lines, out_columns, COLUMN).transpose(1, 0, 2).tobytes()


@pytest.mark.parametrize("in_columns, out_columns, lines", [
    (4, 3, 12), (8, 6, 6), (16, 12, 3),   # whole groups, as a decoder's frames are
    (20 % 16 + 4, 6, 4),                  # two groups
    (5, 4, 6), (6, 5, 6), (7, 6, 6),      # one, two and three columns past a group
    (3, 3, 6), (1, 1, 12), (2, 2, 3),     # less than a group
    (14, 10, 3),                          # 1280 pixels: 14 columns of 96, 10 of 128
    (8, 5, 6),                            # fewer 8-bit columns than the groups would fill
    (4, 4, 6),                            # an 8-bit column past the samples: zeros
])
def test_the_pass_keeps_the_top_eight_bits_of_every_sample(logic_program, in_columns, out_columns, lines):
    seed = 7 * in_columns + lines
    step, = logic_program("LogicNarrow").run(f"narrow={in_columns},{out_columns},{lines},{seed}").steps()
    wide = counter_bytes(seed, MOST_COLUMNS * MOST_LINES * COLUMN)
    assert int(step["sum"]) == fnv(narrowed(wide, in_columns, out_columns, lines))
    assert int(step["guard"]) == fnv(bytes([0xAA]) * (lines * COLUMN)), "written past the 8-bit picture"
