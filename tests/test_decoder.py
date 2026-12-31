# SPDX-License-Identifier: BSD-3-Clause
"""The H.264 and MJPEG decoder through VCTest DECODE: bit-exact decodes, refusals, speed, two clients, flush, shapes, a chain."""
import numpy as np
import pytest

from videocodectest.material import TAIL_FRAMES, ffmpeg
from videocodectest.pictures import psnr, y_planes
from videocodectest.tools import assert_nothing_left, vctest

pytestmark = pytest.mark.videocore  # every test here is of the VideoCore's codecs: a Pi 5 has none

CHAINED_LEAST_DB = 40.0  # the chain's luma against ffmpeg's: the converter only repacks it, a wrong picture scores 10 to 15


def decode(device, material, clip, extra="", ref=True, timeout=180):
    """VCTest DECODE of a stream of the material, against its framemd5 unless @ref is False."""
    args = f"DECODE {material.ram(clip)}"
    if ref:
        args += f" REF {material.ram(clip.replace('.h264', '.framemd5'))}"
    return vctest(device, f"{args} {extra}", timeout)


@pytest.mark.smoke
@pytest.mark.covers("VC_OpenSession", "VC_CloseSession", "VC_SendPacket", "VC_Poll", "VC_ReleaseFrame", "VCA_Codec",
                    "VCA_Kind", "VCA_SigTask", "VCA_SigMask", "VCA_InputCount", "VCA_InputSize", "VCA_FrameRateNum",
                    "VCA_FrameRateDen", "VCA_ErrorPtr", "VCA_BackendName", "VCA_ConverterName", "NSCMD_VQ_BULKREAD")
def test_bit_exact(device, material):
    """Three hundred frames of 1080p, every one the same as ffmpeg's, from the VideoCore's decoder with nothing behind it."""
    r = decode(device, material, "clip42.h264")
    assert r.passed, r.kv.get("fail")
    assert r.kv.get("decode.backend") == "videocore.codec" and r.kv.get("decode.converter") == ""
    assert r.num("decode.frames") == 300 and r.num("decode.width") == 1920
    assert r.num("ref.compared") == 300 and r.num("ref.mismatches") == 0


@pytest.mark.smoke
@pytest.mark.covers("VCA_Framed")
def test_bit_exact_framed(device, material):
    """One access unit per packet with timestamps (FRAMED): the same three hundred frames bit exact."""
    r = decode(device, material, "clip42.h264", "FRAMED")
    assert r.passed, r.kv.get("fail")
    assert r.num("ref.compared") == 300 and r.num("ref.mismatches") == 0


@pytest.mark.covers("VCA_Extradata", "VCA_ExtradataSize")
def test_extradata(device, material):
    """The SPS and PPS passed as VCA_Extradata instead of in the stream: the same three hundred frames bit exact."""
    r = decode(device, material, "clip42.h264", "FRAMED EXTRADATA")
    assert r.passed, r.kv.get("fail")
    assert r.num("decode.extradata") > 0
    assert r.num("ref.compared") == 300 and r.num("ref.mismatches") == 0


def test_extradata_large(device, material):
    """A codec configuration over 128 bytes (PAD 200: zeros after the PPS): it goes whole, the frames bit exact."""
    r = decode(device, material, "clip42.h264", "FRAMED EXTRADATA PAD 200")
    assert r.passed, r.kv.get("fail")
    assert r.num("decode.extradata") > 200
    assert r.num("ref.compared") == 300 and r.num("ref.mismatches") == 0


@pytest.mark.covers("VCA_Backend")
def test_backend_named(device, material):
    """The backend asked for by name (VCA_Backend videocore): the same result, on the first 150 frames."""
    r = decode(device, material, "clip42.h264", "FRAMED FRAMES 150 BACKEND videocore")
    assert r.passed, r.kv.get("fail")
    assert r.num("ref.compared") == 150 and r.num("ref.mismatches") == 0


@pytest.mark.covers("VCA_CodecTag")
def test_codec_tag(device, material):
    """VCA_CodecTag avc1, the FourCC of an MP4's H.264: videocore.codec's rows serve every form, so the same frames."""
    r = decode(device, material, "clip42.h264", "FRAMED FRAMES 150 TAG avc1")
    assert r.passed, r.kv.get("fail")
    assert r.kv.get("decode.tag") == "avc1"
    assert r.num("ref.compared") == 150 and r.num("ref.mismatches") == 0


@pytest.mark.parametrize("extra", [pytest.param("", id="native"), pytest.param("OUTFORMAT RGBA32", id="through-isp")])
@pytest.mark.covers("VC_SetAttrs")
def test_resignal(device, material, extra):
    """The session moved to another signal bit after thirty frames (VC_SetAttrsTags(VCA_SigMask)), VCTest waiting for that
    bit only from then on: every frame still comes, so each of the backend's components signals the new bit."""
    r = decode(device, material, "clip42.h264", f"RESIGNAL 30 {extra}", ref=extra == "")
    assert r.passed, r.kv.get("fail")
    assert r.num("resignal.at") == 30 and r.num("resignal.rc") == 0
    assert r.num("decode.frames") == 300


def test_unknown_backend_refused(device, material):
    """A backend that does not exist is refused at once (-3), no hang."""
    r = decode(device, material, "clip42.h264", "BACKEND nosuch", ref=False, timeout=30)
    assert r.rc == 20 and r.kv.get("decode.session") == "refused"
    assert r.num("error") == -3, f"error {r.kv.get('error')}"


def test_decoder_rate(device, material, baselines):
    """The decoder's own rate, no hashing: the baseline of the hardware."""
    r = decode(device, material, "clip42.h264", "FRAMES 300 NOHASH", ref=False, timeout=120)
    assert r.passed, r.kv.get("fail")
    baselines.check_near("decoder_alone.decode.fps", r.num("decode.fps"), higher=True, tolerance="10%")


def test_two_decodes_at_once(device, material):
    """Two decoder sessions on one service, each its own stream (a frame crossing over would show), both bit exact."""
    args = [f"DECODE {material.ram(f'{n}.h264')} REF {material.ram(f'{n}.framemd5')}" for n in ("clip42", "l-base")]
    a = device.start("VCTest", args[0])
    b = device.start("VCTest", f"{args[1]} FRAMED")
    ra, rb = a.wait(180), b.wait(180)
    for r in (ra, rb):
        assert r.passed, r.kv.get("fail")
        assert r.num("ref.mismatches") == 0


def test_mjpeg_one_picture(device, material):
    """A JPEG as one MJPEG packet through the video decoder: the native I420 picture, the end mark with it."""
    r = vctest(device, f"DECODE {material.ram('pic.jpg')}", 60)
    assert r.passed, r.kv.get("fail")
    assert r.num("decode.frames") == 1 and r.num("decode.width") == 1920


@pytest.mark.parametrize("extra", [pytest.param("", id="native"), pytest.param("OUTFORMAT RGBA32", id="through-isp")])
@pytest.mark.covers("VC_Flush")
def test_flush_replays(device, material, extra):
    """VC_Flush() after a hundred frames, the clip again: no frame from before the flush comes after it."""
    r = decode(device, material, "clip42.h264", f"FRAMED NOHASH FLUSH 100 {extra}", ref=False, timeout=120)
    assert r.passed, r.kv.get("fail")
    assert r.num("flush.rc") == 0 and r.num("flush.frames") > 0
    assert r.num("flush.stale") == 0 and r.num("flush.untimed") == 0


@pytest.mark.covers("VC_Flush")
def test_flush_drops_the_pictures_that_waited_for_a_frame(device, material):
    """VC_Flush() while the client holds every one of the decoder's own frames, as a player does whose film stands
    still: the decoder has pictures decoded and no frame to put them in.  None of them comes after the flush, in
    the frames the client gives back around it."""
    r = decode(device, material, "clip42.h264", "FRAMED NOHASH FLUSH 100 UNCONVERTED YUYV STARVE", ref=False, timeout=120)
    assert r.passed, r.kv.get("fail")
    assert r.num("flush.rc") == 0 and r.num("flush.frames") > 0
    assert r.num("flush.stale") == 0 and r.num("flush.untimed") == 0


AGAIN = 3  # ends of stream behind the first, each with a flush and the stream again


def run_frames(r):
    """The frames of each run of DECODE AGAIN, the first included; none may have come after its run's end."""
    assert [r.num(f"run.{n}.late") for n in range(AGAIN + 1)] == [0] * (AGAIN + 1)
    return [r.num(f"run.{n}.frames") for n in range(AGAIN + 1)]


@pytest.mark.parametrize("extra", [pytest.param("", id="native"), pytest.param("OUTFORMAT RGBA32", id="through-isp")])
@pytest.mark.parametrize("packets", [pytest.param("FRAMED", id="framed"), pytest.param("", id="unframed")])
@pytest.mark.covers("VC_Flush")
def test_every_end_gives_all_frames(device, material, packets, extra):
    """The last two pictures of a film, played to the end four times in one session (VC_Flush() between), as a player goes
    back and forth there: both come every time, though the firmware gives up what it holds back at the first end only."""
    r = decode(device, material, "tail.h264", f"{packets} AGAIN {AGAIN} {extra}", ref=extra == "", timeout=60)
    assert r.passed, r.kv.get("fail")
    assert run_frames(r) == [TAIL_FRAMES] * (AGAIN + 1)
    if extra == "":
        assert r.num("ref.mismatches") == 0


@pytest.mark.covers("VC_Flush")
def test_every_end_open_gop(device, material):
    """The same with a stream that starts at a key picture that is no IDR picture: what the codec sends the decoder at an
    end (an end of sequence, which H.264 wants an IDR picture after) costs the next run no frame."""
    r = decode(device, material, "open-gop.h264", f"FRAMED NOHASH AGAIN {AGAIN}", ref=False, timeout=60)
    assert r.passed, r.kv.get("fail")
    frames = run_frames(r)
    assert frames[0] > 0 and frames == frames[:1] * (AGAIN + 1)


@pytest.mark.covers("VCA_OutputFormat", "VCA_ConverterName")
def test_chained_output(device, material, record_property):
    """YUYV, which the H.264 decoder does not write itself: the library puts the VideoCore's converter behind it (the
    chain, as VCCodecInfo.ChainOutputFormats lists it), and the first picture's luma is ffmpeg's."""
    out = "RAM:hw/chained.yuyv"
    r = decode(device, material, "clip42.h264", f"OUTFORMAT YUYV FRAMES 1 OUT {out}", ref=False, timeout=60)
    try:
        assert r.passed, r.kv.get("fail")
        assert r.kv.get("decode.converter") == "videocore.codec", f"converter: {r.kv.get('decode.converter')!r}"
        data = device.download(out)
    finally:
        device.delete(out)
    w, h = int(r.num("frame.first.width")), int(r.num("frame.first.height"))
    luma = np.frombuffer(data, np.uint8, w * h * 2).reshape(h, w * 2)[:, 0::2]
    ref = ffmpeg("-i", str(material.path("clip42.h264")), "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "yuv420p", "-")
    score = psnr(luma, y_planes(ref, w, h, 1)[0])
    record_property("psnr", f"{score:.1f} dB")
    assert score >= CHAINED_LEAST_DB, f"{score:.1f} dB: the chained picture is not the stream's"


@pytest.mark.covers("VCA_Unconverted", "VCA_UnconvertedCount")
def test_unconverted_frames_are_the_decoders_own(device, material):
    """A session opened for YUYV has the converter behind it, but with VCA_Unconverted it hands out the decoder's
    own frames: every picture is bit exact against the reference, which only the decoder's I420 can be."""
    r = decode(device, material, "clip42.h264", "UNCONVERTED YUYV", timeout=120)
    assert r.passed, r.kv.get("fail")
    assert r.kv.get("decode.converter") == "videocore.codec", f"converter: {r.kv.get('decode.converter')!r}"
    assert r.num("decode.converted") == 0 and r.num("decode.unconverted") == r.num("decode.frames") == 300


@pytest.mark.covers("VCK_Presenter", "VCA_Screen", "VCA_SourceRect", "VCA_DestRect")
def test_the_decoders_own_frames_are_shown_on_the_displays_plane(device, material):
    """PRESENT sends each of the decoder's own frames to a presenter over the Workbench screen, and gives it back to the
    decoder when the presenter returns it: every picture is still bit exact, the presenter takes pictures and returns
    frames, and the decoder never runs out.  On a machine whose display has no planes (no hvs.codec row: an older
    VideoCore.card) the presenter does not open, and the run says so."""
    from videocodectest.tools import vctest
    rows = vctest(device, "CODECS", 30)
    assert rows.passed, rows.kv.get("fail")
    planes = any(row.get("backend") == "hvs.codec" for row in rows.group("codec"))
    r = decode(device, material, "clip42.h264", "UNCONVERTED YUYV PRESENT", timeout=120)
    if not planes:
        assert not r.passed and r.num("present.error") != 0, "a presenter opened on a display without planes"
        return
    assert r.passed, r.kv.get("fail")
    assert r.num("decode.frames") == 300 and r.num("present.error") == 0
    assert r.num("present.sent") == 300, f"the presenter took {r.num('present.sent')} of 300 pictures"
    assert r.num("present.returned") >= r.num("present.sent") - 3, "frames the display kept"


@pytest.mark.covers("VCA_Unconverted")
def test_unconverted_and_converted_frames_from_one_session(device, material):
    """VCA_Unconverted changed every 25 pictures while the rig holds a picture: each picture polled after a change is
    of the kind asked for, both kinds come, and only the few the converter held at a change are lost."""
    r = decode(device, material, "clip42.h264", "UNCONVERTED YUYV SWITCH 25 NOHASH", ref=False, timeout=120)
    assert r.passed, r.kv.get("fail")
    switches = r.num("decode.switches")
    assert switches >= 10, f"only {switches} changes"
    assert r.num("decode.converted") >= 100 and r.num("decode.unconverted") >= 100
    assert r.num("decode.frames") >= 300 - 4 * switches, f"{r.num('decode.frames')} of 300 pictures"


def test_tunnel_start(device, material):
    """Six starts through the ISP: each gives its first picture at once and every frame (a bad start order loses about every second one)."""
    for _ in range(6):
        r = decode(device, material, "clip42.h264", "FRAMED NOHASH OUTFORMAT BGRA32", ref=False, timeout=60)
        assert r.passed, r.kv.get("fail")
        assert r.num("decode.frames") == 300
        assert r.num("decode.first_frame_after") < 60


def test_shape_change_through_isp(device, material):
    """A stream that changes from 1080p to 720p, through the ISP: the frames keep the first shape, the picture scaled."""
    r = vctest(device, f"DECODE {material.ram('two.h264')} OUTFORMAT RGBA32 VERBOSE", 120)
    assert r.passed, r.kv.get("fail")
    streams = r.group("stream")
    assert [s["width"] for s in streams] == ["1920"], f"shapes reported: {[s['width'] for s in streams]}"
    assert r.num("decode.frames") == 120


def test_shape_change_native(device, material):
    """The same stream natively: both shapes reported, bit exact on both sides of the change."""
    r = vctest(device, f"DECODE {material.ram('two.h264')} REF {material.ram('two.framemd5')} VERBOSE", 120)
    assert r.passed, r.kv.get("fail")
    assert [s["width"] for s in r.group("stream")] == ["1920", "1280"]
    assert r.num("ref.compared") == 120 and r.num("ref.mismatches") == 0


@pytest.mark.parametrize("clip,par", [("wide.h264", (64, 45)), ("wide-idc.h264", (16, 11))])
def test_pixel_aspect_reported(device, material, clip, par):
    """A 720x576 stream of wide pixels: the pixel aspect from the SPS, an extended one and a predefined one."""
    r = vctest(device, f"DECODE {material.ram(clip)} NOHASH FRAMES 2", 60)
    assert r.passed, r.kv.get("fail")
    assert (r.num("stream.0.par_num"), r.num("stream.0.par_den")) == par


@pytest.mark.covers("VC_ImportPacket")
def test_imported_packets(device, material):
    """Input packets of the program's own memory (VC_ImportPacket()), sent first: the same three hundred frames bit exact."""
    r = decode(device, material, "clip42.h264", "IMPORT 4")
    assert r.passed, r.kv.get("fail")
    assert r.num("decode.imported_packets") == 4
    assert r.num("ref.compared") == 300 and r.num("ref.mismatches") == 0


@pytest.mark.covers("VC_ImportFrame")
def test_imported_frames(device, material):
    """Output frames of the program's own memory (VC_ImportFrame()), their shape from VCA_Width and VCA_Height before
    the stream says it: the same three hundred frames bit exact."""
    r = decode(device, material, "clip42.h264", "IMPORTFRAMES 4 WIDTH 1920 HEIGHT 1080")
    assert r.passed, r.kv.get("fail")
    assert r.num("decode.imported_frames") == 4
    assert r.num("ref.compared") == 300 and r.num("ref.mismatches") == 0


@pytest.mark.smoke
def test_nothing_left(device):
    """No session left, no stray message."""
    assert_nothing_left(device)
