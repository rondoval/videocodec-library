# videocodec-library: architecture

How AmigaOS on a PiStorm uses the Raspberry Pi's video hardware through one
codec API, and why the libraries are built the way they are. This document
describes components, tasks, ownership and data paths. Three other places have
the rest:

* the API and the tools: [developer-guide.md](../developer-guide.md);
* what the hardware and its firmware do, with every measured number:
  [firmware-facts.md](firmware-facts.md);
* the details of the code: the comments in the source files.

---

## 1. The layers

```mermaid
flowchart TD
    prog["Programs: players, viewers, encoders"]
    pic["Programs reading pictures"]
    dt["vcjpeg.datatype"]
    lib["videocodec.library"]
    codec["videocore.codec"]
    rpivid["rpivid.codec"]
    pisp["pisp.codec"]
    hvs["hvs.codec"]
    dev["vchiq.device"]
    vpu["VideoCore firmware"]
    hevc["HEVC block"]
    be["PiSP Back End (Pi 5)"]
    card["VideoCore.card: videoplane.resource"]

    prog -->|"VC_* calls"| lib
    pic -->|"datatypes"| dt
    dt -->|"VC_DecodeImage()"| lib
    lib -->|"VCB_* calls"| codec
    lib -->|"VCB_* calls"| rpivid
    lib -->|"VCB_* calls"| pisp
    codec -->|"Exec I/O: mmal, SMEM, GCMD"| dev
    dev -->|"shared memory, doorbell, interrupt"| vpu
    rpivid -->|"registers, interrupt"| hevc
    pisp -->|"registers, interrupt"| be
    lib -->|"VCB_* calls"| hvs
    hvs -->|"VP_* calls"| card
```

| Binary | Installed in | What it is |
|---|---|---|
| `videocodec.library` | `LIBS:` | The library programs open. It offers sessions (decoder, encoder, converter, presenter) and three blocking image calls, and knows no hardware. |
| `videocore.codec` | `LIBS:videocodec/` | The backend for the VideoCore firmware's codecs, on a Pi 4 or CM4 (section 5). |
| `pisp.codec` | `LIBS:videocodec/` | The backend for the Raspberry Pi 5's image processor. It converts the H.265 decoder's pictures to RGB (section 9). |
| `hvs.codec` | `LIBS:videocodec/` | The backend for the display's planes. It shows the decoders' pictures as they are, scaled and converted by the display (section 10). |
| `vcjpeg.datatype` | `SYS:Classes/DataTypes/` | A `picture.datatype` subclass that decodes large JPEGs on the VideoCore (section 6). |

Three components of the diagram are in other repositories. `vchiq.device`, the
transport to the VideoCore, belongs to the Emu68 driver stack.
`rpivid.codec` (`rpivid-codec`) is the backend for H.265.
`videoplane.resource` is part of the RTG driver, `VideoCore.card`.

Each layer uses only the public header of the layer below, and the build
enforces this: the frontend's target has no vchiq or MMAL include directory, and
`videocore.codec` gets only the public header of `vchiq.device`.

---

## 2. The hardware

| Hardware | Used for | Driven by |
|---|---|---|
| The VideoCore and its firmware (Pi 4, CM4) | H.264 and MJPEG decoding, still pictures, H.264 and JPEG encoding, scaling and colour conversion | `videocore.codec`, with messages to the firmware |
| The HEVC block (Pi 4, CM4, Pi 5) | H.265 decoding | `rpivid.codec`, through registers |
| The PiSP Back End (Pi 5) | scaling and colour conversion | `pisp.codec`, through registers |

The firmware's codecs are components with ports: `ril.video_decode`,
`ril.image_decode`, `ril.video_encode`, `ril.image_encode`, and `ril.isp` for
scaling and conversion. A client controls them with MMAL (Multimedia Abstraction
Layer), a protocol of messages and data transfers, sent over VCHIQ (VideoCore
Host Interface Queue).

Two properties of the machine shape the whole design:

* **Hardware video needs an RTG screen.** None of this hardware can access the
  Amiga's Chip RAM.
* **A video overlay needs a `VideoCore.card` with `videoplane.resource`.** With it
  the display shows a decoder's YUV pictures on a plane over the screen
  (section 10). Without it the RTG driver has no layer for YUV pictures: every
  picture must be converted to RGB and end up in an RTG bitmap (5.4).

---

## 3. The link: vchiq.device

`videocore.codec` opens `vchiq.device` once per service: `mmal` for the
components, `SMEM` for shared memory (5.6), and `GCMD` for questions to the
firmware, such as the free codec memory. It relies on these properties:

* Everything in shared memory is little-endian, and the MMAL structures have the
  ARM's alignment.
* The data of a transfer (a "bulk") can be anywhere in Fast RAM, with any
  alignment. Only memory that the VideoCore addresses itself must be in the
  lowest GiB (5.6).
* Messages and bulks of a service arrive in the order in which they were sent.
* The connection survives a reset of the Amiga. The firmware accepts it only
  once per start of the Pi, so the device keeps it.

**Resets.** Closing a service does not stop its components. If the Amiga were
reset with a session running, the components would stay on the VideoCore and
block the next connection. `videocore.codec` therefore has a reset guard of its
own. It runs before the one of `vchiq.device` and stops the components of every
session while the link still works. It keeps the session locks until the reset,
so that no client can start anything. It frees no memory, because a client's task
may still be writing to it.

The guard needs a task, so it does not run for a reset that arrives in an
interrupt. That is a keyboard reset, which restarts the Pi as well. A Guru
runs no guard at all: the components then stay until the next keyboard reset.

---

## 4. videocodec.library

### 4.1 Sessions and objects

A session is a decoder (packets in, frames out), an encoder (frames in, packets
out) or a converter (frames in, frames out). It never blocks: the library signals
the client's task, and `VC_Poll()` returns the next item. There are no callbacks,
and library code runs in the client's task only during its calls.

Each side of a session has a fixed set of objects. Their memory belongs to the
library or is imported from the client, for example a screen bitmap. No data is
copied: the client fills the input objects, the hardware writes the output
objects, and each object has one owner at a time.

```mermaid
flowchart LR
    subgraph Input
        fill["Client fills"] -->|"VC_SendPacket()"| read["Hardware reads"]
        read -->|"VCIT_PacketReturned"| fill
    end
    subgraph Output
        write["Hardware writes"] -->|"VCIT_Frame"| use["Client uses"]
        use -->|"VC_ReleaseFrame()"| write
    end
```

A client can open a decoder with an output format but no size, for example a
player that chooses the screen mode from the size of the film. The session then
reports the stream's shape first. The client sets the output geometry and imports
its frames before its next poll, and the conversion starts.

**The chain.** Not every decoder writes the format that the client asks for. The
H.265 decoder, for example, writes only its own column format. The library then
places a converter behind the decoder:

```mermaid
flowchart LR
    pk["Client's packets"] --> dec["Decoder session"]
    dec -->|"its frames, imported"| conv["Converter session"]
    conv --> fr["Client's frames"]
```

* The converter can come from another backend. It must read a format that the
  decoder writes, and write the one that the client wants.
* It is opened when the shape of the stream is known. The decoder's frames are
  imported as its input, so nothing is copied.
* The client sees one session. `VC_Poll()` passes the frames on, in the client's
  task: from the decoder to the converter and, once read, back.
* The end of the stream passes through the converter as well, so
  `VCEV_EndOfStream` comes after the last picture.
* When the stream changes its shape, a new converter is opened. The old one stays
  open until the client has returned all its frames.
* A client that shows the decoder's frames itself (a presenter, section 10) asks
  for them unconverted with `VCA_Unconverted`. The converter is closed, and
  `VC_Poll()` hands out the decoder's own frames. The client can change back at
  any time, so one session serves both a window (converted pictures) and the
  display's plane (the decoder's own). Frames that the client holds stay valid
  across the change; `VC_ReleaseFrame()` returns each to the session it came
  from. The change sends no `VCEV_StreamInfo`. A decoder that writes the
  client's format by itself, as the VideoCore's does through its own scaler, has
  no such frames. So an open that asks for them (`VCA_Unconverted` or
  `VCA_UnconvertedCount`) gets the decoder with its native output and a
  converter behind it there too.
* `VC_QueryCodec()` uses the same choice to report the formats that a chain adds
  to a decoder (`ChainOutputFormats`). A client can therefore choose its format
  before the open, and the open agrees.

**Bit depth.** A row of the codec table is for one bit depth, because the limits
and the output format of a decoder can depend on it. A player can use this to
choose among several versions of a film before it opens one. The open itself does
not know the depth of the stream yet: the backend refuses a stream past its limits
when the header arrives. The exception is a client that asks for a column format
by name. It gets the decoder that writes this format, without a converter, and a
film of the other depth is refused.

Every structure that a client sees starts with its size and grows only at its end.

### 4.2 Backends

A backend is an Exec library named `<name>.codec` in `LIBS:videocodec/`, just as
Picasso96 loads `*.card` and AHI loads `*.audio`.

* **Discovery.** The library opens every `*.codec` file in the `videocodec` drawer
  of every `LIBS:` directory, and keeps those with the major version of this ABI.
  This needs DOS, so it happens at the first use by a Process. A plain Task gets
  only `videocore.codec`, by name. Backends stay open until the library is
  expunged.
* **Choice.** Each row of a backend's codec table has a priority: 50 for hardware,
  0 for software. The row with the highest priority is used, or the backend that
  the program names. For converters and encoders, a row that handles the formats
  asked for is preferred. A software converter can therefore add formats that the
  hardware lacks. If no row handles them, the best row is used anyway, so that its
  error says why. A row can also be limited to one form of a codec, given by its
  FourCC.
* **The ABI** is stable and documented for third parties: register calls,
  structures that start with their size, and functions added only at the end. The
  library parses all tags, so a backend receives a parameter structure.
* **Idle.** When the last program closes the library, each backend releases what
  it keeps between calls for speed. This may wait for the hardware, which an
  expunge must not do, as Exec can run it when memory is low.

### 4.3 Image calls

`VC_DecodeImage()`, `VC_EncodeImage()` and `VC_ConvertImage()` process one picture
in one blocking call, in the caller's buffers. The library recognises the picture's
codec and makes one call to the backend. The backend decides how the picture is
made, because that depends on what its hardware can write and what it must never
receive. Still pictures are available only through these calls.

---

## 5. videocore.codec

The client for the VideoCore's codecs. On a machine whose device tree has no link
to the VideoCore (a Pi 5) its codec table is empty. The library then reports that
no backend supports the codec, instead of opening sessions that must fail. The table
is also empty when the backend was built with Emu68's inline cache opcodes
(`EMU68_FORCE_LVO_CACHE_OPS=OFF`, which no release is) and this Emu68 does not have them, as
they would crash the machine there.

### 5.1 Structure

```mermaid
flowchart TD
    vcb["Backend ABI"] --> image["Image calls"]
    vcb --> core["Session core"]
    image --> core
    core --> kinds["Kinds: decoder, still, converter, encoder"]
    core --> mmal["MMAL client: components, ports, buffers, events"]
    kinds --> mmal
    mmal --> smem["SMEM client: imports"]
    mmal --> link["Link: request pool, receive task"]
    smem --> link
    link --> dev["vchiq.device"]
```

* **The session core is the same for all kinds.** It opens, closes, imports, sends,
  polls and releases. Where the kinds differ, it calls a table of operations. The
  still kind is used only by the image calls.
* **Each object has its own MMAL buffer header,** both for the backend's memory and
  for memory imported from the client. The objects of a side are attached to its
  port when it starts. Like an IORequest, a buffer belongs to the caller.
* **The `mmal` service stays open** from the first session or image call until the
  backend becomes idle, because opening it for each call would be slow.

### 5.2 Tasks and locks

| Task | Does |
|---|---|
| The client's | Runs the calls of the backend ABI. It sends a request and sleeps until the reply has been handled |
| The receive task | Keeps read requests posted, and handles every reply, returned buffer, event and finished bulk. It never waits for a request |

| Lock (in this order) | Held for | Why |
|---|---|---|
| Image lock | a whole image call | One still picture at a time: several at once can use up the firmware's memory (section 7) |
| Session lock | every other call | One call at a time works on the sessions. An image call waits for its picture without this lock, so a video plays on meanwhile |
| MMAL lock | inside the MMAL client, which releases it while it sleeps | Shared with the receive task |

* **Bulks are matched by their order.** Every bulk that the VideoCore announces is
  therefore received, wanted or not, and none overtakes another. A message and the
  bulk for it are sent directly one after the other.
* **Nothing the VideoCore sends is trusted.** Handles are compared, never used as
  addresses. A reply carries the number of its request, so one that arrives too
  late is dropped.
* **A VideoCore that stops answering costs one timeout.** After the first missing
  reply all further calls fail at once. Closing a session then does not wait for
  each port and component.
* **Closing the service** waits until all requests have returned. Until then the
  receive task stays, and the service cannot be opened again.

### 5.3 Decoder, converter, encoders

**The decoder** delivers I420 frames directly. For any other output, the VideoCore
connects it to its scaler and converter, the ISP. Such a connection inside the
VideoCore is called a tunnel. Only the finished RGB picture reaches the client's
memory.

```mermaid
flowchart LR
    pk["Client's packets"] --> dec["ril.video_decode"]
    dec -->|"native I420"| fr["Client's frames"]
    dec ==>|"tunnel"| isp["ril.isp"]
    isp -->|"RGB"| out["Client's frames or a screen bitmap"]
```

The decoder reports the shape of the stream with an event, and the output is set up
only then. If the shape changes later, native frames are replaced once the client
has returned them all. In a tunnel the ISP follows the change by itself, because
the pictures in it describe themselves.

**The converter** is the ISP alone, with pictures in and out.

**The encoders** take pictures and deliver H.264 or JPEG. For RGB input or another
size, the H.264 encoder gets the ISP in front of it, again through a tunnel:

```mermaid
flowchart LR
    sc["Client's RGB frame, or a screen bitmap"] --> isp["ril.isp"]
    isp ==>|"tunnel"| enc["ril.video_encode"]
    enc -->|"H.264"| pk["Client's packets"]
```

The client gets its frame back when the ISP has read it. If the encoder is behind,
the frame stays away longer, which is how a recorder notices. Such a session cannot
be flushed, because the pictures inside the tunnel cannot be removed safely.

**10-bit input.** The ISP reads only 8 bits, so the frames of a 10-bit H.265 decoder
are the one case where the 68k touches the pixels. Each input frame of such a
converter session has a second, 8-bit picture. When the client sends the frame, the
68k writes the upper eight bits of every sample to it, and the ISP reads that. The
client's 10-bit picture can therefore be outside the memory that the VideoCore
addresses. An image call has no such second picture and refuses the format.

**Colours.** The ISP converts YUV to RGB as full-range BT.601, whatever it is told.
It does accept a matrix that it applies first. The session uses this matrix to
convert the picture from its own colour space, so that the fixed conversion then
gives the right colours. The colour space comes from the H.264 stream itself, from
the client for a converter, and is always full-range BT.601 for a JPEG. Behind
another backend's decoder, the library passes the stream's colour space on.

### 5.4 The display path

An RTG bitmap in the graphics memory is a valid target for the VideoCore: it is
within the memory that the VideoCore addresses, has the same address there, and needs
no cache maintenance.

* **Full screen.** The bitmap is imported as the session's output frame, and the ISP
  writes the picture into it. The 68k only exchanges a few messages per picture.
  Picasso96 keeps only the displayed bitmap in graphics memory. A player therefore
  uses one bitmap that is several pictures tall, and scrolls to the part that is
  complete. The scroll call waits for the display with a busy loop, so a player
  makes it in a second process with a lower priority.
* **In a window** the ISP cannot write to the bitmap, because it is shared with other
  windows. It fills frames in Fast RAM, and Picasso96 copies each one into the window.
  This is the one copy by the 68k in the display path.

### 5.5 Image calls

```mermaid
flowchart LR
    bytes["Caller's bytes"] --> check{"Whole header checked"}
    check -->|"refused"| err["Error: the VideoCore never sees it"]
    check -->|"fine"| pk["Backend's own packets"]
    pk --> dec["Image decoder"]
    dec -->|"it can write this"| pic["Caller's picture"]
    dec -->|"otherwise"| frame["Backend's frame"]
    frame --> conv["Converter"]
    conv --> pic
```

An image call runs the backend's own sessions on the caller's memory.

* **Everything is checked first,** because a still picture must not fail while it is
  being decoded (section 7). The whole header is read before a session opens. A picture
  whose data ends too early is refused as well.
* **The compressed bytes are copied** into the backend's own packets. The copy is
  short compared with the call. Without it, small, unaligned or Chip RAM data would
  need a path of its own.
* **One picture at a time.** Calls wait for each other, and the timeout of a call
  starts when it is its turn. When the timeout runs out, the call still lets its picture
  finish before it closes the session.
* **The components are kept** after a successful call, disabled and without memory, for
  the next one. They are destroyed when the backend becomes idle.
* **A picture that the VideoCore cannot write in place,** for example one that does not
  start on a cache line, is made in the backend's frame and copied by the 68k.

### 5.6 Zero copy

Normally the firmware has a copy of every port buffer in its own memory (`gpu_mem`)
and transfers the data as a bulk. With zero copy the client's buffer is imported
through the `SMEM` service, and the VideoCore works in it directly.

```mermaid
flowchart TD
    start["A port starts"] --> worth{"Worth importing?"}
    worth -->|"pictures, large packets"| fits{"Does every buffer qualify?"}
    worth -->|"anything else"| bulk["Bulk"]
    fits -->|"yes"| imp["Import each one"]
    fits -->|"no"| bulk
```

* **Worth importing** are pictures and the large packets of camera streams. For
  smaller packets and for the output of an encoder, an import costs more time than it
  saves.
* **A buffer qualifies** if it is in the memory that the VideoCore addresses, at most
  the lowest GiB, and not in Chip RAM. `vchiq.device` gives the bounds. If the
  VideoCore writes to the buffer, it must also consist of whole cache lines, except in
  graphics memory. The backend's own frames always qualify.
* **All or none:** the buffers of a port are either all imported or all transferred.
* **Ownership.** The memory goes back to its owner only after the VideoCore has
  confirmed that it has released it.
* **The gain** is on the VideoCore's side: no copy in `gpu_mem` and no transfer. The
  68k copies nothing in either case.

---

## 6. vcjpeg.datatype

datatypes.library chooses one class for a file and tries no other if that class
fails. The class therefore decides twice: quickly when the file is recognised, and
finally when the object is created.

```mermaid
flowchart TD
    file["A file is recognised"] --> fn{"Recognition function: ours?"}
    fn -->|"no"| next["The next descriptor"]
    fn -->|"yes"| new["New object: read the file, decode on the VideoCore"]
    new -->|"decoded"| done["Picture"]
    new -->|"refused, no memory, timeout"| soft["Second object for the same file: the function says no"]
    soft --> next2["The system's JPEG class"]
    next2 --> copy["Its pixels read into the same buffer"]
    copy --> done
```

* **The recognition function** reads the file up to the JPEG's frame header. It
  leaves these to the other classes: every JPEG that the VideoCore cannot decode,
  small pictures, which the 68k decodes faster, and all files while the VideoCore does
  not answer. It runs in whatever task examines a file, so it keeps no state.
* **The descriptor must be tried before the system's JPEG descriptors.** The order
  depends on when it is added, so `S:User-Startup` adds it, after the system's.
* **Creating an object** reads the whole file and decodes it into picture.datatype's own
  buffer if the VideoCore can use that, otherwise into a buffer of the class.
* **The hand-over to software** is for what the function cannot foresee: a refusal by
  the backend, no memory, a timeout. The class then opens a second object for the same
  file. The function recognises its task and says no, so the system's class decodes the
  picture. After a timeout or a failed link, every JPEG goes to software until the class
  next closes the library.
* **`videocodec.library` stays open** while pictures keep coming, so that the image calls
  can keep their components. A task closes it a few seconds after the last picture,
  which gives the memory back to the VideoCore. An expunge never waits for this task: it
  asks the task to end, and is refused until it has.

---

## 7. Rules from the firmware's limits

The firmware refuses almost nothing. Beyond its limits it delivers wrong pictures or
none, and some errors stop it until the Pi restarts. The backend must therefore know
the limits. This table has the rules; the last column names the section of
[firmware-facts.md](firmware-facts.md) with the behaviour behind them. `AGENTS.md`
lists what must never be done.

| Rule | Facts |
|---|---|
| The backend checks the profile and the size of an H.264 stream itself | 1 |
| A decoder starts at a size that no stream has, so that it always reports the real one | 1 |
| The pixel aspect is read from the stream, not from the decoder | 1 |
| Every end mark goes with an end-of-sequence unit, so that the decoder gives up its last pictures every time | 1 |
| A JPEG for the video decoder is one packet, marked as a whole picture | 1 |
| The tunnel behind a decoder passes the decoder's own opaque pictures, not I420 | 2 |
| The output of the ISP runs, with its frames queued, before the tunnel starts | 2 |
| Only the ISP's end of a tunnel is flushed | 2 |
| Pictures whose rows the ISP cannot use go through a frame of the backend | 2 |
| The ISP gets a matrix for the colour space of the picture (5.3) | 2 |
| The whole header of a still picture is checked before a session opens, and run-length TGAs are refused | 3 |
| Metadata before a JPEG's frame header is left out if the header would otherwise come too late | 3 |
| Kept components are expected not to report a picture of the same size as the last | 3 |
| Very large pictures are imported, as one transfer cannot hold them | 3 |
| One image call at a time (5.2) | 4 |
| The memory a decoder needs is compared with the free codec memory first. If the size of the picture does not come after enough input, the session fails | 4 |
| Components are stopped before the Amiga resets (section 3) | 5 |

---

## 8. Design decisions

| Decision | Why |
|---|---|
| The MMAL client is 68k code on `vchiq.device`, not ARM code in Emu68 | It follows the driver stack: drivers are 68k code, and Emu68 needs nothing for it but its own `cma` overlay |
| The API is independent of the hardware | MMAL is too low-level for programs and exists only on the VideoCore. The same API serves the HEVC block, the PiSP and software codecs |
| An image call is one call to the backend | How a picture is made depends on the hardware, so the library need not know its rules |
| Backends are files in a drawer, found by scanning | A third party installs one file; this is the AmigaOS convention for plug-ins |
| Each codec row has a priority, and a program can name a backend | Hardware is preferred without any settings for the user |
| Signals and polling, no callbacks | No client code runs in library tasks, and it fits the main loop of players and games |
| Zero copy on both sides, with bulk transfers as the fallback | The 68k is the scarce resource. Memory that cannot be imported still works |
| RGB output comes through a tunnel | The decoder's pictures then never leave the VideoCore |
| 10-bit pictures are narrowed in the converter, not in the H.265 decoder | The decoder delivers what the hardware wrote. Only a converter that reads 8 bits pays for the conversion; the PiSP reads 10 |
| One version for the whole repository | One release, one number |

---

## 9. pisp.codec

A Raspberry Pi 5 has the HEVC block, but its firmware has no codecs and no ISP
component. Without another converter, the H.265 decoder's pictures could not reach a
screen, as the 68k is too slow to convert them. The Pi 5 has such a converter: the Back
End of its image signal processor (PiSP). It reads a picture from memory, scales and
converts it, and writes it to memory. `pisp.codec` drives it directly, through registers
and an interrupt.

### 9.1 What it offers

One codec row: a converter for sessions, with the priority of hardware. It has no image
calls.

| | |
|---|---|
| Reads | the H.265 decoder's columns, 8 and 10 bits, and I420 |
| Writes | 24- and 32-bit RGB. The formats with alpha need the newer chip (BCM2712 D0) |
| Size | up to 4096x2304, or another shape with as many pixels. The part to convert counts, not the frame, as decoder frames can be wider than the picture |
| Scales | a part of the input to any size from 16x16: up to 16 times larger, or smaller |
| Colours | BT.601, BT.709 and BT.2020, limited and full range |

It cannot write 16-bit RGB. On a 16-bit screen the library finds no converter for an
H.265 film, and the session is refused. For BT.2020 only the matrix is applied: the wide
colours and the HDR curve are not converted.

The older chip (C0) has no 32-bit output. There the block writes a 4:2:2 picture of
twice the width, whose bytes are in the places of 32-bit pixels. The fourth byte is
then a copy of another one, so the formats with alpha are not offered.

Without the block, or with an unknown version of it, the codec table is empty. So it is in a build
with the inline cache opcodes on an Emu68 without them.

### 9.2 Structure

```mermaid
flowchart TD
    vcb["Backend ABI"] --> session["Sessions: frames, events"]
    session --> plan["Plan: the geometry of a session"]
    plan --> job["Job builder: registers and tiles"]
    vcb --> engine["Engine: one job at a time"]
    engine --> session
    engine --> hw["Hardware: clock, start, stop"]
```

* **The job builder** turns a conversion into register values and tiles. It accesses no
  hardware and allocates no memory, so the host tests can compare its results with those
  of libpisp, from which it is ported (9.6).
* **The plan** is made once, when the geometry of a session is set. It has the layout of
  the frames, the place of the picture, and the finished job.
* **The engine** runs the jobs of all sessions, and is the only part that starts one.

### 9.3 Finding and starting the block

The device tree describes everything that depends on the board: the registers, the
interrupt, the clock, the IOMMU and the memory that the block can access. If anything is
missing, there is no block.

The order of the start is fixed:

1. **Claim the block,** so that no other driver uses it.
2. **Check the IOMMU.** If it translates addresses, the block cannot be used. The IOMMU
   also serves other blocks, so its settings are only read.
3. **Switch the clock on** through the firmware, and read its state back. Without a
   clock, an access to a register can stop the 68k for good.
4. **Read the version,** which must be a known one.
5. **Stop a job** that may still be running, and clear the interrupts.

To stop the block, the clock is restored to its previous state and the claim is
released.

The block is started for the first session and stopped when the backend becomes idle.
The library also reads the codec table long before a session, and the table depends on
the version. The first time, the block is therefore started briefly to read it.

If the Amiga were reset during a job, the block would write to memory that then belongs
to something else. A reset guard stops the job.

### 9.4 Jobs

A job converts one picture. It consists of the register values, the addresses of the
input and the output, and a list of tiles. The block works in tiles, whose
width is limited; each tile has a record with its position and scaling phase.

As the plan already has the finished job, a further picture needs only new addresses.
The registers are written again only after a job of another session.

| Task or handler | Does |
|---|---|
| The client's task | Makes the calls of the session. Starts a job directly if the block is idle, without a task switch |
| The interrupt server | Clears the interrupt and signals the engine's task |
| The engine's task | Returns the frames of a finished job, signals the client and starts the next job. A timer also wakes it, to detect a job that does not end |

The sessions take turns. One semaphore protects the start and stop of the block; a
second one, taken after it, protects everything else.

**Errors.** A job has a time limit:

* If the block is idle at the limit, the job has finished and only its end was missed. The
  picture is delivered, and a counter records it.
* If the block is still busy, the job is stopped and its session fails.
* If the block cannot be stopped, it may still write to memory. It is then not used again
  until the next reset. All sessions fail, no new one opens, and the frames and tiles of
  the backend are not freed.

**Caches.** The block bypasses the 68k's caches. Before a job, the input is written back
to memory, and the output is written back and removed from the cache.

### 9.5 Sessions and frames

Input and output frames are the backend's own or imported from the client, without a
copy in both cases:

* **Input.** Behind a decoder, the library imports the decoder's frames.
* **Output.** A player imports the parts of a screen's bitmap. An imported frame belongs
  to the client until it is released for the first time.

A buffer that the block cannot use, because of its alignment or its address, is refused
when it is imported. A picture is thus never read or written wrongly. The rules are in
the developer guide, section 2.2. They also limit the position of the picture in a frame.
If the session chooses the position, it moves the picture left to the next possible one.
If the client chooses it, a wrong position is refused, so that the picture is never in
another place than the client expects.

When the client changes the output, the session waits for its running job and makes a new
plan. If the new geometry is refused, the old one stays. Frames that the client still has
are freed when it returns them, and new ones are made or imported before the next picture.

### 9.6 Differences from libpisp

| Difference | Why |
|---|---|
| One input, one output, no mirroring, no compression | A converter needs no more |
| On a C0 the colour matrix is split between two stages | The C0's offsets have too few bits for limited-range blue in one stage |
| The averaging filter is calculated in whole numbers | No floating point on the 68k. A few coefficients differ by one step |
| The downscaler has phase 0 in a direction that is not reduced | The specification asks for it; libpisp sets a whole pixel |
| The session gives the strides of a column picture | libpisp assumes another layout than the HEVC block's |
| The downscaler is used for every reduction to less than half | libpisp's example uses only the resampler, which then skips pixels |

---

## 10. hvs.codec

The converters turn every picture into RGB in a bitmap, which the display then
reads. The display of a Pi can do that work itself: its hardware video scaler
(HVS) composes the picture from planes, and a plane may be a YUV picture of any
size, which the HVS scales and converts while it draws. `VideoCore.card`
programs the HVS and lends two planes over the screen through
`videoplane.resource` (`resources/videoplane.h`, in the card's repository).
`hvs.codec` makes them a kind of session, the presenter (`VCK_Presenter`).

Nothing is copied and nothing is converted before the display. A 10-bit 4K
picture, which costs the 68k 25 ms on the way through the VideoCore's
converter, costs nothing here.

| | |
|---|---|
| Row | one: `VCC_Raw`, `VCK_Presenter`, for sessions. No row without the resource |
| Reads | what the resource lists: both column formats of the H.265 decoder, I420, NV12, and BGRA with alpha |
| Largest picture | the resource's (4096x4096) |
| Planes | two, so two sessions: `VCA_Layer` 0 for the film, 1 for what stands over it |

**A session is one plane.** The open takes the plane for the screen named by
`VCA_Screen` and describes the pictures to it. The resource knows the screen by
the memory of its bitmap, which Picasso96 tells; a screen that is not
Picasso96's is refused, as is one the card scales.

**Frames.** An input frame is an import of a decoder's output frame, or one of
the backend's own (`VCA_InputCount`) for pictures the program draws, such as
subtitles. The display reads only some memory: on a Pi 4 the first GiB of the
Pi's RAM. The Pi's decoders have their frames there, so their imports are
taken; an import elsewhere is refused. The backend's own frames come from a
pool over that memory, and the data cache is written back before one is shown,
through exec. In a build with Emu68's inline cache opcodes, a session with
frames of its own is refused on an Emu68 without them, and imports still work.

**Timing is the client's.** `VCB_SendFrame()` queues the frame on the plane,
which shows it from the next vertical blank on, as a whole. One frame waits at
most: a second one sent before the blank replaces it. A frame comes back with
`VCIT_FrameReturned` when the display has stopped reading it, one refresh after
its successor was shown. Until then a decoder's frame must not go back to the
decoder. `VCB_Flush()` takes the picture off the display.

**No task.** The resource signals the client's task when a frame has moved, and
`VCB_Poll()` asks it which frames are back. The backend's calls wait for the
vertical blank at times, with the library's lock held, so the two sessions
wait for each other for a refresh at most.

**The place** (`VCA_SourceRect`, `VCA_DestRect`) changes with `VCB_SetAttrs()`
while a picture is shown, at a vertical blank. The plane is over the screen:
what the screen draws in the rectangle is not seen. The picture is on the
display while the screen is the one shown.

| File | Role |
|---|---|
| `hvs_lib.c` | The library: finds the resource. |
| `hvs_backend.c` | The entry points of the backend ABI. |
| `hvs_codecs.c` | The codec table. |
| `hvs_place.c` | The pictures and their place, as the resource takes them. |
| `hvs_session.c` | The sessions and their frames. |

---

## 11. Licensing

The repository is under the BSD 3-Clause License.

**Ported code** (the notices are in `NOTICE`, which goes with every binary copy):

| From | Licence | Used for |
|---|---|---|
| Broadcom's `userland`: the MMAL client, its headers, `vmcs_host` | BSD-3-Clause | `videocore.codec` |
| libvpx's libmkv and `webmenc.c` | BSD-3-Clause | the Matroska writer of `VCGrab` (the `mkv-writer` submodule) |
| Raspberry Pi's libpisp, commit db67f6c3: the tiling, `backend_prepare.cpp`, `backend_default_config.json`, `convert.cpp` | BSD-2-Clause | the job builder of `pisp.codec` |

**Read for facts, with no code or text taken:** Raspberry Pi's *Image Signal Processor
(PiSP) Specification* of 25.10.2023 (CC BY-ND 4.0), for the registers of `pisp.codec`.

**Never read:** Linux's PiSP driver, and the two headers that libpisp shares with it
under the GPL. This must stay so.
