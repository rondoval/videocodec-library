# Release notes - videocodec-library 0.9

- **H.265 films show their picture on a Raspberry Pi 5.** The new `pisp.codec` scales and
  converts them on the Pi 5's image processor: 8-bit and 10-bit films up to 4096x2304, on 24-
  and 32-bit screens. It needs an Emu68 newer than 26.0 (README, "Requirements"), and is
  untested on the older Pi 5 chip (BCM2712 C0).
- **10-bit H.265 films larger than 1080p play on a Pi 4 or CM4,** up to 4096x2304. A 4K film
  may not reach its full rate. This needs the `rpivid.codec` that comes with this release.
- **Films in BT.2020 colours** (most 4K and HDR films) are converted with the right matrix.
  They still look pale, as their wide colours and HDR curve are not converted.
- **On a Pi 5, programs are told at once** that no codec driver does H.264, MJPEG or still
  pictures, and `VCInfo` says that the hardware is not in this machine. Before, both blamed
  the link to the VideoCore. `VCGrab`, which cannot record there, says so too.
- **An Emu68 that is too old no longer crashes when a film or picture is opened:** programs are
  told that there is no codec. Emu68 1.1.0-beta.1 is one of those.
- **The machine's addresses come from the device tree,** so the libraries go on working with an
  Emu68 that lays the machine out in another way.
- **The README has a table** of what works on which Pi, and what each one needs.
- **For programmers:** `VCCS_BT2020` and `VCCS_BT2020_Full` are new values of `VCA_ColorSpace`.
  A 10-bit H.265 decoder now writes `VCF_NV12_10_COL128` instead of `VCF_NV12_COL128`, which
  matters only to programs that ask for the column format by name. The converter reads both.
  The rules for `pisp.codec`'s output frames are in developer-guide.md 2.2.
- **For programmers:** a new kind of session, the presenter (`VCK_Presenter`, with the tags
  `VCA_Screen` and `VCA_Layer`), puts a decoder's frames on a plane of the display, which
  scales and converts them itself: nothing is copied. The new `hvs.codec` serves it where
  `VideoCore.card` has `videoplane.resource`. developer-guide.md 2.6 shows how. Backends: ABI
  1.4.
- **For programmers:** a decoder opened for an RGB format can hand out its own frames instead
  of the converted ones (`VCA_Unconverted`, also with `VC_SetAttrsTags()` while it runs, and
  `VCA_UnconvertedCount`). One session then serves a presenter and, at other times, a window.
  A presenter told that the 68k writes the frames it imports (`VCA_InputCached`, for a software
  decoder's) writes each back from the data cache before the display reads it.
- **For developers:** building needs emu68-common 3.0 and a toolchain image with the headers of
  `mailbox.resource` 1.3, `interrupt.library` 2 and `videoplane.resource`. `NOTICE` has the licences of the code from
  other projects, and goes with every copy of the binaries.


# Release notes - videocodec-library 0.8

- **The codec table says which bit depth each decoder takes.** A decoder that also takes
  10-bit video has a line of its own for it, with the largest picture at that depth, so a
  player can choose among an HLS stream's picture sizes before it opens one. The
  VideoCore's decoders take 8 bits. `VCInfo CODECS` shows it.
- **The last pictures of an H.264 film come every time.** Once a film had played to its
  end, going back and playing to the end again left out its last pictures, and a jump to
  just before the end could show no picture at all. They now come at every end.
- **For programmers:** the new field is `VCCodecInfo.BitDepth`, read with `VC_HAS_FIELD()`.
  A codec can now have a row for each depth; look for one that takes your stream instead of
  stopping at the codec's first. Codec drivers fill it from the backend interface 1.3 on;
  one that does not counts as 8 bits.


# Release notes - videocodec-library 0.7

- **The video libraries come with Kinora.** `videocodec.library`,
  `videocore.codec`, `vcjpeg.datatype`, `VCInfo` and `VCGrab` now have a
  repository of their own and ship in Kinora's archive. Its Install script
  installs them with the player or on their own; `vcjpeg.datatype` and `VCGrab`
  are parts you tick. `vchiq.device` stays in the Emu68 driver stack, whose
  Install script must have put it in `DEVS:` first. Nothing installed before is
  removed. The libraries work as in 0.6.
- **`VCInfo` checks the video side.** It lists the library and each codec
  driver with its codecs and memory, and opens and closes a session of each, so
  a VideoCore that does not answer no longer passes. For the link itself
  (Emu68, `vchiq.device`, the firmware, `gpu_mem`, throttling) it sends you to
  the driver stack's `VCHIQInfo`, which takes over `GCMD` and `DUMP`.
  `COUNTERS` shows the codec drivers' counters. `COMPONENTS` is gone.
- **Decoders that fall behind can skip pictures.** A new tag, `VCA_Skip`, lets
  a player ask a decoder to leave out the pictures no other picture is decoded
  from, or all but the key frames, while it cannot keep up. Kinora's software
  decoder (`ffmpegvideo.codec`) honours it; the VideoCore's decoders keep up
  and ignore it. Codec drivers see it in the backend interface 1.2.
- **A program can tell which codec driver decodes.** Two new tags,
  `VCA_BackendName` and `VCA_ConverterName`, have a session's open write the
  name of the codec driver it went to and of the one whose converter stands
  behind a decoder. Kinora's statistics show them.
- **Pictures of any width convert to RGB.** A converter, or a decoder with one
  behind it, asked for RGB without a size or a pitch took the picture's own width
  for its rows, and refused a width that is not whole groups of 32 pixels (a
  720-pixel-wide film, say). The rows are rounded up by themselves now, as they
  were for YUV.
- **For developers:** the repository builds inside Kinora (`./build.sh` in
  Kinora's root), and its CI is Kinora's. The test suite's Python package is
  `videocodectest`, installed to `share/videocodec-testing/`; `VCTest` has no
  device or sound commands any more.

Versions up to 0.6 shipped from `emu68-vchiq-library` (now `emu68-vchiq-driver`),
with `vchiq.device` and `videocore.audio`, in the Emu68 driver stack.

# Release notes - emu68-vchiq-library 0.6

- **An image call that gives up no longer stops the VideoCore.** A picture
  decode, conversion or JPEG encode that ran past its `VCA_Timeout` closed its
  work in the middle of the picture, and the VideoCore then answered nothing
  more, video and sound included, until Ctrl-Amiga-Amiga. The call now lets the
  picture end first (up to five seconds more) and then returns its timeout.
  Programs that leave the timeout at its default of five seconds were not
  likely to meet this.

- **Video shows its true colours.** Decoded video was converted to the
  screen's colours as if every stream were full-range BT.601, which almost
  none is: black came out dark grey, white light grey, and the colours of HD
  video slightly off. Each stream is now converted by what it says it holds
  (BT.709 or BT.601, limited or full range), and one that says nothing by the
  usual rule: BT.709 from 720 rows up, BT.601 below. Players need no change.

- **For programmers: colour spaces.** `VCStreamInfo.ColorSpace` is now a
  `VCCS_*` value for every decoder (it was the firmware's own number on the
  VideoCore's), and `VCCS_BT709_Full` is new. `VCA_ColorSpace` on a decoder
  session overrules what the stream says; on a converter session it says what
  the YUV input holds, which without it is read as full-range BT.601, as
  before. `VC_ConvertImage()` is unchanged.
- **For programmers: `VCA_DestRect` puts the picture where it says.** The
  rectangle's size was honoured, its position was not: the picture always
  stood at the frame's top left. It now stands where the rectangle says, so a
  player can centre a picture in a screen's bitmap or in a frame of the
  library's own and keep what it drew beside it. This needs a packed pixel
  format; `VCA_KeepAspect` in an I420 frame keeps the shape and puts the
  picture at the top left, as before. `libraries/videocodec.h` has the
  details.
- **For programmers: back to the library's own frames.** A decoder or
  converter session whose output frames were imported (a screen's bitmap)
  can go back to frames of the library's own: give `VCA_OutputCount` with the
  `VC_SetAttrsTags()` that changes the output geometry. Without it the session
  waits for new imports, as before. A player uses this to move its picture
  from a full screen back into a window.
- **For programmers: no constant bit rate.** `VCA_RateControl` with `VCRC_CBR`
  is refused when the encoder session opens, with `VCERR_UNSUPPORTED`. The
  VideoCore's encoder never took it: such a session failed at its first
  picture. `VCRC_VBR` and the default work as before.
- **For developers: the test suite runs on the stack's common harness.** The
  suite in `tests/` builds on emu68-common's `emu68test` (emu68-common 2.4), and
  is started with `tests/run.sh`. What is VideoCore's own is the Python package
  `vchiqtest`, which the build installs to `share/vchiq-testing/` so that a
  codec driver's suite can use it without this repository's sources.
- **For developers: the rigs' output.** `VCTest` and `VPUPlay` print through
  emu68-common's grammar library: each run now also names its `command`, and
  ends with `checks` and `checks_failed` before the verdict.
- **For developers: code gates and traceability.** `tests/run.sh host` checks,
  without an Amiga, that every function has its kernel-doc comment and stays
  within the complexity limit, and writes `tests/TRACEABILITY.md`: every
  library function, device command, tag and VCGrab settings key with the
  tests that cover it: every one of the 74 has a test. For the ten that had
  none, `VCTest` gained `DEVICE` (the device's own commands) and `PROBE` (a
  codec backend's refusals, called directly), and options for the encoder's
  profile, level, rate control and colour space, an image call's timeout, the
  part of a picture a conversion reads, and imported packets and frames.
- **The suite keeps the machine's own files.** Before it first replaces a file
  on the Amiga, it copies the machine's own to `tests/.machine/` on the host.

# Release notes - emu68-vchiq-library 0.5

- **More pixel formats through the VideoCore converter.** Besides I420, the RGB
  formats, NV12 and YUYV, it now reads and writes NV21, planar 4:2:2 (I422), the
  packed 4:2:2 orders UYVY, YVYU and VYUY, and 32-bit RGB without alpha (RGBX32,
  BGRX32), and writes YV12: a camera's or a program's own pictures convert
  without a copy through the 68k. Each was checked against ffmpeg's conversion.
- **For programmers: more format numbers.** `libraries/videocodec.h` also names
  ARGB32, ABGR32, the big-endian and 15-bit RGB formats of Picasso96, CLUT8 and
  the 10-bit column format, for codec drivers to come; the VideoCore refuses them.
- **For programmers: codecs by FourCC.** `VC_CodecOfTag()` tells which codec a
  container's FourCC names (`XVID`, `hvc1`, `DIV3`, ...), so a player needs no
  table of its own, and `VCA_CodecTag` passes it with a session, so that a
  codec driver serving only some forms of a codec is chosen only for those.
  `VCInfo CODECS` shows such a row's FourCC.
- **For programmers: more codec numbers.** `libraries/videocodec.h` names
  MPEG-1, MPEG-2, MPEG-4 Part 2, MS-MPEG4, H.263, VP8, VP9, AV1, VC-1,
  Theora, Cinepak, Microsoft Video 1 and QuickTime Animation, each with how
  its packets are cut and what its extradata holds, for codec drivers to come;
  none decodes them yet.
- **H.265 video shows on screen.** A decoder whose own pictures a program
  cannot draw, the H.265 backend's column pictures, gets the VideoCore
  converter placed behind it by `videocodec.library`: the program opens one
  session, asks for the RGB format and size it wants, and gets them, as it
  does for H.264. `VCTest DECODE` takes `.h265` files and the `H265` encoding
  name, and the example player `VCPlay` plays `.h265` and `.hevc` files.
- **For programmers: what a decoder can be asked for.** `VC_QueryCodec()`
  lists, in a decoder row's new `ChainOutputFormats`, the formats its
  sessions write through that converter, so a program can choose its screen
  format before it opens a session. `VCInfo CODECS` shows them as "chained".
- **For programmers:** backend ABI 1.1 adds `VCB_OutputFrame()`, a session's
  own output frames by index; the frontend imports them into the converter it
  chains. Output frames can be imported into a chained session once
  `VCEV_StreamInfo` came. The column format `VCF_NV12_COL128` is settled.
- **A picture on screen survives a size change.** When an H.265 stream
  changes its picture size, the picture a player still shows stays valid
  until the player gives it back: the converter of the old size stays open
  for it, and closes then.
- **For programmers: a session can change hands.** `VC_SetAttrsTags()` with
  `VCA_SigTask` or `VCA_SigMask` makes the VideoCore signal another task or
  signal from then on, as the H.265 backend already did; a player can hand a
  session to another task.

---

# Release notes - emu68-vchiq-library 0.4

- **Camera pictures on the VideoCore.** The converter now takes a USB
  camera's uncompressed YUY2 and NV12 pictures, so Neptune's USBVideo can show
  a live picture of those modes too. `VCInfo CODECS` lists what the converter
  reads.
- **For programmers:** `VCCodecInfo.InputFormats` names the pixel formats an
  encoder or the converter reads, and others are refused at the open.
  `Formats` is now `OutputFormats`, what a decoder or converter writes.
- **VCGrab** records as before. Its Matroska writer now lives in a project of
  its own, [mkv-writer](https://github.com/rondoval/mkv-writer), which
  Neptune's USBVideo uses too.

---

# Release notes - emu68-vchiq-library 0.3

First public release. Video, JPEG pictures and sound run on the Raspberry
Pi's VideoCore chip, for AmigaOS on a PiStorm with a Pi 4 or CM4, and the 68k
stays almost idle.

**Experimental.** The stack's Install script offers its three parts
(`videocodec`, `videocore.audio`, `vcjpeg.datatype`) unticked. The
[README](README.md) has the setup.

---

## What's in it

- **Hardware video.** The VideoCore decodes H.264 and MJPEG and scales each
  picture to the screen.
- **Faster JPEG pictures in every program.** `vcjpeg.datatype` decodes
  baseline JPEGs of about 2 megapixels and more for MultiView, Workbench and
  anything else that loads pictures through datatypes: twice as fast as
  software at 5 megapixels, three times at 24. Other JPEGs stay with your
  JPEG datatype.
- **Sound through the Pi.** `videocore.audio`, an AHI driver, plays every AHI
  program to HDMI0, HDMI1 or the headphone jack, in stereo or 7.1.
- **Screen recording.** `VCGrab` records an RTG screen to an MKV file, and
  grabs stills, while the VideoCore does the work: 1080p at 30 fps takes about
  5% of the 68k. It is a commodity in `SYS:Tools/Commodities`, with an icon, a
  settings window and hot keys, and works from the shell too.
- **`VCInfo`** checks the setup part by part and says what to fix.
- **`videocodec.library`** gives programs all of this and more: decoding
  JPEG, PNG, GIF, BMP, TGA and PPM pictures, encoding H.264 and JPEG, scaling
  and converting pictures.

---

## Known limitations

- **Needs an Emu68 newer than 1.1.0-beta.1**, with `dtoverlay=cma` in
  `config.txt`: the tagged releases do not have that overlay yet.
- **H.264 is 8-bit, up to 1920x1080** or 1080x1920 upright. Larger or 10-bit
  video plays in software, slowly.
- **Full screen at 1080p needs 32 MiB of RTG memory**
  (`dtoverlay=videocore,mem=32`); with less it plays at about 17 fps.
- **The default `gpu_mem` plays one ordinary 1080p video or records a 1080p
  screen.** Two videos at once, a video during a recording, JPEGs over about 24
  megapixels through `vcjpeg.datatype` and videos with more than about 10
  reference frames need `gpu_mem=128`.
- **If the VideoCore stops answering, press Ctrl-Amiga-Amiga.** That restarts
  the Pi and the VideoCore with it; `C:Reboot` restarts only the 68k. A crash
  during a video or a recording can cause this. If the connection still does
  not come back, power off and on.
- **Not tried yet:** the Pi 3, and the headphone jack and the 7.1 channel
  order by ear.
- `vcjpeg.datatype` needs AmigaOS 3.2.
- `VCGrab` has no sound and no mouse pointer, and ends on screens that flip
  between bitmaps, as many games do.

---

## For developers

The archive's `Developer/` drawer has the headers, a minimal video player and
picture viewer with their sources, and the test tools. The API, the codec
driver interface and the build are in
[developer-guide.md](developer-guide.md), in the source repository.
