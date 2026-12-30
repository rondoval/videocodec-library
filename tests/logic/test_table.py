# SPDX-License-Identifier: BSD-3-Clause
"""videocore.codec's table (videocore_codecs.c, under vamos): its codecs are the VPU's, so a machine whose device tree
has no link to the VPU gets none of them, and videocodec.library no backend whose sessions could only fail."""
from __future__ import annotations

from pathlib import Path

import pytest

pytestmark = pytest.mark.logic

OWN = Path(__file__).resolve().parents[1] / "trees"
BOARDS = ("cm4", "cm4-guest", "pi3", "pi3-guest", "pi5", "pi5-guest")


@pytest.fixture(scope="session")
def blobs(tree_blobs) -> Path:
    """The boards' trees and the suite's own."""
    return tree_blobs(*BOARDS, *(path.stem for path in OWN.glob("*.dts")), own=OWN)


@pytest.mark.parametrize("tree, count", [("cm4", 11), ("cm4-guest", 11), ("pi3", 11), ("pi3-guest", 11),
                                         ("pi5", 0), ("pi5-guest", 0), ("vpu-reserved", 0),
                                         ("vpu-no-range-ops", 0)])
def test_the_table_is_empty_without_the_vpu(logic_program, blobs, tree, count):
    """On the Pi 5, whose firmware offers no codecs, where Emu68 keeps the link for itself, and on an Emu68 without the
    cache range opcodes, where the first cache operation would crash."""
    _, rows = logic_program("LogicTable").run(f"tree=TREES:{tree}.dtb", "rows", volumes={"TREES": blobs}).steps()
    assert (int(rows["rows"]), int(rows["answered"])) == (count, count)
    assert rows["forbids"] == "0"
