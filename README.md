# videocodec-library

> **Releases:** these libraries ship with [Kinora](https://github.com/rondoval/kinora):
> the downloadable `.lha`, its Install script and the bundled documentation are
> published there. This repository is source-only and versioned via git tags.

Hardware video and pictures for AmigaOS on a PiStorm. The Pi's own video
hardware does the work and the 68k stays almost idle: a 1080p video goes straight
into your RTG screen without the 68k touching a pixel. What works depends on the
Pi: see [What works on which Pi](#what-works-on-which-pi).

> **Experimental.** It has run on real hardware in a scripted test cycle, but
> expect rough edges: see [Known limitations](#known-limitations).

---

## What you get

- **Hardware video** for [Kinora](#playing-a-video), the film player these
  libraries come with, and for any other program that uses them.
- **Faster JPEG pictures in every program.** `vcjpeg.datatype` decodes large
  JPEGs in hardware for MultiView, Workbench and anything else that loads
  pictures through datatypes.
- **Screen recording.** `VCGrab` records an RTG screen to an MKV file and grabs
  stills while the Amiga carries on undisturbed.
- **`VCInfo`** checks the video setup and says what to fix.
- **`videocodec.library`** gives programs all of this and more: decoding and
  encoding pictures, encoding H.264, scaling and converting pictures.

---

## What works on which Pi

| | Pi 4, CM4 | Pi 5 | Pi 3 (untested) |
|---|---|---|---|
| **H.264 video,** 8-bit, up to 1920x1080 at 60 fps | yes | no (1) | yes |
| **MJPEG video,** up to 4096x1920 | yes | no | yes |
| **H.265 video,** 8-bit and 10-bit, up to 4096x2304 | yes (2) | yes | no |
| **Screens** that video goes straight to | 16, 24 and 32 bits | 24 and 32 bits | 16, 24 and 32 bits |
| **`vcjpeg.datatype`** | yes | no (3) | yes |
| **`VCGrab`** | yes | no | yes |
| **For programs:** decoding JPEG, PNG, GIF, BMP, TGA and PPM pictures, encoding H.264 and JPEG | yes | no | yes |
| **For programs:** scaling and converting pictures | yes | from I420 and the H.265 decoder's formats to RGB | yes |

1. The Pi 5 has no H.264 decoder. Kinora decodes H.264 up to 720x576 on the 68k
   there.
2. A 10-bit film costs the 68k about 6 ms a picture at 1080p and about 25 ms at
   4K, so a 10-bit 4K film may not reach its full rate.
3. It does no harm there: the JPEG datatype you have loads the pictures.

10-bit films are shown at 8 bits on every Pi. The Pi 5 was tested with the newer
version of its chip (BCM2712 D0); the older one (C0) is supported but untested.

The difference comes from the hardware. A Pi 3, Pi 4 or CM4 has a VideoCore with
codecs of its own, and the Pi 4, CM4 and Pi 5 have a separate H.265 decoder. The
Pi 5's VideoCore has no codecs, so its image processor brings the H.265 pictures
to the screen. Each part has its own codec driver:

| Codec driver | Hardware | Used on |
|---|---|---|
| `videocore.codec` | the VideoCore: everything but H.265 decoding | Pi 3, Pi 4, CM4 |
| `rpivid.codec` | the H.265 decoder | Pi 4, CM4, Pi 5 |
| `pisp.codec` | the Pi 5's image processor: scales and converts H.265 pictures | Pi 5 |
| `hvs.codec` | the display: shows a decoder's pictures without converting them first, for programs that ask for it | Pi 4, CM4, Pi 5, with a `VideoCore.card` that has `videoplane.resource` |

All four are installed on every machine. A driver whose hardware is missing
offers nothing, which is no error.

---

## Requirements

| | Pi 3, Pi 4, CM4 | Pi 5 |
|---|---|---|
| **Emu68** | 26.0 or newer | newer than 26.0, with `mailbox.resource` 1.3 and the `guest-ranges` property in its device tree |
| **`vchiq.device`** | needed | not needed |
| **`dtoverlay=cma`** in `config.txt` | needed | not needed |
| **`dtoverlay=videocore,mem=32`** in `config.txt` | for full-screen video | for full-screen video |
| **`gpu_mem`** in `config.txt` | optional | not needed |

On every Pi:

- **AmigaOS 3.x**; `vcjpeg.datatype` needs AmigaOS 3.2.
- **Picasso96 and an RTG screen** for video.

`vchiq.device` is the link to the VideoCore. It comes with the
[Emu68 driver stack](https://github.com/rondoval/emu68-driver-stack), whose
Install script puts it in `DEVS:`, with `VCHIQInfo`, which checks the link.

### Settings in `config.txt`

The file is on the Pi's boot partition. A Pi 5 needs only the `videocore` line:
the other two are for the VideoCore's codecs, which it does not have.

| Line | Set it on | What it is for |
|---|---|---|
| `dtoverlay=cma` | Pi 3, Pi 4, CM4 | The memory shared with the VideoCore. `vchiq.device` keeps one 336 KiB block there, and Emu68 makes the zone in whole 2 MiB, so `dtoverlay=cma,size=2` is enough and the default 4 MiB is plenty. The zone, and a 2 MiB gap beside it, come out of the Fast RAM below 1 GiB. |
| `dtoverlay=videocore,mem=32` | every Pi | The graphics card's memory, for full-screen video at 24 or 32 bits. With Emu68's default 16 MiB, 1080p plays at about 17 fps. |
| `gpu_mem=128` | Pi 3, Pi 4, CM4, if you need more than the default | The VideoCore's own memory. The default of 76 plays one 1080p video with up to about 10 reference frames (most have 4 or fewer), or records a 1080p screen, and decodes JPEGs up to about 24 megapixels. 128 adds a second video, a video during a recording, up to 16 reference frames, and JPEGs up to about 60 megapixels. Two videos of 16 reference frames need 164. |

`config.txt` is read only when the Pi starts, so press Ctrl-Amiga-Amiga or
power-cycle after changing it.

Memory given to `gpu_mem` is taken from the Amiga: 128 costs it 52 MiB of Fast
RAM. `VCInfo` shows what is free: `gpu_mem` less 25 MiB when nothing plays. A
1080p video uses about 30 MiB, 68 with 16 reference frames, and recording a 1080p
screen about 33.

---

## Installation

Kinora's Install script installs the video libraries, with the player or on
their own. `vcjpeg.datatype` and `VCGrab` are parts of their own: tick them if
you want them. They do nothing on a Pi 5. On the other Pis `vchiq.device` must be
there first, from the driver stack's Install script.

| File | Installed to |
|---|---|
| `videocodec.library` | `LIBS:` |
| `videocore.codec`, `pisp.codec`, `hvs.codec` and `rpivid.codec` (from [rpivid-codec](https://github.com/rondoval/rpivid-codec)) | `LIBS:videocodec/` |
| `VCInfo` | `C:` |
| `VCGrab` and its icon (if ticked) | `SYS:Tools/Commodities/` |
| `vcjpeg.datatype` (if ticked) | `SYS:Classes/DataTypes/` |
| `VCJPEG`, its descriptor | `SYS:Storage/DataTypes/` |

To install by hand, copy the files as above. For `vcjpeg.datatype`, also add
this line to `S:User-Startup`:

```
AddDataTypes SYS:Storage/DataTypes/VCJPEG QUIET
```

Then reboot, and check the setup:

```
VCInfo
```

It checks the library and each codec driver, opens a video session of each,
says what to fix, and ends with `PASS`. A driver with 0 codecs is one that this
Pi has no hardware for. When the VideoCore does not answer, it sends you to
`VCHIQInfo`, the driver stack's check of the link. `VCInfo CODECS` lists what the
hardware can do.

---

## Playing a video

[Kinora](https://github.com/rondoval/kinora), which these libraries come with,
plays video files (Matroska, MP4 and QuickTime, MPEG transport streams) with
their sound and subtitles, the pictures decoded through `videocodec.library`.
Its README has what it plays and how to install it.

[What works on which Pi](#what-works-on-which-pi) has the formats and sizes. In
more detail:

- **H.264:** upright video up to 1080x1920 plays too. The VideoCore refuses larger
  and 10-bit H.264 (error `-8`).
- **H.265:** the README of [rpivid-codec](https://github.com/rondoval/rpivid-codec)
  has the limits, the speed and the memory it needs.

Re-encode the rest on a PC (`scale=-2:1920` for an upright one). This makes an
H.264 file, for a Pi 3, Pi 4 or CM4:

```sh
ffmpeg -i video.mp4 -vf scale=1920:-2 -c:v libx264 -pix_fmt yuv420p -crf 20 -c:a copy video-1080p.mp4
```

---

## Recording the screen

This needs the VideoCore's encoder, so it does not work on a Pi 5.

`VCGrab` is a commodity in `SYS:Tools/Commodities`. Double-click its icon, or
put a copy in `SYS:WBStartup` to have it ready after every boot. Ctrl-Alt-R then
starts recording the RTG screen in front to an MKV file, Ctrl-Alt-S stops, and
Ctrl-Alt-G grabs a still as a JPEG, which costs a recording a picture or two.

Ctrl-Alt-V, or Show in Exchange, opens its settings window:

| Setting | What it does |
|---|---|
| Drawer, Name | Where takes go. Each gets the next free number: `Work:take-0001.mkv`, `Work:take-0002.jpg`. `RAM:grab` until you choose |
| Size | As the screen, or scaled to one of the sizes offered |
| Pictures a second | 1 to 60, and 1080p stops at 30 |
| Bit rate | In kbit/s, up to 25000; 0 lets the encoder choose, about 10000 |
| Time limit | Ends a recording after so many seconds; 0 for no limit |
| Start, Stop and Still key | The hot keys, written like `ctrl alt r`. Leave one empty to have no key for it |

Record, Stop and Still do what the keys do, with the settings the window shows.
Record starts on the screen in front, usually Workbench, with this window in the
picture. Save keeps the settings for good, Use until the next reboot, and Cancel
forgets them. Settings changed during a recording hold from the next take. The
line above the buttons tells how the last take went, or why it could not start.

The icon's tooltypes are the usual ones: `CX_POPKEY` for the key that opens the
window, `CX_POPUP=NO` to start without showing it, as a copy in `SYS:WBStartup`
should, and `CX_PRIORITY`.

From the shell, with its full name, it records one file until `SECONDS` runs out
or you press Ctrl-C, or grabs one still:

```
SYS:Tools/Commodities/VCGrab Work:demo.mkv SECONDS 60
SYS:Tools/Commodities/VCGrab Work:shot.jpg STILL
```

`SIZE 1280x720`, `FPS 25` and `BITRATE 8000` are the settings above, and
`SCREEN name` names a public screen, which must be in front too. These two ignore
what the window saved, so a script does what it says. `CX` starts the commodity
instead, without a window unless you add `CX_POPUP YES`. Its arguments then hold
over the saved settings for that run, and `TO` is optional:

```
Run >NIL: SYS:Tools/Commodities/VCGrab Work:take CX
```

- The recording pauses while another screen is in front, and the file has a
  gap there.
- A crash or a full disk leaves a file that plays up to that point.
- A file stops at about 4 GiB: 55 minutes at the default bit rate, 22 at the
  highest, and often far longer, as a quiet screen takes much less.
- Larger screens are scaled down to 1920x1080.

Not recorded: sound, the mouse pointer (the graphics card draws it, it is not
in the screen's picture), native Amiga screens, and screens whose rows the
VideoCore cannot read (those not of whole 32 pixels: 1366 wide, say). A screen
that flips between bitmaps, as many games do, ends the recording. Where the
Amiga is drawing just as a picture is taken, that picture can show a tear.

---

## Pictures

On a Pi 5 every picture stays with the JPEG datatype you have. On the other Pis
`vcjpeg.datatype` takes baseline JPEGs of about 2 megapixels and more, where the
VideoCore beats the 68k. The time to load a picture on a Pi 4 at
`gpu_mem=192`, against AmiKit's `jfif.datatype`:

| Picture | `jfif.datatype` | `vcjpeg.datatype` |
|---|---|---|
| 1920x1080 | 125 ms | 114 ms |
| 2560x1920 (5 MP) | 335 ms | 171 ms |
| 4000x3000 (12 MP) | 950 ms | 387 ms |
| 6000x4000 (24 MP) | 1930 ms | 601 ms |

Everything else stays with the JPEG datatype you have: smaller, progressive
and CMYK pictures, and any the VideoCore has no memory for: at the default
`gpu_mem`, anything over about 24 megapixels, or over about 3 while a video
plays.

Its descriptor stays in `SYS:Storage/DataTypes/`, not `DEVS:DataTypes/`: it
has to be added after the system's JPEG descriptors to be tried first, and
the line in `S:User-Startup` does that. Delete the line and reboot to go back.

---

## Known limitations

- A video that changes its picture size partway is scaled into frames sized
  for its first picture, so a change between 4:3 and 16:9 stays stretched.
- Two 1080p videos play smoothly in windows. Full screen beside a window keeps
  going, but most of its frames come late.
- BT.2020 films (most 4K and HDR films) look pale: their wide colours and HDR
  curve are not converted.
- If the VideoCore stops answering (a video freezes, a picture fails with
  error `-7`), press Ctrl-Amiga-Amiga. That restarts the Pi and the VideoCore
  with it; `C:Reboot` restarts only the 68k. A crash during a video or a
  recording can cause this.

---

## Troubleshooting

| Symptom | Cause and cure |
|---|---|
| Error `-3` as a video starts | No codec driver plays this video on your Pi: see [What works on which Pi](#what-works-on-which-pi). If the table says yes, `VCInfo` shows which driver is missing or has 0 codecs. |
| `VCInfo` shows a driver with 0 codecs, but this Pi has the hardware | Emu68 is too old for the driver: see [Requirements](#requirements). |
| Error `-6` as an H.265 video starts on a Pi 5 | The screen has 16 bits. Use a 24- or 32-bit screen. |
| `VCInfo` says the VideoCore does not answer | Run `VCHIQInfo`: it checks the link and says what to fix. |
| `VCHIQInfo` says `cma.resource missing` | Add `dtoverlay=cma` to `config.txt`. |
| The VideoCore connection does not come back after a reboot, or after `Avail FLUSH` during a video | Press Ctrl-Amiga-Amiga. If it still does not come back, power off and on. The firmware starts its side of the connection only once per Pi start, and it cannot always be taken over. |
| Error `-8` as a video starts | The H.264 video is 10-bit, 4:2:2 or too large. Re-encode it (see [Playing a video](#playing-a-video)). |
| Error `-2` as a video starts | The VideoCore is out of memory: a second video, one with many reference frames, or a video during a recording. Close the other video, or set `gpu_mem=128` in `config.txt`; `VCInfo` shows what is free. |
| Colours banded on a 16-bit screen | The hardware does not dither. Play on a 24- or 32-bit screen. |

---

## For developers

Kinora's archive's `Developer/` drawer holds the headers, a minimal video player
and picture viewer with their sources (`Examples/videocodec`), and the test
tools (`Tools`). None of it is installed.

In the source repository, [developer-guide.md](developer-guide.md) covers the
API, what each picture format accepts, writing a codec driver, the tools,
building and the hardware tests, and
[docs/architecture.md](docs/architecture.md) explains how it works and why.

## License

BSD-3-Clause (see `LICENSE`). It contains code from Broadcom's `userland`, libvpx
(both BSD-3-Clause) and Raspberry Pi's libpisp (BSD-2-Clause): see `NOTICE`.
