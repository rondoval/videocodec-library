# SPDX-License-Identifier: BSD-3-Clause
"""hvs.codec's sessions (hvs_session.c, hvs_place.c, under vamos): what a presenter tells videoplane.resource for its
pictures and their place, which frames it takes, and when each comes back.

The resource is a model with the real one's rules for a picture (tests/logic/hvssession.c): `blank` is the test saying
that a refresh has passed. Whether a picture is seen is the hardware suite's."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.logic

COL8, COL10, I420, NV12, BGRA32, BGR24 = 11, 24, 1, 3, 7, 6             # VCF_*
VP_COL10, VP_COL8, VP_I420, VP_NV12, VP_BGRA = 1, 2, 3, 4, 5            # VPF_*
BT601, BT709, JPEG, BT2020 = 1, 2, 3, 5                                 # VCCS_*
VP_BT601, VP_BT709, VP_BT2020, VP_BT601_FULL = 0, 1, 2, 3               # VPC_*
END, NO_PICTURE = 2, 4                                                  # VCFF_*
END_OF_STREAM = 2                                                       # VCEV_*
NOMEM, DEVMEM, BADPARAM, BADSTATE, UNSUPPORTED = -1, -2, -4, -5, -6
SCREEN = "0x32000000"
BUFFERS = 528392                                                         # what the test program holds for its imports


def rects(source=None, dest=None) -> str:
    """The two rectangles of an open or attrs step."""
    numbers = (1, *source) if source else (0, 0, 0, 0, 0)
    numbers += (1, *dest) if dest else (0, 0, 0, 0, 0)
    return ",".join(str(n) for n in numbers)


def opened(fmt=COL10, size=(96, 32), layer=0, colour=BT709, own=0, source=None, dest=None) -> str:
    """An open step: a small picture in the H.265 decoder's 10-bit columns over the whole screen unless told."""
    return f"open={fmt},{size[0]},{size[1]},{layer},{colour},{own},{rects(source, dest)}"


@pytest.fixture(scope="session")
def run(logic_program):
    """The steps' facts of one run."""
    def steps(*words: str):
        result = logic_program("LogicHvsSession").run(*words).steps()
        assert all(step["cache_strays"] == "0" and step["forbids"] == "0" for step in result)
        return result
    return steps


def items(step) -> list[str]:
    return [step[f"item.{n}"] for n in range(int(step["items"]))]


@pytest.mark.covers("VCA_Screen")
def test_an_open_takes_a_plane_and_describes_the_pictures(run):
    """The open takes a plane of the screen, known by its bitmap's memory, and gives it the pictures' format, colour
    space and column height; without rectangles the whole picture fills the whole screen."""
    opening, = run(opened())
    assert (int(opening["error"]), int(opening["planes_in_use"]), int(opening["sessions"])) == (0, 1, 1)
    assert (opening["screen"], int(opening["configs"]), int(opening["sigmask"], 16)) == (SCREEN, 1, 0x100)
    assert opening["pictures"] == f"{VP_COL10}/{VP_BT709}/48/0"           # 32 rows of luma and 16 of chroma a column
    assert (opening["source"], opening["dest"]) == ("0,0,96,32", "0,0,1920,1080")


@pytest.mark.parametrize("fmt, colour, told", [
    (COL8, BT601, f"{VP_COL8}/{VP_BT601}/48/0"),
    (I420, JPEG, f"{VP_I420}/{VP_BT601_FULL}/128/0"),
    (NV12, BT2020, f"{VP_NV12}/{VP_BT2020}/128/0"),
    (BGRA32, 0, f"{VP_BGRA}/{VP_BT601}/512/1"),                           # each pixel's alpha counts
])
def test_each_format_is_named_for_the_display(run, fmt, colour, told):
    opening, = run(opened(fmt=fmt, size=(128, 32), colour=colour))
    assert (int(opening["error"]), opening["pictures"]) == (0, told)


def test_a_colour_space_not_given_is_guessed_by_the_rows(run):
    """BT.709 from 720 rows up, BT.601 below, as the decoders guess."""
    small, = run(opened(fmt=I420, size=(128, 64), colour=0))
    large, = run(opened(fmt=I420, size=(1280, 720), colour=0))
    assert (small["pictures"].split("/")[1], large["pictures"].split("/")[1]) == (str(VP_BT601), str(VP_BT709))


@pytest.mark.covers("VCA_Layer")
def test_two_sessions_are_two_planes_and_a_third_is_refused(run):
    """A film and its subtitles: the layer is the plane's priority. The display has two planes."""
    film, text, third, closed, again = run(opened(), opened(fmt=BGRA32, layer=1), opened(), "use=0", "close")
    assert (int(film["error"]), int(film["priority"])) == (0, 0)
    assert (int(text["error"]), int(text["priority"]), int(text["sigmask"], 16)) == (0, 1, 0x200)
    assert (int(third["error"]), int(third["planes_in_use"]), int(third["sessions"])) == (DEVMEM, 2, 2)
    assert (int(again["planes_in_use"]), int(again["sessions"])) == (1, 1)


@pytest.mark.parametrize("step, error", [
    (opened(fmt=BGR24), UNSUPPORTED),                                     # no plane reads it
    (opened(size=(0, 32)), BADPARAM),
    (opened(layer=128), BADPARAM),
    (opened(source=(0, 0, 200, 32)), BADPARAM),                           # wider than the frame
    (opened(dest=(0, 0, 0, 100)), BADPARAM),
])
def test_an_open_that_cannot_be_is_refused_and_leaves_nothing(run, step, error):
    opening, = run(step)
    assert (int(opening["error"]), int(opening["planes_in_use"]), int(opening["sessions"]), int(opening["held"])) == (error, 0, 0, BUFFERS)


def test_a_screen_the_display_cannot_show_pictures_on_is_refused(run):
    """A screen that is not Picasso96's, and one the resource refuses (a scaled one)."""
    _, foreign = run("p96=0", opened())
    _, scaled = run("refuse=1", opened())
    assert (int(foreign["error"]), int(foreign["planes_in_use"])) == (UNSUPPORTED, 0)
    assert (int(scaled["error"]), int(scaled["planes_in_use"])) == (UNSUPPORTED, 0)


def test_a_picture_is_shown_until_the_next_replaces_it(run):
    """A frame sent is the display's from the blank on; it comes back one refresh after its successor is shown, and
    each move signals the client."""
    _, first, second, sent, quiet, shown, _, next_sent, flipped, early, retired, back = run(
        opened(), "in=0,0", "in=1,0", "send=0,0", "poll", "blank", "poll", "send=1,0", "blank", "poll", "blank", "poll")
    assert (int(first["frame"]), int(first["planes"]), int(first["chroma_at"]), int(first["pitch"])) == (0, 2, 128 * 32, 128 * 48)
    assert int(second["frame"]) == 1
    assert (int(sent["error"]), int(sent["waiting"]), int(sent["shown"]), int(sent["shown_count"])) == (0, 0, -1, 1)
    assert (int(sent["plane0_at"]), int(sent["plane1_at"])) == (0, 128 * 32)
    assert items(quiet) == []
    assert (int(shown["shown"]), int(shown["signals"], 16)) == (0, 0x100)
    assert (int(next_sent["waiting"]), int(next_sent["shown"])) == (1, 0)
    assert int(flipped["shown"]) == 1 and items(early) == []              # the display may still read frame 0
    assert int(retired["signals"], 16) == 0x100
    assert items(back) == ["frame:0"]


def test_a_picture_sent_before_the_blank_replaces_the_one_waiting(run):
    """One picture waits at most: the one replaced comes back without having been shown."""
    *_, late, polled = run(opened(), "in=0,0", "in=1,0", "send=0,0", "send=1,0", "poll")
    assert (int(late["error"]), int(late["waiting"])) == (0, 1)
    assert items(polled) == ["frame:0"]


def test_a_frame_is_sent_only_from_the_clients_hands(run):
    *_, twice, stranger = run(opened(), "in=0,0", "send=0,0", "send=0,0", "send=5,0")
    assert (int(twice["error"]), int(stranger["error"])) == (BADSTATE, BADPARAM)


def test_imports_the_display_cannot_read_are_refused(run):
    """With an address limit (a Pi 4's first GiB) a frame above it is no frame; a 10-bit picture starts on 32 bytes."""
    _, _, low, high, odd = run("limit=1", opened(), "in=3,0", "in=4,0", "in=1,16")
    assert (int(low["frame"]), int(high["frame"]), int(odd["frame"])) == (0, -1, -1)
    _, anywhere, eight_bit = run(opened(fmt=COL8, size=(128, 32)), "in=7,0", "in=1,16")
    assert (int(anywhere["frame"]), int(eight_bit["frame"])) == (0, 1)


def test_the_part_and_the_place_change_while_a_picture_is_shown(run):
    """A window moved or resized: the plane gets the new place at once, and what was not given stays."""
    opening, moved, cropped, bad, kept = run(
        opened(source=(0, 0, 96, 24), dest=(100, 50, 640, 360)),
        f"attrs={rects(dest=(-20, 60, 960, 540))},0", f"attrs={rects(source=(8, 4, 80, 20))},0",
        f"attrs={rects(source=(8, 4, 200, 20))},0", f"attrs={rects(dest=(0, 0, 64, 64))},1")
    assert (opening["source"], opening["dest"]) == ("0,0,96,24", "100,50,640,360")
    assert (int(moved["error"]), moved["source"], moved["dest"], int(moved["configs"])) == (0, "0,0,96,24", "-20,60,960,540", 2)
    assert (int(cropped["error"]), cropped["source"], cropped["dest"], int(cropped["configs"])) == (0, "8,4,80,20", "-20,60,960,540", 3)
    assert (int(bad["error"]), bad["source"], int(bad["configs"])) == (BADPARAM, "8,4,80,20", 3)
    assert (int(kept["error"]), kept["dest"]) == (UNSUPPORTED, "-20,60,960,540")   # the place is the caller's to work out


def test_a_place_the_display_refuses_leaves_the_picture_where_it_was(run):
    _, _, refused, _, after = run(opened(), "refuse=1", f"attrs={rects(dest=(0, 0, 64, 64))},0", "refuse=0",
                                  f"attrs={rects(source=(0, 0, 48, 16))},0")
    assert int(refused["error"]) == UNSUPPORTED
    assert (int(after["error"]), after["source"], after["dest"]) == (0, "0,0,48,16", "0,0,1920,1080")


def test_another_signal_reaches_the_plane(run):
    _, changed = run(opened(), "signal=0x4000")
    assert (int(changed["error"]), int(changed["sigmask"], 16), int(changed["configs"])) == (0, 0x4000, 1)


def test_a_flush_takes_the_picture_off_and_returns_the_frames(run):
    """The one waiting comes back at once, the one shown after the next blank."""
    *_, flushed, first, _, second = run(opened(), "in=0,0", "in=1,0", "send=0,0", "blank", "send=1,0", "flush", "poll",
                                        "blank", "poll")
    assert (int(flushed["error"]), int(flushed["waiting"]), int(flushed["shown"])) == (0, -1, -1)
    assert (items(first), items(second)) == (["frame:1"], ["frame:0"])


def test_the_end_mark_alone_is_not_shown(run):
    """A frame that is only the end mark comes straight back, and the end of the stream is told after it."""
    *_, marked, polled, again = run(opened(), "in=0,0", "in=1,0", "send=0,0", "blank", f"send=1,{END | NO_PICTURE}", "poll", "poll")
    assert (int(marked["error"]), int(marked["shown"]), int(marked["waiting"]), int(marked["shown_count"])) == (0, 0, -1, 1)
    assert items(polled) == ["frame:1", f"event:{END_OF_STREAM}"]
    assert items(again) == []


def test_frames_of_the_backends_own_come_with_the_first_polls(run):
    """A program that draws its pictures (subtitles) asks for frames: they lie in memory the display reads, come with
    the first polls, and are freed with the session."""
    _, opening, polled, sent, closed = run("limit=1", opened(fmt=BGRA32, size=(64, 32), own=2), "poll", "send=0,0", "close")
    assert (int(opening["error"]), int(opening["held"]) >= BUFFERS + 2 * 64 * 32 * 4) == (0, True)
    assert items(polled) == ["frame:0", "frame:1"]
    assert (int(sent["error"]), int(sent["waiting"]), int(sent["refused"])) == (0, 0, 0)
    assert (int(closed["held"]), int(closed["planes_in_use"]), int(closed["sessions"])) == (BUFFERS, 0, 0)


@pytest.mark.covers("VCA_InputCached")
def test_imported_frames_the_68k_wrote_are_shown_like_any_other(run):
    """The display reads memory past the 68k's data cache, so a software decoder's frames are written back at every
    send when the open says the 68k writes them. The write-back is Emu68's own opcode, which the model cannot see:
    here only that such a session imports and shows a frame, and touches no memory but the frame's."""
    *_, sent, shown = run("cached=1", opened(), "in=0,0", "send=0,0", "blank")
    assert (int(sent["error"]), int(sent["waiting"]), int(sent["refused"])) == (0, 0, 0)
    assert int(shown["shown"]) == 0


def test_a_close_gives_the_plane_back_with_a_picture_on_it(run):
    *_, closed, again = run(opened(), "in=0,0", "send=0,0", "blank", "close", opened())
    assert (int(closed["planes_in_use"]), int(closed["sessions"])) == (0, 0)
    assert (int(again["error"]), int(again["shown"])) == (0, -1)
