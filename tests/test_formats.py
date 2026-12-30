# SPDX-License-Identifier: BSD-3-Clause
"""The pixel formats beyond the ISP's six (docs/firmware-facts.md, "ISP formats"): each the converter offers, as its
input and as its output through VC_ConvertImage(), against ffmpeg's conversion of the same picture; the rest refused."""
import numpy as np
import pytest

from videocodectest.material import chart_shape, ffmpeg, vyuy_of_uyvy
from videocodectest.pictures import best_psnr, load_ppm, psnr, ref_rgb
from videocodectest.tools import vctest

# The formats the converter reads beyond the ISP's own six and a camera's YUYV and NV12 (tests/test_images.py), each
# with its picture: frame0 at 640x480 in that layout (the harness's material)
INPUTS = {"UYVY": "frame640.uyvy", "NV21": "frame640.nv21", "I422": "frame640.i422", "YVYU": "frame640.yvyu",
          "VYUY": "frame640.vyuy", "RGBX32": "frame640.rgbx", "BGRX32": "frame640.bgrx"}
# What it writes besides the six: ffmpeg's name for the layout of a YUV one, the channel order of a 32-bit RGB one
YUV_OUTPUTS = {"YV12": "yuv420p", "NV12": "nv12", "YUYV": "yuyv422", "UYVY": "uyvy422", "NV21": "nv21", "I422": "yuv422p",
               "YVYU": "yvyu422", "VYUY": "uyvy422"}
RGB_OUTPUTS = {"RGBX32": ((0, 1, 2), 3), "BGRX32": ((2, 1, 0), 3)}
# What it must refuse, VCERR_UNSUPPORTED: the ISP refuses them, reads them wrong (YV12's chroma planes swapped), or has no
# encoding for them (the Amiga's own screen formats); docs/firmware-facts.md.  The 10-bit columns it reads in a session
# only, narrowed by the 68k (docs/architecture.md 5.3): these are image calls
NOT_READ = ("YV12", "ARGB32", "ABGR32", "NV12_10_COL128", "RGB16BE", "RGB15", "RGB15BE", "CLUT8")
NOT_WRITTEN = ("ARGB32", "ABGR32", "NV12_10_COL128", "RGB16BE", "RGB15", "RGB15BE", "CLUT8")
ANY_PICTURE = "frame640.argb"  # bytes enough for any of NOT_READ at 640x480: they are refused before anything reads them
UNSUPPORTED = "-6"
TEN_BIT_DB = 35.0  # the least for a 10-bit chart narrowed to 8 bits and converted at its own size, against ffmpeg's from all 10
LEAST_DB = 30.0  # well under what a right reading gives (45 dB and more), well over a wrong one (11.8 dB, chroma swapped)
IN_W, IN_H = 640, 480
OUT_W, OUT_H = 800, 600


def frame0_src(material):
    """ffmpeg's input arguments for frame0, which every input picture was made from."""
    return ["-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", "1920x1080", "-i", str(material.path("frame0.i420"))]


def frame800_src(material):
    """ffmpeg's input arguments for frame800.i420, the outputs' source."""
    return ["-f", "rawvideo", "-pix_fmt", "yuv420p", "-s", f"{OUT_W}x{OUT_H}", "-i", str(material.path("frame800.i420"))]


def rgb_of(data: bytes, fmt: str, w: int, h: int) -> tuple[np.ndarray, np.ndarray | None]:
    """A converted picture as RGB, read the ISP's way (BT.601 full range) where it is YUV; and its fourth bytes."""
    if fmt in YUV_OUTPUTS:
        if fmt == "VYUY":
            data = vyuy_of_uyvy(data)  # its own inverse: back to UYVY
        out = ffmpeg("-f", "rawvideo", "-pix_fmt", YUV_OUTPUTS[fmt], "-s", f"{w}x{h}", "-i", "-", "-vf",
                     "scale=in_color_matrix=bt601:in_range=full", "-f", "rawvideo", "-pix_fmt", "rgb24", "-", stdin=data)
        return np.frombuffer(out, np.uint8).reshape(h, w, 3), None
    order, extra = RGB_OUTPUTS[fmt]
    quads = np.frombuffer(data, np.uint8).reshape(h, w, 4)
    return quads[:, :, list(order)], quads[:, :, extra]


@pytest.mark.parametrize("fmt", sorted(INPUTS))
@pytest.mark.videocore
def test_input(device, material, artifacts, record_property, fmt):
    """The converter reads @fmt: 640x480 to RGB24, as ffmpeg reads the picture it was made from."""
    r = vctest(device, f"CONVERT {material.ram(INPUTS[fmt])} WIDTH {IN_W} HEIGHT {IN_H} FORMAT {fmt} OUTFORMAT RGB24 "
                       "OUT RAM:hw/format.ppm", 60)
    assert r.passed, f"VC_ConvertImage {r.kv.get('convert.rc')}: {r.kv.get('fail')}"
    data = device.download("RAM:hw/format.ppm")
    (artifacts / f"in-{fmt}.ppm").write_bytes(data)
    device.delete("RAM:hw/format.ppm")
    score, how = best_psnr(load_ppm(artifacts / f"in-{fmt}.ppm"), ref_rgb(frame0_src(material), IN_W, IN_H))
    record_property("psnr", f"{score:.1f} dB as {how}")
    assert score >= LEAST_DB, f"{score:.1f} dB ({how}): {fmt} read wrong"


@pytest.mark.parametrize("fmt", sorted({*YUV_OUTPUTS, *RGB_OUTPUTS}))
@pytest.mark.videocore
def test_output(device, material, artifacts, record_property, fmt):
    """The converter writes @fmt: 800x600 from I420, as ffmpeg reads the source the ISP's way."""
    r = vctest(device, f"CONVERT {material.ram('frame800.i420')} WIDTH {OUT_W} HEIGHT {OUT_H} OUTFORMAT {fmt} "
                       "OUT RAM:hw/format.raw", 60)
    assert r.passed, f"VC_ConvertImage {r.kv.get('convert.rc')}: {r.kv.get('fail')}"
    data = device.download("RAM:hw/format.raw")
    (artifacts / f"out-{fmt}.raw").write_bytes(data)
    device.delete("RAM:hw/format.raw")
    picture, fourth = rgb_of(data, fmt, OUT_W, OUT_H)
    score, how = best_psnr(picture, ref_rgb(frame800_src(material), OUT_W, OUT_H))
    record_property("psnr", f"{score:.1f} dB as {how}")
    if fourth is not None:
        record_property("fourth_byte", f"{int(fourth.min())}..{int(fourth.max())}")
    assert score >= LEAST_DB, f"{score:.1f} dB ({how}): {fmt} written wrong"


@pytest.mark.parametrize("fmt", NOT_READ)
@pytest.mark.videocore
def test_input_refused(device, material, fmt):
    """A format the converter does not read right is refused, VCERR_UNSUPPORTED, not converted wrong."""
    r = vctest(device, f"CONVERT {material.ram(ANY_PICTURE)} WIDTH {IN_W} HEIGHT {IN_H} FORMAT {fmt} OUTFORMAT RGB24 "
                       "OUT RAM:hw/format.ppm", 60)
    assert not r.passed and r.kv.get("convert.rc") == UNSUPPORTED, f"rc {r.rc}, convert.rc {r.kv.get('convert.rc')}"


@pytest.mark.parametrize("fmt", NOT_WRITTEN)
@pytest.mark.videocore
def test_output_refused(device, material, fmt):
    """A format the converter does not write is refused, VCERR_UNSUPPORTED, not converted wrong."""
    r = vctest(device, f"CONVERT {material.ram('frame800.i420')} WIDTH {OUT_W} HEIGHT {OUT_H} OUTFORMAT {fmt} "
                       "OUT RAM:hw/format.raw", 60)
    assert not r.passed and r.kv.get("convert.rc") == UNSUPPORTED, f"rc {r.rc}, convert.rc {r.kv.get('convert.rc')}"


def converters(device, backend: str) -> list:
    """The converter rows @backend lists on this machine: none where its hardware is missing."""
    return [row for row in vctest(device, "CODECS", 30).group("codec") if row["backend"] == backend and row["kind"] == "converter"]


@pytest.mark.parametrize("chart", ["10-1920x1080", "10-1280x720", "10-3840x2160"])
def test_ten_bit_columns_through_a_session(device, material, artifacts, record_property, chart):
    """A converter session reads an H.265 Main10 decoder's columns: the 68k narrows each picture to the 8 bits the ISP
    reads (docs/architecture.md 5.3). A chart at 1080p and 4K, whose columns are whole groups of four, and at 720p,
    whose last two columns the pass takes sample by sample; each against ffmpeg's picture of the 10-bit chart."""
    if not converters(device, "videocore.codec"):
        pytest.skip("no VideoCore converter on this machine")
    _, w, h = chart_shape(chart)
    out = "RAM:hw/format.raw"
    r = vctest(device, f"CONVERT {material.ram(f'chart{chart}.col')} WIDTH {w} HEIGHT {h} FORMAT NV12_10_COL128 "
                       f"OUTFORMAT BGRA32 OUTWIDTH {w} OUTHEIGHT {h} COUNT 3 BACKEND videocore.codec COLORSPACE BT709 "
                       f"OUT {out}", 120)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    data = device.download(out)
    device.delete(out)
    (artifacts / f"chart{chart}.bgra").write_bytes(data)
    picture = np.frombuffer(data, np.uint8).reshape(h, w, 4)[:, :, [2, 1, 0]]
    src = ["-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", f"{w}x{h}", "-i", str(material.path(f"chart{chart}.yuv"))]
    score, how = best_psnr(picture, ref_rgb(src, w, h))
    record_property("psnr", f"{score:.1f} dB as {how}")
    assert how == "bt709/limited" and score >= TEN_BIT_DB, f"{score:.1f} dB as {how}"


def test_a_main10_film_through_the_chain(device, material, artifacts, record_property):
    """An H.265 Main10 stream decoded to BGRA32: the decoder's 10-bit frames go into the converter behind it (the
    VideoCore's, which narrows them, or a Pi 5's image processor, which reads them), and every picture is the one
    ffmpeg decodes. It needs rpivid.codec, another repository's: a machine without an H.265 decoder is not asked."""
    codecs = vctest(device, "CODECS", 30).group("codec")
    if not any(row["name"] == "H265" and row["kind"] == "decoder" and row.get("bit_depth") == "10" for row in codecs):
        pytest.skip("no decoder for 10-bit H.265 on this machine")
    w, h, frames, out = 640, 360, 8, "RAM:hw/format.raw"
    r = vctest(device, f"DECODE {material.ram('chart265-10.h265')} OUTFORMAT BGRA32 NOHASH OUT {out}", 120)
    assert r.passed, f"{r.kv.get('fail')}, error {r.kv.get('error')}"
    behind = "pisp.codec" if converters(device, "pisp.codec") else "videocore.codec"
    assert r.kv.get("decode.converter") == behind, r.kv.get("decode.converter")
    data = device.download(out)
    device.delete(out)
    (artifacts / "chart265-10.bgra").write_bytes(data)
    assert r.num("decode.frames") == frames and len(data) == frames * w * h * 4, f"{r.kv.get('decode.frames')} frames, {len(data)} bytes"
    want = np.frombuffer(ffmpeg("-f", "rawvideo", "-pix_fmt", "yuv420p10le", "-s", f"{w}x{h}", "-i", str(material.path("chart265-10.yuv")),
                                "-vf", "scale=in_color_matrix=bt709:in_range=limited", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"),
                         np.uint8).reshape(frames, h, w, 3)
    got = np.frombuffer(data, np.uint8).reshape(frames, h, w, 4)[..., [2, 1, 0]]
    scores = [psnr(got[k], want[k]) for k in range(frames)]
    record_property("pictures", ", ".join(f"{s:.1f}" for s in scores) + " dB")
    assert min(scores) >= TEN_BIT_DB - 3, f"picture {int(np.argmin(scores))}: {min(scores):.1f} dB"
