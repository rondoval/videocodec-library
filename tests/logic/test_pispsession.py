# SPDX-License-Identifier: BSD-3-Clause
"""pisp.codec's sessions and engine (pisp_session.c, pisp_plan.c, pisp_engine.c, under vamos): which frames a session
takes, what the block is told for each picture, the order things come back in, and that nothing is left behind.

The block is a model that does nothing by itself (tests/logic/pispsession.c): `done` is the test saying its job is
over, `service` what the engine's task does when woken, `hang` a job that never ends. A reset needs the real block: the
hardware suite's."""
from __future__ import annotations

import pytest

pytestmark = pytest.mark.logic

C0 = 0x02252700
COL8, COL10, I420, NV12 = 11, 24, 1, 3
BGRX32, BGR24, BGRA32 = 17, 6, 7
KEY, END, NO_PICTURE = 1, 2, 4                     # VCFF_*
END_OF_STREAM, ERROR = 2, 3                        # VCEV_*
NOMEM, BADPARAM, BADSTATE, UNSUPPORTED, TRANSPORT = -1, -4, -5, -6, -9
QUEUE_AND_COPY = 3                                 # the control register's bits of a start
JOB_LIMIT_US = 500_000


def geometry(out_format=BGRX32, width=128, height=64, pitch=0, keep=0, dest=None, count=0) -> str:
    """The output side's numbers of an open or attrs step."""
    have, rect = (1, dest) if dest else (0, (0, 0, 0, 0))
    return ",".join(str(n) for n in (out_format, width, height, pitch, keep, have, *rect, count))


def opened(in_format=COL8, size=(128, 64), colour=2, **output) -> str:
    """An open step: a small picture in the decoder's columns, to 32-bit RGB of the same size unless told."""
    return f"open={in_format},{size[0]},{size[1]},{geometry(**output)},{colour}"


@pytest.fixture(scope="session")
def run(logic_program):
    """The steps' facts of one run."""
    def steps(*words: str):
        result = logic_program("LogicPispSession").run(*words).steps()
        assert all(step["cache_strays"] == "0" and step["forbids"] == "0" for step in result)
        return result
    return steps


def items(step) -> list[str]:
    return [step[f"item.{n}"] for n in range(int(step["items"]))]


def test_a_picture_goes_through(run):
    """The first send starts the job at once; its end brings the picture, with the input's time and key mark, and the
    input frame back, and signals the client."""
    opening, _, sent, early, _, served, polled, released = run(
        opened(), "in=0", f"send=0,1000,{KEY}", "poll", "done", "service", "poll", "release=0")
    assert int(opening["error"]) == 0
    assert (int(sent["error"]), int(sent["running"]), int(sent["control"], 16)) == (0, 0, 1 << 16 | QUEUE_AND_COPY)
    assert (int(sent["job_input"]), int(sent["input_at"]), int(sent["chroma_at"])) == (0, 0, 128 * 64)
    assert (int(sent["output_at"]), sent["tiles_given"], int(sent["output_size"])) == (0, "yes", 64 << 16 | 128)
    assert (sent["inputs"], sent["outputs"]) == ("0/0/0/1/0", "0/2/0/1/0")     # three frames of its own, one busy
    assert items(early) == []
    assert (int(served["running"]), int(served["signals"], 16), int(served["jobs"])) == (-1, 0x100, 1)
    assert items(polled) == [f"picture:0:1000:{KEY}", f"input:0:1000:{KEY}"]
    assert released["outputs"] == "0/3/0/0/0"


def test_the_end_mark_follows_the_last_picture(run):
    """A mark without a picture waits for the pictures before it; one on a picture comes with that picture."""
    *_, polled = run(opened(), "in=0", "in=0", "send=0,1,0", f"send=1,0,{END | NO_PICTURE}", "poll", "done", "service", "poll")
    assert items(polled) == ["picture:0:1:0", "input:0:1:0", f"input:1:0:{END | NO_PICTURE}", f"event:{END_OF_STREAM}:0:0"]
    *_, early, _, _, polled = run(opened(), "in=0", f"send=0,7,{END}", "poll", "done", "service", "poll")
    assert items(early) == []
    assert items(polled) == ["picture:0:7:0", f"input:0:7:{END}", f"event:{END_OF_STREAM}:0:0"]


def test_only_frames_the_block_can_use_are_taken(run):
    """An input on 128 bytes and an output on 16, both in memory the block reaches; everything else is refused, so
    nothing of a frame the block cannot read is ever shown. An imported output frame is the client's until released."""
    steps = run(opened(), "in=4", "in=64", "in=far", "in=128", "out=8", "out=far", "out=16", "send=0,0,0", "in=0", "out=0",
                "release=0")
    assert [int(step["frame"]) for step in steps[1:8]] == [-1, -1, -1, 0, -1, -1, 0]
    sent, late_in, late_out, released = steps[8:]
    assert (int(sent["error"]), sent["outputs"], int(sent["running"])) == (0, "1/0/0/0/0", -1)   # none of its own made
    assert (int(late_in["frame"]), int(late_out["frame"])) == (-1, 1)           # the input set is final, outputs may come
    assert (int(released["running"]), int(released["job_output"])) == (0, 0)
    (_, own, refused) = run(opened(), "poll", "in=0")
    assert len(items(own)) == 2 and all(item.startswith("input:") for item in items(own))   # the backend's own to fill
    assert int(refused["frame"]) == -1


def test_a_picture_waits_for_a_frame_to_go_into(run):
    """With every output frame in the client's hands the next picture waits, and starts when one comes back."""
    *_, second, _, _, polled, released = run(opened(), "in=0", "in=0", "out=0", "release=0", "send=0,1,0", "send=1,2,0",
                                             "done", "service", "poll", "release=0")
    assert second["inputs"] == "0/0/1/1/0"
    assert (items(polled), int(polled["running"])) == (["picture:0:1:0", "input:0:1:0"], -1)
    assert (int(released["running"]), int(released["job_input"]), int(released["job_output"])) == (0, 1, 0)


def test_sessions_take_turns(run):
    """Two sessions with pictures waiting are served in turn, and the block gets each one's own job."""
    words = [opened(), "in=0", "in=0", opened(width=64, height=32), "in=0", "in=0", "send=0,1,0", "send=1,2,0",
             "use=0", "send=0,1,0", "send=1,2,0"]
    order = []
    for step in run(*words, *["done", "service"] * 4)[len(words) - 1:]:
        if int(step["running"]) >= 0 and int(step["control"], 16) != 0:
            order.append((int(step["running"]), int(step["job_input"]), int(step["output_size"])))
    assert order == [(1, 0, 32 << 16 | 64), (0, 0, 64 << 16 | 128), (1, 1, 32 << 16 | 64), (0, 1, 64 << 16 | 128)]


def test_a_flush_drops_what_is_on_its_way(run):
    """Frames not yet read come back unread, the picture being made is dropped when it is done."""
    *_, flushed, polled, _, served, after = run(opened(), "in=0", "in=0", "send=0,1,0", "send=1,2,0", "flush", "poll",
                                                "done", "service", "poll")
    assert (int(flushed["error"]), flushed["inputs"]) == (0, "0/0/0/1/1")
    assert items(polled) == ["input:1:2:0"]
    assert (served["outputs"], int(served["running"])) == ("0/3/0/0/0", -1)
    assert items(after) == ["input:0:1:0"]


def test_the_picture_goes_where_the_client_says(run):
    """A destination rectangle becomes the address the block writes at and the size it writes."""
    _, _, sent = run(opened(width=256, height=128, dest=(64, 32, 128, 64)), "in=0", "send=0,0,0")
    assert (int(sent["output_at"]), int(sent["output_size"])) == (32 * 1024 + 64 * 4, 64 << 16 | 128)
    _, _, kept = run(opened(width=128, height=128, keep=1), "in=0", "send=0,0,0")
    assert (int(kept["output_at"]), int(kept["output_size"])) == (32 * 512, 64 << 16 | 128)


@pytest.mark.parametrize("word, error", [
    (opened(in_format=NV12), UNSUPPORTED),                             # a format the block does not read
    (opened(out_format=4), UNSUPPORTED),                               # 16-bit RGB
    (opened(pitch=520), BADPARAM),                                     # rows not on 64 bytes
    (opened(pitch=448), BADPARAM),                                     # rows shorter than the picture
    (opened(width=256, dest=(2, 0, 128, 64)), BADPARAM),               # the left edge not on 16 bytes
    (opened(out_format=BGR24, width=256, dest=(8, 0, 128, 64)), BADPARAM),
    (opened(width=256, dest=(200, 0, 128, 64)), BADPARAM),             # outside the frame
    (opened(size=(0, 64)), BADPARAM),
    (opened(width=8, height=8), BADPARAM),                             # smaller than the block's smallest tile
    (opened(out_format=BGR24, width=256, dest=(16, 0, 128, 64)), 0),
])
def test_a_geometry_the_block_cannot_do_is_refused_at_the_open(run, word, error):
    (step,) = run(word)
    assert (int(step["error"]), int(step["sessions"]), int(step["held"])) == (error, 0 if error else 1, 0 if error else int(step["held"]))


def test_the_older_chip_writes_no_alpha(run):
    _, refused, taken = run(f"chip={C0}", opened(out_format=BGRA32), opened(out_format=BGRX32))
    assert (int(refused["error"]), int(taken["error"])) == (UNSUPPORTED, 0)


def test_a_new_geometry_remakes_the_frames(run):
    """The frame the client still holds lives until it is given back; new frames come with the next picture, which
    has the new size. A geometry that cannot be done changes nothing."""
    before, *_, changed, released, sent, _, _, bad, same = run(
        opened(), "in=0", "send=0,1,0", "done", "service", "poll", f"attrs={geometry(width=64, height=32)}",
        "release=0", "send=0,2,0", "done", "service", f"attrs={geometry(pitch=100)}",
        f"attrs={geometry(width=64, height=32)}")
    assert (int(changed["error"]), changed["outputs"]) == (0, "1/0/0/0/0")
    assert released["outputs"] == "0/0/0/0/0" and int(released["held"]) < int(changed["held"])
    assert (sent["outputs"], int(sent["output_size"])) == ("0/2/0/1/0", 32 << 16 | 64)
    assert (int(bad["error"]), bad["failed"], bad["outputs"]) == (BADPARAM, "no", "0/2/0/0/1")
    assert (int(same["error"]), same["outputs"]) == (0, "0/2/0/0/1")           # no change: the picture stays
    assert int(before["held"]) > 0


def test_imported_frames_are_imported_again_after_a_change(run):
    """The old ones are left, a picture sent meanwhile waits for the client's new frames."""
    *_, changed, sent, imported, released = run(opened(), "in=0", "out=0", f"attrs={geometry(width=64, height=32)}",
                                                "send=0,1,0", "out=0", "release=1")
    assert (int(changed["error"]), changed["outputs"]) == (0, "1/0/0/0/0")      # the old frame, until it is given back
    assert (int(sent["error"]), int(sent["running"])) == (0, -1)
    assert (int(imported["frame"]), int(imported["running"])) == (1, -1)
    assert (int(released["running"]), int(released["job_output"]), int(released["output_size"])) == (0, 1, 32 << 16 | 64)


def test_a_change_can_switch_between_own_and_imported_frames(run):
    """A client that imports right after the change gets its memory written (a player going to full screen); a
    change that names a count of frames gets the backend's own again."""
    *_, imported, _, sent, _, back, own = run(
        opened(), "in=0", "in=0", "send=0,1,0", "done", "service", "poll", "release=0",
        f"attrs={geometry(width=64, height=32)}", "out=0", "release=0", "send=0,2,0",
        f"time={JOB_LIMIT_US + 1}", f"attrs={geometry(count=2)}", "send=1,3,0")
    assert int(imported["frame"]) == 0
    assert (sent["outputs"], int(sent["output_size"])) == ("0/0/0/1/0", 32 << 16 | 64)
    assert int(back["error"]) == 0
    assert (own["outputs"], int(own["output_size"])) == ("0/1/0/1/0", 64 << 16 | 128)


def test_a_job_whose_end_was_not_counted_is_found_at_its_time_limit(run):
    """The block idle and its count unchanged after the limit: the picture is kept and the case counted."""
    *_, early, _, late, polled = run(opened(), "in=0", "send=0,1,0", f"time={JOB_LIMIT_US - 1000}", "service", "time=2000",
                                     "service", "poll")
    assert int(early["running"]) == 0
    assert (int(late["running"]), int(late["jobs_late"]), int(late["jobs_failed"])) == (-1, 1, 0)
    assert items(polled)[0] == "picture:0:1:0"


@pytest.mark.parametrize("size, source, error", [
    ((4096, 2304), None, 0),                                           # the largest picture the codec row names
    ((2304, 4096), None, 0),                                           # another shape with as many pixels
    ((4096, 2306), None, UNSUPPORTED),
    ((8192, 2304), None, UNSUPPORTED),
    ((65536, 65536), None, UNSUPPORTED),                               # more pixels than 32 bits count
    ((4224, 2304), None, UNSUPPORTED),
    ((4224, 2304), "0,0,4096,2304", 0),                                # a 4096-wide 10-bit film: its frames are whole columns
])
def test_a_picture_larger_than_the_codec_row_names_is_refused(run, size, source, error):
    """The limit is on the pixels to convert, not on the frame they lie in."""
    words = ([f"source={source}"] if source else []) + [opened(in_format=COL10, size=size, width=640, height=360)]
    assert int(run(*words)[-1]["error"]) == error


def test_a_job_that_hangs_is_stopped_and_only_its_session_fails(run):
    """The block becomes idle after the abort: the next session's picture is converted."""
    *_, waiting, stopped, polled, _, _, other = run(
        opened(), "in=0", "send=0,1,0", opened(), "in=0", "send=0,2,0", "use=0", "hang=0", f"time={JOB_LIMIT_US + 1}",
        "service", "poll", "done", "service", "use=1")
    assert int(waiting["running"]) == 0
    assert (stopped["failed"], stopped["wedged"], int(stopped["jobs_failed"]), int(stopped["interrupts_on"])) == ("yes", "no", 1, 1)
    assert int(stopped["running"]) == 1                                  # the other session's job, started at once
    assert f"event:{ERROR}:{TRANSPORT}:0" in items(polled)
    assert (other["failed"], other["outputs"]) == ("no", "0/2/0/0/1")


def test_a_block_that_does_not_stop_is_given_up(run):
    """It may still write to its frames: every session fails, none can be opened, and no memory is freed."""
    *_, wedged, first, _, second, late, refused, _, before, closed = run(
        opened(), "in=0", "send=0,1,0", opened(), "in=0", "send=0,2,0", "use=0", "hang=1", f"time={JOB_LIMIT_US + 1}",
        "service", "poll", "use=1", "poll", "service", opened(), "use=0", "service", "close")
    assert (wedged["wedged"], int(wedged["running"]), int(wedged["jobs_failed"]), int(wedged["interrupts_on"])) == ("yes", -1, 1, 0)
    assert all(f"event:{ERROR}:{TRANSPORT}:0" in items(step) for step in (first, second))
    assert int(late["running"]) == -1                                    # the waiting picture is not started
    assert int(refused["error"]) == TRANSPORT
    assert int(closed["sessions"]) == int(before["sessions"]) - 1 and closed["held"] == before["held"]


def test_a_close_leaves_nothing(run):
    """Every frame and the tiles go back to the pool, also with a job on its way and a picture in the client's hands."""
    first, *_, closed = run(opened(), "in=0", "in=0", "send=0,1,0", "done", "service", "poll", "send=1,2,0",
                            f"time={JOB_LIMIT_US + 1}", "close")
    imports = 2 * (128 * 96 + 128 + 136)        # the test's own two buffers, which no one frees
    assert int(first["sessions"]) == 1
    assert (int(closed["sessions"]), int(closed["running"])) == (0, -1)
    assert int(closed["held"]) <= imports
