# SPDX-License-Identifier: BSD-3-Clause
"""pisp.codec on a Raspberry Pi 5 (docs/architecture.md, "pisp.codec"): the decoder's column pictures through the PiSP
Back End to RGB. A test chart in every format the chip writes and in several sizes, against ffmpeg's reading of the
same chart; the pictures of the block's first run; the rate, two sessions at once, the HEVC decoder in front, what must
be refused, and the counters at the end. A machine without the block lists no codec, and only that is checked there."""
import hashlib

import numpy as np
import pytest

from videocodectest.material import chart_shape, ffmpeg
from videocodectest.pictures import best_psnr, psnr, ref_rgb
from videocodectest.tools import backend, status, vctest

NAME = "pisp.codec"
OUT = "RAM:hw/pisp.raw"
# a format's bytes for a pixel and where its red, green and blue are; the fourth byte's meaning
LAYOUTS = {"RGB24": (3, (0, 1, 2), None), "BGR24": (3, (2, 1, 0), None), "RGBX32": (4, (0, 1, 2), "unused"),
           "BGRX32": (4, (2, 1, 0), "unused"), "RGBA32": (4, (0, 1, 2), "alpha"), "BGRA32": (4, (2, 1, 0), "alpha")}
D0_ONLY = ("RGBA32", "BGRA32")  # a C0's fourth byte is no 255 (architecture, "pisp.codec")
READING = "bt709/limited"       # what the chart is and the session is told
# The least PSNR against ffmpeg's picture. A D0's pictures score 51.5 dB at their own size, 38.5 dB from 10 bits (ffmpeg
# rounds those its own way) and 31 to 43 dB at other sizes, where the block's filters are its own; a wrong matrix or
# range is caught by READING before it is by these.
SAME_SIZE_DB, TEN_BIT_DB, SCALED_DB = 45.0, 35.0, 29.0
# What the block's first run on a D0 wrote of the chart (2026-12-28, libpisp's own jobs, which the builder makes too:
# tests/logic/test_pispjob.py): the SHA-256 of the visible rows
FIRST_RUN = {("8-1920x1080", "BGRX32"): "306a4c4fa7169a94de1639275d8274b713bde8ed176b6ddc86c6ebef84d4e2ba",
             ("8-1920x1080", "BGR24"): "54c7cf0bdedec44c1141e5dad7059cdd61f8fdc077a7cc4397f516995bcbcc06",
             ("10-1920x1080", "BGRX32"): "f868441c51c856d761eb02963a8cf3a1815d019e9510f7ed383815076e4a8db7"}
D0 = "PiSP BE 02252701"  # the backend's interface line on a BCM2712 D0: the block's version register


@pytest.fixture(scope="module")
def rows(device):
    """pisp.codec's rows of the codec table."""
    r = vctest(device, "CODECS")
    assert r.passed, r.kv.get("fail")
    return [c for c in r.group("codec") if c.get("backend") == NAME]


@pytest.fixture(scope="module")
def block(rows):
    """The formats the block writes; skips on a machine without the block (it is a Pi 5's)."""
    if not rows:
        pytest.skip("no PiSP Back End on this machine")
    return rows[0]["output_formats"].split(",")


def chart_source(material, chart: str) -> list[str]:
    """ffmpeg's input arguments for the chart as it was before the columns."""
    bits, w, h = chart_shape(chart)
    return ["-f", "rawvideo", "-pix_fmt", "yuv420p10le" if bits == 10 else "yuv420p", "-s", f"{w}x{h}", "-i",
            str(material.path(f"chart{chart}.yuv"))]


def references(material, chart: str, size: tuple[int, int]) -> dict[str, np.ndarray]:
    """ffmpeg's picture of the chart at @size under each reading of its colours. At the chart's own size ffmpeg's plain
    conversion, which repeats the chroma as the block does there; at another, every pixel averaged where the picture
    is made smaller, the chroma interpolated and the sums rounded exactly, which is nearest to the block's scalers."""
    if size == chart_shape(chart)[1:]:
        return ref_rgb(chart_source(material, chart), *size)
    out = {}
    for matrix in ("bt601", "bt709"):
        for levels in ("limited", "full"):
            scale = f"scale={size[0]}:{size[1]}:flags=area+accurate_rnd+full_chroma_int:in_color_matrix={matrix}:in_range={levels}"
            data = ffmpeg(*chart_source(material, chart), "-vf", scale, "-f", "rawvideo", "-pix_fmt", "rgb24", "-")
            out[f"{matrix}/{levels}"] = np.frombuffer(data, np.uint8).reshape(size[1], size[0], 3)
    return out


def command(material, chart: str, fmt: str, size: tuple[int, int], count: int, extra: str = "") -> str:
    """VCTest's CONVERT of a chart through a session of pisp.codec, the last picture written to OUT."""
    bits, w, h = chart_shape(chart)
    return (f"CONVERT {material.ram(f'chart{chart}.col')} WIDTH {w} HEIGHT {h} FORMAT {'NV12_10_COL128' if bits == 10 else 'NV12_COL128'} "
            f"OUTFORMAT {fmt} OUTWIDTH {size[0]} OUTHEIGHT {size[1]} COUNT {count} BACKEND {NAME} COLORSPACE BT709 OUT {OUT} {extra}")


def pixels(data: bytes, fmt: str, size: tuple[int, int]) -> tuple[np.ndarray, np.ndarray | None]:
    """A written picture as RGB, and its fourth bytes. VCTest writes RGB24 as a PPM, the others as their rows."""
    step, order, _ = LAYOUTS[fmt]
    w, h = size
    if fmt == "RGB24":
        data = data[len(data) - w * h * 3:]
    assert len(data) == w * h * step, f"{len(data)} bytes for {w}x{h} {fmt}"
    quads = np.frombuffer(data, np.uint8).reshape(h, w, step)
    return quads[:, :, list(order)], quads[:, :, 3] if step == 4 else None


def converted(device, material, artifacts, chart: str, fmt: str, size: tuple[int, int], count: int = 3):
    """The chart converted: (the run's facts, the bytes written, RGB, the fourth bytes)."""
    r = vctest(device, command(material, chart, fmt, size, count), 120)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    data = device.download(OUT)
    device.delete(OUT)
    (artifacts / f"chart{chart}-{fmt}-{size[0]}x{size[1]}.raw").write_bytes(data)
    return (r, data, *pixels(data, fmt, size))


def judged(material, chart: str, rgb: np.ndarray, size: tuple[int, int]) -> float:
    """The picture's PSNR against ffmpeg's of the chart at @size, which must be the best of ffmpeg's four readings."""
    bits, w, h = chart_shape(chart)
    least = SCALED_DB if size != (w, h) else TEN_BIT_DB if bits == 10 else SAME_SIZE_DB
    score, how = best_psnr(rgb, references(material, chart, size))
    assert how == READING and score >= least, f"{score:.1f} dB as {how}"
    return score


@pytest.mark.smoke
def test_rows(device, rows):
    """With the block: one converter row for sessions, which reads both column formats and I420 and writes RGB at 24 and
    32 bits. Without it: the backend is there and lists nothing."""
    b = backend(status(device), NAME)
    assert int(b["codecs"]) == len(rows)
    if not rows:
        return
    assert len(rows) == 1
    row = rows[0]
    assert (row["name"], row["kind"], row["session"], row["image"]) == ("raw", "converter", "yes", "no"), row
    assert {"NV12_COL128", "NV12_10_COL128", "I420"} <= set(row["input_formats"].split(",")), row["input_formats"]
    written = set(row["output_formats"].split(","))
    assert {"RGB24", "BGR24", "RGBX32", "BGRX32"} <= written <= set(LAYOUTS), row["output_formats"]
    assert (int(row["max_width"]), int(row["max_height"])) == (4096, 2304)


@pytest.mark.smoke
@pytest.mark.parametrize("fmt", sorted(LAYOUTS))
def test_formats(device, material, artifacts, record_property, block, fmt):
    """The 1080p chart at its own size in each format the chip writes: the colours in the format's order, an alpha byte
    of 255; a format the chip does not list is refused."""
    if fmt not in block:
        assert fmt in D0_ONLY, f"{fmt} is not listed: {block}"
        r = vctest(device, command(material, "8-1920x1080", fmt, (1920, 1080), 1))
        assert r.kv.get("convert.session") == "refused" and r.num("error") == -6, f"{r.kv.get('convert.session')}, error {r.kv.get('error')}"
        return
    r, data, rgb, fourth = converted(device, material, artifacts, "8-1920x1080", fmt, (1920, 1080))
    score = judged(material, "8-1920x1080", rgb, (1920, 1080))
    record_property("picture", f"{score:.1f} dB, {r.num('convert.per_picture_us')} us a picture")
    if fourth is not None:
        record_property("fourth byte", f"{int(fourth.min())} to {int(fourth.max())}")
    if LAYOUTS[fmt][2] == "alpha":
        assert fourth.min() == 255, f"alpha bytes from {fourth.min()}"


@pytest.mark.parametrize("chart, fmt", sorted(FIRST_RUN))
def test_same_bytes_as_the_first_run(device, material, artifacts, block, chart, fmt):
    """On a D0, the bytes the block wrote of the same chart with libpisp's own job, before there was a driver."""
    if backend(status(device), NAME)["interface"] != D0:
        pytest.skip("the first run was a D0's")
    _, data, rgb, _ = converted(device, material, artifacts, chart, fmt, (1920, 1080))
    judged(material, chart, rgb, (1920, 1080))
    assert hashlib.sha256(data).hexdigest() == FIRST_RUN[chart, fmt]


@pytest.mark.parametrize("chart, size", [
    ("8-1920x1080", (960, 540)), ("8-1920x1080", (1280, 720)), ("8-1920x1080", (640, 360)), ("8-1920x1080", (416, 240)),
    ("8-1920x1080", (1920, 540)), ("8-1920x1080", (960, 1080)), ("8-1920x1080", (176, 144)), ("8-1920x1080", (2560, 1440)),
    ("8-1280x720", (1280, 720)), ("8-1280x720", (1920, 1080)), ("8-854x480", (854, 480)), ("8-854x480", (1920, 1080)),
    ("8-3840x2160", (3840, 2160)), ("8-3840x2160", (1920, 1080)), ("8-3840x2160", (640, 360)),
    ("10-1920x1080", (1920, 1080)), ("10-1920x1080", (1280, 720)), ("10-3840x2160", (1920, 1080))],
    ids=lambda v: v if isinstance(v, str) else f"{v[0]}x{v[1]}")
def test_sizes(device, material, artifacts, record_property, baselines, block, chart, size):
    """Other sizes in and out, BGRX32: smaller through the downscaler (also along one axis only, and past its factor of
    eight), larger, a width that ends inside a column, 4K, 10 bits."""
    r, _, rgb, _ = converted(device, material, artifacts, chart, "BGRX32", size)
    score = judged(material, chart, rgb, size)
    record_property("picture", f"{score:.1f} dB, {r.num('convert.per_picture_us')} us a picture")
    baselines.check_near(f"pisp_{chart}_to_{size[0]}x{size[1]}.psnr_db", round(score, 1), higher=True, tolerance=2.0)


def test_rate(device, material, record_property, baselines, block):
    """300 pictures of 1080p into BGRX32: at least 60 a second, and every job found by its interrupt."""
    before = backend(status(device), NAME)
    r = vctest(device, command(material, "8-1920x1080", "BGRX32", (1920, 1080), 300), 120)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    device.delete(OUT)
    after = backend(status(device), NAME)
    jobs, interrupts = (int(after[f"counter.{n}"]) - int(before[f"counter.{n}"]) for n in ("jobs", "interrupts"))
    fps = r.num("convert.fps")
    record_property("rate", f"{fps} pictures a second, {r.num('convert.per_picture_us')} us each; {jobs} jobs, {interrupts} interrupts, "
                            f"the last {after['counter.last_us']} us, the longest {after['counter.longest_us']} us")
    assert r.num("convert.pictures") == 300 and jobs >= 300, f"{r.kv.get('convert.pictures')} pictures, {jobs} jobs"
    assert interrupts >= jobs * 9 // 10, f"{interrupts} interrupts for {jobs} jobs"
    assert fps >= 60, f"{fps} pictures a second"
    baselines.check_near("pisp_1080p.fps", fps, higher=True, tolerance="20%")


def test_two_sessions_at_once(device, material, artifacts, block):
    """Two sessions with different jobs share the block, which is set up again for each: both pictures right."""
    a = device.start("VCTest", command(material, "8-1920x1080", "BGRX32", (1280, 720), 200).replace(OUT, "RAM:hw/pisp.a"))
    b = device.start("VCTest", command(material, "8-1280x720", "BGR24", (1920, 1080), 200).replace(OUT, "RAM:hw/pisp.b"))
    ra, rb = a.wait(180), b.wait(180)
    for r, out, chart, fmt, size in ((ra, "RAM:hw/pisp.a", "8-1920x1080", "BGRX32", (1280, 720)),
                                     (rb, "RAM:hw/pisp.b", "8-1280x720", "BGR24", (1920, 1080))):
        assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
        data = device.download(out)
        device.delete(out)
        judged(material, chart, pixels(data, fmt, size)[0], size)


@pytest.mark.smoke
@pytest.mark.parametrize("clip, pix_fmt, least", [("chart265", "yuv420p", SAME_SIZE_DB - 5), ("chart265-10", "yuv420p10le", TEN_BIT_DB - 3)],
                         ids=["main", "main10"])
def test_behind_the_hevc_decoder(device, material, artifacts, record_property, block, clip, pix_fmt, least):
    """An H.265 stream decoded to BGRX32, 8 bits and 10: rpivid.codec's pictures go to pisp.codec as they are, and every
    picture is the one ffmpeg decodes. It needs an rpivid.codec whose frames start on 128 bytes, and for Main10 one that
    hands out the 10-bit columns."""
    w, h, frames = 640, 360, 8
    r = vctest(device, f"DECODE {material.ram(clip + '.h265')} OUTFORMAT BGRX32 NOHASH OUT {OUT}", 120)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    assert (r.kv.get("decode.backend"), r.kv.get("decode.converter")) == ("rpivid.codec", NAME)
    data = device.download(OUT)
    device.delete(OUT)
    (artifacts / f"{clip}.bgrx").write_bytes(data)
    assert r.num("decode.frames") == frames and len(data) == frames * w * h * 4, f"{r.kv.get('decode.frames')} frames, {len(data)} bytes"
    want = np.frombuffer(ffmpeg("-f", "rawvideo", "-pix_fmt", pix_fmt, "-s", f"{w}x{h}", "-i", str(material.path(clip + ".yuv")),
                                "-vf", "scale=in_color_matrix=bt709:in_range=limited", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"),
                         np.uint8).reshape(frames, h, w, 3)
    got = np.frombuffer(data, np.uint8).reshape(frames, h, w, 4)[..., [2, 1, 0]]
    scores = [psnr(got[k], want[k]) for k in range(frames)]
    record_property("pictures", ", ".join(f"{s:.1f}" for s in scores) + " dB")
    assert min(scores) >= least, f"picture {int(np.argmin(scores))}: {min(scores):.1f} dB"


@pytest.mark.parametrize("clip, frames, key", [("chart265-1080", 90, "pisp_h265_1080p.fps"), ("chart265-10-1080", 90, "pisp_h265_10_1080p.fps"),
                                               ("chart265-10-4k", 30, "pisp_h265_10_4k.fps")], ids=["main-1080p", "main10-1080p", "main10-4k"])
def test_decoding_and_converting_together(device, material, record_property, baselines, block, clip, frames, key):
    """1080p H.265 to BGRX32 at 8 bits and at 10, and 4K Main10, each at its own size, both blocks at work at once:
    every picture, the rate, and no job late or failed."""
    before = backend(status(device), NAME)
    r = vctest(device, f"DECODE {material.ram(clip + '.h265')} OUTFORMAT BGRX32 NOHASH", 180)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    assert r.kv.get("decode.converter") == NAME and r.num("decode.frames") == frames, f"{r.kv.get('decode.frames')} frames"
    after = backend(status(device), NAME)
    for name in ("jobs_failed", "jobs_late"):
        assert after[f"counter.{name}"] == before[f"counter.{name}"], f"{name}: {after[f'counter.{name}']}"
    record_property("rate", f"{r.num('decode.fps')} pictures a second")
    baselines.check_near(key, r.num("decode.fps"), higher=True, tolerance="20%")


@pytest.mark.parametrize("chart", ["8-1920x1080", "8-1280x720"])
def test_i420_input(device, material, artifacts, record_property, block, chart):
    """Planar I420 in, which no decoder here writes but a program may hold: the chart at its own size to BGRX32."""
    _, w, h = chart_shape(chart)
    r = vctest(device, f"CONVERT {material.ram(f'chart{chart}.yuv')} WIDTH {w} HEIGHT {h} FORMAT I420 OUTFORMAT BGRX32 "
                       f"OUTWIDTH {w} OUTHEIGHT {h} COUNT 3 BACKEND {NAME} COLORSPACE BT709 OUT {OUT}", 120)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    data = device.download(OUT)
    device.delete(OUT)
    (artifacts / f"chart{chart}-i420.bgrx").write_bytes(data)
    record_property("psnr", f"{judged(material, chart, pixels(data, 'BGRX32', (w, h))[0], (w, h)):.1f} dB")


@pytest.mark.parametrize("extra, where", [("MISALIGN", "import"), ("", "open")], ids=["a-picture-off-its-boundary", "rgb16"])
def test_refused(device, material, block, extra, where):
    """What the block cannot do is refused with an error and no picture: an input that does not start where it reads
    (VC_ImportFrame() answers NULL), and 16-bit RGB, which it does not write (VCERR_UNSUPPORTED at the open)."""
    fmt = "BGRX32" if extra else "RGB16"
    r = vctest(device, command(material, "8-1920x1080", fmt, (1920, 1080), 1, extra))
    assert not r.passed
    if where == "open":
        assert r.kv.get("convert.session") == "refused" and r.num("error") == -6, f"{r.kv.get('convert.session')}, error {r.kv.get('error')}"
    else:
        assert r.kv.get("convert.session") == "open" and "VC_ImportFrame" in r.kv.get("fail", ""), r.kv.get("fail")


def test_nothing_left(device, rows):
    """The module's end: no session, and no job that failed or was found only at its time limit."""
    b = backend(status(device), NAME)
    assert int(b["sessions"]) == 0, f"{b['sessions']} sessions still open"
    if rows:
        assert (int(b["counter.jobs_failed"]), int(b["counter.jobs_late"])) == (0, 0), b
