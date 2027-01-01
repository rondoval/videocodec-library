# SPDX-License-Identifier: BSD-3-Clause
"""pisp.codec's bring-up and codec table (pisp_hw.c, pisp_codecs.c, under vamos): the PiSP Back End found in a device
tree, started in the order its hardware needs and given back as found; and a table that is empty wherever the block
is missing or cannot be used, so that videocodec.library never offers a converter whose sessions could only fail.

The block's registers, its IOMMU's and the firmware's clock are models (tests/logic/pisphw.c). What a start does to a
block that is found busy needs a running clock and is left to the hardware suite."""
from __future__ import annotations

from pathlib import Path

import pytest

pytestmark = pytest.mark.logic

OWN = Path(__file__).resolve().parents[1] / "trees"
BOARDS = ("cm4", "cm4-guest", "pi3", "pi3-guest", "pi5", "pi5-guest")
C0, D0 = 0x02252700, 0x02252701
LOWEST, HIGHEST = 500_000_000, 910_000_000         # the clock's rates on a Pi 5 (docs/firmware-facts.md)
GET_STATE, GET_RATE, GET_MAX, SET_STATE, SET_RATE = "get_state", "get_rate", "get_max", "set_state", "set_rate"
UNSUPPORTED, TRANSPORT = -6, -9
READS = 1 << 11 | 1 << 24 | 1 << 1                 # VCF_NV12_COL128, VCF_NV12_10_COL128, VCF_I420
RGB = 1 << 5 | 1 << 6 | 1 << 16 | 1 << 17          # VCF_RGB24, VCF_BGR24, VCF_RGBX32, VCF_BGRX32
ALPHA = 1 << 7 | 1 << 8                            # VCF_BGRA32, VCF_RGBA32
AXI_MINOR1 = 7 << 20                               # the three bits the specification wants set on a D0


@pytest.fixture(scope="session")
def blobs(tree_blobs) -> Path:
    """The boards' trees and the suite's own."""
    return tree_blobs(*BOARDS, *(path.stem for path in OWN.glob("*.dts")), own=OWN)


@pytest.fixture(scope="session")
def run(logic_program, blobs):
    """The steps' facts of one run on a tree."""
    def steps(tree: str, *words: str):
        return logic_program("LogicPispHw").run(f"tree=TREES:{tree}.dtb", *words, volumes={"TREES": blobs}).steps()
    return steps


def requests(step) -> list[tuple[str, int]]:
    """The calls a step made to mailbox.resource, each with its value."""
    return [(step[f"call.{n}.kind"], int(step[f"call.{n}.value"])) for n in range(int(step["calls"]))]


def test_the_block_is_found_where_the_tree_says(run):
    """Registers, IOMMU, clock, interrupt and memory all come from the block's node on a Pi 5."""
    (tree,) = run("pi5-guest")
    assert tree["found"] == "yes"
    assert (int(tree["regs"], 16), int(tree["iommu"], 16)) == (0xF6880000, 0xF6005100)
    assert (tree["translated"], int(tree["clock"])) == ("yes", 7)
    assert (int(tree["interrupt_cells"]), int(tree["interrupt"])) == (3, 0x48)
    assert (int(tree["ram_blocks"]), int(tree["window_start"], 16), int(tree["window_end"], 16)) == (1, 0x01000000, 0x78000000)
    assert tree["name"] == "pisp_be@880000"
    assert (tree["reaches_ram"], tree["reaches_registers"], tree["reaches_past_end"]) == ("yes", "no", "no")


def test_the_block_is_found_on_emu68_26_too(run):
    """Emu68 26.0 gives no 68k address in the block's node: the registers and the IOMMU are found in the blocks of
    host addresses it maps (/emu68/bcm2712-mmio), at the same places."""
    (tree,) = run("pi5")
    assert tree["found"] == "yes"
    assert (int(tree["regs"], 16), int(tree["iommu"], 16)) == (0xF6880000, 0xF6005100)
    assert (tree["translated"], int(tree["clock"])) == ("yes", 7)
    assert (int(tree["interrupt_cells"]), int(tree["interrupt"])) == (3, 0x48)
    assert (tree["reaches_ram"], tree["reaches_registers"]) == ("yes", "no")


@pytest.mark.parametrize("tree", ["cm4", "cm4-guest", "pi3", "pi3-guest",   # boards without the block
                                  "pisp-disabled", "pisp-no-clock", "pisp-other-clock", "pisp-iommu-lost",
                                  "pisp-no-interrupt",
                                  "pisp-offset",                            # RAM at other addresses than the 68k's
                                  "pisp-no-range-ops"])                     # an Emu68 without the cache opcodes
def test_no_block_no_codecs(run, tree):
    """A tree without the block, or without a part a driver needs of it: an empty table, and no hardware touched."""
    found, rows, up = run(tree, "rows", "up")
    assert found["found"] == "no"
    assert (int(rows["rows"]), int(rows["past_error"])) == (0, -4)
    assert int(up["error"]) == UNSUPPORTED
    assert int(rows["calls"]) == int(up["calls"]) == 0
    assert (up["up"], up["claimed"], int(up["axi"], 16)) == ("no", "no", 0)


def test_ram_out_of_reach_is_no_block(logic_program, blobs):
    """Fast RAM that no DMA window of the block has: nothing the driver allocates could be given to it."""
    words = ("ram=0x78000000,0x7c000000", "tree=TREES:pi5-guest.dtb", "rows")
    _, found, rows = logic_program("LogicPispHw").run(*words, volumes={"TREES": blobs}).steps()
    assert (found["found"], int(rows["rows"])) == ("no", 0)


def test_a_start_follows_the_hardwares_order(run):
    """Highest rate, then on, then the state read back; only then the block's registers. The claim is held."""
    _, up = run("pi5-guest", "up")
    assert int(up["error"]) == 0
    assert requests(up) == [(GET_RATE, 0), (GET_STATE, 0), (GET_MAX, 0), (SET_RATE, HIGHEST), (SET_STATE, 1), (GET_STATE, 0)]
    assert (up["up"], up["claimed"], int(up["known_version"], 16)) == ("yes", "yes", D0)
    assert (int(up["clock_rate"]), int(up["clock_on"]), int(up["clock_asked"])) == (HIGHEST, 1, 7)
    assert int(up["axi"], 16) == AXI_MINOR1
    assert int(up["iommu_now"], 16) == 0                # read, never written


def test_a_stop_gives_everything_back(run):
    """The clock goes back to the rate and state it was found in, and the claim is released."""
    _, _, down, again = run("pi5-guest", "up", "down", "up")
    assert requests(down) == [(SET_RATE, LOWEST), (SET_STATE, 0)]
    assert (down["up"], down["claimed"]) == ("no", "no")
    assert (int(down["clock_rate"]), int(down["clock_on"])) == (LOWEST, 0)
    assert (int(again["error"]), again["up"]) == (0, "yes")


def test_a_clock_found_running_keeps_running(run):
    """Another user's clock is not switched off under it."""
    _, _, _, down = run("pi5-guest", f"mailbox=0,{HIGHEST},1", "up", "down")
    assert requests(down) == [(SET_RATE, HIGHEST)]
    assert (int(down["clock_rate"]), int(down["clock_on"])) == (HIGHEST, 1)


@pytest.mark.parametrize("words, error", [
    (("iommu=1",), UNSUPPORTED),                        # the IOMMU translates
    (("version=0x02252702",), UNSUPPORTED),             # a chip nobody knows
    (("version=0",), UNSUPPORTED),
    ((f"mailbox=1,{LOWEST},0",), TRANSPORT),            # the firmware does not answer
    ((f"mailbox=2,{LOWEST},0",), TRANSPORT),            # the clock stays at the rate that reads as off
    ((f"mailbox=3,{LOWEST},0",), TRANSPORT),            # the firmware has no such clock
    ((f"mailbox=4,{LOWEST},0",), TRANSPORT),            # no mailbox.resource
    (("held=1",), TRANSPORT),                           # another driver has the block
])
def test_a_block_that_cannot_be_used_is_left_alone(run, words, error):
    """Refused with everything as found: no claim kept, the clock as it was, no register of the block written."""
    *_, up, rows = run("pi5-guest", *words, "up", "rows")
    assert int(up["error"]) == error
    assert (up["up"], up["claimed"], int(up["known_version"], 16)) == ("no", "no", 0)
    assert (int(up["clock_rate"]), int(up["clock_on"])) == (LOWEST, 0)
    assert (int(up["axi"], 16), int(up["control"], 16)) == (0, 0)
    assert int(up["iommu_now"], 16) == (1 if words == ("iommu=1",) else 0)
    assert int(rows["rows"]) == 0
    assert (up["forbids"], up["semaphores"]) == ("0", "0")


def test_an_old_mailbox_serves_as_well(run):
    """mailbox.resource 1.2, of Emu68 26.0, ends before the two calls of 1.3 for a clock's rates: the block comes up
    through the calls it has, and a jump past its end would end the run."""
    *_, good = run("pi5-guest", f"mailbox=0,{LOWEST},0", "up")
    *_, old = run("pi5-guest", f"mailbox=5,{LOWEST},0", "up")
    assert (int(old["error"]), old["up"]) == (0, "yes")
    assert requests(old) == requests(good) != []


def test_a_translating_iommu_keeps_the_clock_off(run):
    """The check comes before the clock: the firmware is not asked anything."""
    _, _, up = run("pi5-guest", "iommu=1", "up")
    assert requests(up) == []


def test_a_tree_without_an_iommu_is_fine(run):
    found, up = run("pisp-no-iommu", "up")
    assert (found["found"], found["translated"], int(up["error"])) == ("yes", "no", 0)


@pytest.mark.parametrize("version, writes", [(D0, RGB | ALPHA), (C0, RGB)])
def test_the_table_has_the_chips_formats(run, version, writes):
    """One row, a converter for sessions; the first question starts the block to read its version and stops it again."""
    _, _, rows, again = run("pi5-guest", f"version={version}", "rows", "rows")
    assert (int(rows["rows"]), int(rows["past_error"])) == (1, -4)
    assert (int(rows["codec"]), int(rows["kind"]), int(rows["priority"]), rows["backend"]) == (5, 3, 50, "pisp.codec")
    assert (int(rows["reads"], 16), int(rows["writes"], 16)) == (READS, writes)
    assert (int(rows["max_width"]), int(rows["max_height"])) == (4096, 2304)
    assert (rows["up"], rows["claimed"], int(rows["clock_rate"]), int(rows["clock_on"])) == ("no", "no", LOWEST, 0)
    assert requests(rows)[-2:] == [(SET_RATE, LOWEST), (SET_STATE, 0)]
    assert (int(again["rows"]), requests(again)) == (1, [])     # asked once
