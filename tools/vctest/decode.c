/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * decode.c - DECODE: an elementary stream through a decoder session.  Every
 * I420 frame is hashed like ffmpeg's framemd5 and compared with REF; an
 * OUTFORMAT other than I420 takes the frames through the ISP, counted and
 * not hashed, except NV12_COL128 and NV12_10_COL128, an H.265 decoder's native column frames,
 * hashed and compared with a REF made by the backend's colmd5.py.
 * FRAMED sends one access unit per packet with timestamps,
 * FLUSH n calls VC_Flush() after n frames and sends the stream again from
 * its start (timestamps 1000 s on: a frame with an older one after the flush
 * is stale).  AGAIN n goes on after the end of stream, n times: VC_Flush()
 * and the stream again, as a player goes back from a film's end.  Each run is
 * counted by itself (run.N.frames), compared with REF again, and must give as
 * many frames as the first, none of them after its end (run.N.late).
 * EXTRADATA (with FRAMED) takes the parameter sets before the first picture
 * (H.264's SPS and PPS, H.265's VPS, SPS and PPS) out of the stream and
 * passes them as VCA_Extradata, PAD n zero bytes after them
 * (Annex-B's trailing_zero_8bits) to make it larger; CONFIG file passes a
 * file as VCA_Extradata instead (an avcC or hvcC record), TAG fourcc opens
 * the session with it as VCA_CodecTag, COLORSPACE name with it as
 * VCA_ColorSpace (the stream's colours, whatever it says).  NOPTS
 * (with FRAMED) sends the access units without timestamps, NORATE opens the
 * session without a frame rate, PACKET n sets the size of an input packet
 * (the backend imports them from 512 KiB on).  KEEP holds each picture
 * until the next comes, as a player shows one while the next is made: the
 * held one must not change meanwhile (keep.changed), and the fewest and
 * most sessions open across the backends while one is held are noted
 * (keep.sessions_min, keep.sessions_max: a chain keeps its old converter
 * open for a held picture of an old shape, one session more).
 * RESIGNAL n moves the session to another signal bit after n frames
 * (VC_SetAttrsTags(VCA_SigMask)) and from then on waits for that bit only:
 * a backend that kept signalling the old one stalls the decode until it
 * fails as idle.  HASHES prints every frame's
 * hash (frame.N.md5), for a host that matches frames by content when a
 * damaged stream loses some.  OUT writes the frames: I420's planes as
 * ffmpeg's rawvideo packs them, a column frame whole, a packed format's
 * visible rows.  A .jpg goes as one MJPEG picture.  IMPORT n makes n
 * packets of the rig's own memory the session's input (VC_ImportPacket()),
 * IMPORTFRAMES n as many of its output frames (VC_ImportFrame()), their shape
 * from WIDTH and HEIGHT (VCA_Width, VCA_Height).  UNCONVERTED format opens
 * the session for that format, so that a converter stands behind the
 * decoder, and takes the decoder's own frames (VCA_Unconverted); SWITCH n
 * changes between those and the converter's every n pictures; PRESENT shows
 * the decoder's own on a plane of the display (present.c).  While its session is open,
 * the run prints each backend's state (open.backend.N.*).
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/dos_protos.h>
#include <clib/videocodec_protos.h>
#else
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/videocodec.h>
#endif

#include <dos/dos.h>
#include <exec/memory.h>
#include <string.h>

#include <args.h>
#include <emu68test/kv.h>
#include <bits.h>
#include <md5.h>
#include <timing.h>
#include <vc_names.h>

#include "commands.h"
#include "picture.h"

const char decode_template[] =
    "FILE/A,REF/K,OUT/K,FRAMES/N,NOHASH/S,ENCODING/K,VERBOSE/S,FRAMED/S,FPS/N,OUTFORMAT/K,FLUSH/N,BACKEND/K,EXTRADATA/S,PAD/N,NOPTS/S,NORATE/S,PACKET/N,"
    "HASHES/S,CONFIG/K,TAG/K,KEEP/S,RESIGNAL/N,IMPORT/K/N,IMPORTFRAMES/K/N,WIDTH/K/N,HEIGHT/K/N,COLORSPACE/K,AGAIN/K/N,UNCONVERTED/K,SWITCH/K/N,PRESENT/S,STARVE/S";

enum
{
	ARG_FILE,
	ARG_REF,
	ARG_OUT,
	ARG_FRAMES,
	ARG_NOHASH,
	ARG_ENCODING,
	ARG_VERBOSE,
	ARG_FRAMED,
	ARG_FPS,
	ARG_OUTFORMAT,
	ARG_FLUSH,
	ARG_BACKEND,
	ARG_EXTRADATA,
	ARG_PAD,
	ARG_NOPTS,
	ARG_NORATE,
	ARG_PACKET,
	ARG_HASHES,
	ARG_CONFIG,
	ARG_TAG,
	ARG_KEEP,
	ARG_RESIGNAL,
	ARG_IMPORT,
	ARG_IMPORTFRAMES,
	ARG_WIDTH,
	ARG_HEIGHT,
	ARG_COLORSPACE,
	ARG_AGAIN,
	ARG_UNCONVERTED,
	ARG_SWITCH,
	ARG_PRESENT,
	ARG_STARVE
};

#define DECODE_PACKETS 4               /* the session's input packets */
#define FLUSH_PTS ((VCTime)1000000000) /* FLUSH, AGAIN: a restarted stream's timestamps, 1000 s on from the last run's */
#define LATE_MS 300u                   /* AGAIN: how long after a run's end a late frame is waited for */
#define NO_LIMIT 0xffffffffu
#define KEEP_ROW_STEP 16u /* KEEP sums every 16th row: enough to see a picture written over */
#define DECODE_IMPORTS 8u /* IMPORT and IMPORTFRAMES: the most of each */
#define FRAME_ROW_ALIGN 128u /* an imported frame's memory: rows and columns of any layout fit in */
#define FRAME_HEIGHT_ALIGN 64u
#define FRAME_PLANES_FACTOR 2u /* bytes per pixel the memory gives: 4:2:0's 1.5 and its padding */
#define STARVE_TICKS 25       /* STARVE: so long the decoder stands without a frame before the flush, in ticks of 20 ms */
#define UNCONVERTED_FRAMES 4u  /* UNCONVERTED: the decoder's own frames the rig asks for (VCA_UnconvertedCount) */

struct decode
{
	struct tool *t;
	struct VCSession *s;
	BPTR file;
	BPTR outfile;
	ULONG max_frames;
	BOOL hash, verbose, framed, nopts, norate;
	BOOL hevc;   /* H.265: its NAL headers and access unit rules */
	BOOL hashes; /* HASHES: every frame's hash printed */
	ULONG fps;
	UBYTE (*ref)[16];
	ULONG ref_count;
	/* FRAMED: the whole stream in memory, cut into access units */
	UBYTE *stream;
	ULONG stream_len, scan_pos, au_pos, au_len, sent_frames;
	/* EXTRADATA: the SPS and PPS taken out of the stream, and PAD's zeros */
	UBYTE *config;
	ULONG config_len;
	struct md5 in_md5;
	struct VCStreamInfo si;
	ULONG streams; /* StreamInfo events: stream.N.* */
	ULONG frames, mismatches, in_bytes, in_buffers;
	ULONG first_after; /* packets sent when the first frame came: the decoder's start latency */
	u64 out_bytes; /* past 4 GB in a long run */
	ULONG file_size; /* the stream's bytes: the packet that reaches it carries the end mark */
	BOOL eof_sent, eos_seen, failed, geometry_printed, have_stream;
	u32 t_hash, t_wait;
	UBYTE digest[16];
	ULONG outfmt; /* the frames' format: I420 hashed, any other counted (through the ISP) */
	ULONG run; /* the stream's restarts so far (FLUSH, AGAIN): its timestamps are FLUSH_PTS further on at each */
	/* AGAIN: the stream again after its end, so many times; why a run of them was wrong */
	ULONG again;
	const char *again_why;
	/* FLUSH: VC_Flush() after flush_at frames, then the stream again from its start */
	ULONG flush_at, au_index, after_flush, stale, untimed;
	LONG flush_rc;
	BOOL flushed;
	/* STARVE: the flush comes while the rig holds every frame of the decoder's own */
	BOOL starve;
	struct VCFrame *starved[UNCONVERTED_FRAMES];
	ULONG starved_n;
	struct VCPacket *idle[DECODE_PACKETS]; /* packets the session handed back with nothing left to send */
	ULONG idle_n;
	/* KEEP: each picture held until the next comes */
	BOOL keep;
	struct VCFrame *held;
	ULONG held_sum, keep_changed, keep_sessions_min, keep_sessions_max;
	/* RESIGNAL: the session moved to another signal bit after resignal_at frames */
	ULONG resignal_at;
	BOOL resignaled;
	LONG resignal_rc;
	/* IMPORT and IMPORTFRAMES: the rig's own memory as the session's packets and frames */
	ULONG import_packets, import_frames;
	ULONG width, height; /* WIDTH and HEIGHT: the imported frames' shape */
	ULONG chunk;         /* an input packet's bytes */
	APTR blocks[2u * DECODE_IMPORTS]; /* the memory imported, freed after the session */
	ULONG block_count;
	/* UNCONVERTED: the session opened for this format, which a converter behind the decoder makes, and its pictures taken
	   as the decoder wrote them (VCA_Unconverted); SWITCH: the other kind after every so many pictures */
	ULONG unconverted_format; /* UNCONVERTED <format>: the format the decoder's own pictures are expected in, VCF_Unknown without */
	ULONG switch_every, switch_next, switches, converted;
	BOOL unconverted;   /* the kind asked for now */
	BOOL has_converter; /* a converter is behind the decoder: else every picture is the decoder's own */
	ULONG open_format;  /* the format the session is opened for: unconverted_format, else outfmt */
	ULONG unconverted_count; /* VCA_UnconvertedCount: UNCONVERTED_FRAMES with UNCONVERTED, else the backend's */
	struct present *present; /* PRESENT: the decoder's own pictures go onto a plane of the display (present.c); else NULL */
};

/**
 * next_nal() - The Annex-B NAL unit at or after *@pos, start code included.
 * @s:     the stream
 * @len:   its length
 * @pos:   where to look from; moved past the unit
 * @start: where the unit's start goes (a 4-byte start code's leading zero goes with its own NAL)
 * @end:   where its end goes
 *
 * Return: FALSE at the end.
 */
static BOOL next_nal(const UBYTE *s, ULONG len, ULONG *pos, ULONG *start, ULONG *end)
{
	ULONG i = *pos;
	while (i + 3 <= len && !(s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1))
		i++;
	if (i + 3 > len)
		return FALSE;
	ULONG j = i + 3;
	while (j + 3 <= len && !(s[j] == 0 && s[j + 1] == 0 && s[j + 2] == 1))
		j++;
	ULONG e = j + 3 <= len ? j : len;
	if (j + 3 <= len && e > i + 3 && s[e - 1] == 0)
		e--;
	*start = (i > 0 && s[i - 1] == 0) ? i - 1 : i;
	*end = e;
	*pos = e;
	return TRUE;
}

/**
 * nal_kind() - What a NAL unit is to the access unit splitter.
 * @d:     the decode, its stream in memory
 * @hdr:   where the unit's header starts, past its start code
 * @vcl:   set for a slice
 * @opens: set when the unit, after a picture's slices, opens the next access unit
 *
 * H.264 (7.4.1.2.3): a slice with first_mb_in_slice 0 (its first header bit
 * set, 7.3.3), or any unit but a slice.  H.265 (7.4.2.4.4): a slice with
 * first_slice_segment_in_pic_flag, a VPS, SPS, PPS, access unit delimiter,
 * prefix SEI, or a reserved (41 to 44) or unspecified (48 to 55) unit; the
 * end of a sequence or of the bitstream, filler data and a suffix SEI stay
 * with the access unit they follow.
 */
static void nal_kind(const struct decode *d, ULONG hdr, BOOL *vcl, BOOL *opens)
{
	const UBYTE *s = d->stream;
	ULONG left = hdr < d->stream_len ? d->stream_len - hdr : 0;
	if (d->hevc)
	{
		UBYTE type = left > 0 ? (UBYTE)((s[hdr] >> 1) & 0x3f) : 0;
		*vcl = left > 0 && type < 32;
		if (*vcl)
			*opens = left > 2 && (s[hdr + 2] & 0x80) != 0;
		else
			*opens = (type >= 32 && type <= 35) || type == 39 || (type >= 41 && type <= 44) || (type >= 48 && type <= 55);
		return;
	}
	UBYTE type = left > 0 ? (UBYTE)(s[hdr] & 0x1f) : 0;
	*vcl = type >= 1 && type <= 5;
	*opens = !*vcl || (left > 1 && (s[hdr + 1] & 0x80) != 0);
}

/**
 * next_au() - The next access unit of the stream in memory.
 * @d:        the decode
 * @au_start: where it starts
 * @au_end:   where it ends
 *
 * NAL units up to the one that opens the next picture (nal_kind()).
 *
 * Return: FALSE at the end.
 */
static BOOL next_au(struct decode *d, ULONG *au_start, ULONG *au_end)
{
	const UBYTE *s = d->stream;
	ULONG start = d->scan_pos, end = start;
	BOOL have_vcl = FALSE;

	if (start >= d->stream_len)
		return FALSE;
	for (;;)
	{
		ULONG p = d->scan_pos, ns, ne;
		if (!next_nal(s, d->stream_len, &p, &ns, &ne))
		{
			end = d->stream_len;
			d->scan_pos = d->stream_len;
			break;
		}
		ULONG hdr = ns + (s[ns + 2] == 1 ? 3u : 4u);
		BOOL vcl, opens;
		nal_kind(d, hdr, &vcl, &opens);
		if (have_vcl && opens)
			break; /* this NAL belongs to the next picture: it is found again */
		if (vcl)
			have_vcl = TRUE;
		end = ne;
		d->scan_pos = p;
	}
	*au_start = start;
	*au_end = end;
	return end > start;
}

/**
 * split_config() - EXTRADATA: the parameter sets before the first picture, out of the stream and into the configuration.
 * @d:   the decode, its stream in memory
 * @pad: zero bytes to put after them
 *
 * The stream closes up behind the NAL units taken out.
 *
 * Return: FALSE without memory, or with no SPS or PPS before the first slice.
 */
static BOOL split_config(struct decode *d, ULONG pad)
{
	UBYTE *s = d->stream;
	d->config = AllocVec(d->stream_len + pad, MEMF_ANY | MEMF_CLEAR);
	if (d->config == NULL)
		return FALSE;
	ULONG pos = 0, ns, ne, kept = 0, done = 0, taken = 0;
	while (next_nal(s, d->stream_len, &pos, &ns, &ne))
	{
		ULONG hdr = ns + (s[ns + 2] == 1 ? 3u : 4u);
		BOOL vcl, set;
		if (d->hevc)
		{
			UBYTE type = hdr < d->stream_len ? (UBYTE)((s[hdr] >> 1) & 0x3f) : 32;
			vcl = type < 32;
			set = type >= 32 && type <= 34; /* VPS, SPS, PPS */
		}
		else
		{
			UBYTE type = hdr < d->stream_len ? (UBYTE)(s[hdr] & 0x1f) : 0;
			vcl = type >= 1 && type <= 5;
			set = type == 7 || type == 8; /* SPS, PPS */
		}
		if (vcl)
			break; /* the first slice */
		if (!set)
			continue;
		memcpy(d->config + taken, s + ns, ne - ns);
		taken += ne - ns;
		memmove(s + kept, s + done, ns - done); /* what came before it stays */
		kept += ns - done;
		done = ne;
	}
	memmove(s + kept, s + done, d->stream_len - done);
	d->stream_len = kept + d->stream_len - done;
	d->config_len = taken + pad; /* the zeros are there already */
	return taken != 0;
}

/**
 * hexval() - The value of a hexadecimal digit.
 *
 * @c: the character
 *
 * Return: 0 to 15, -1 for any other character.
 */
static int hexval(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/**
 * load_ref() - Read ffmpeg's framemd5 output: one line per frame, the digest last.
 * @d:    the decode
 * @name: the file; comment lines start with '#'
 *
 * Return: TRUE with d->ref filled.
 */
static BOOL load_ref(struct decode *d, const char *name)
{
	BPTR f = Open((CONST_STRPTR)name, MODE_OLDFILE);
	if (f == 0)
	{
		PrintFault(IoErr(), (CONST_STRPTR)name);
		return FALSE;
	}
	Seek(f, 0, OFFSET_END);
	LONG size = Seek(f, 0, OFFSET_BEGINNING);
	char *text = size > 0 ? AllocVec((ULONG)size + 1u, MEMF_ANY) : NULL;
	if (text == NULL || Read(f, text, size) != size)
	{
		kv_note("cannot read %s", name);
		Close(f);
		if (text != NULL)
			FreeVec(text);
		return FALSE;
	}
	Close(f);
	text[size] = 0;

	ULONG lines = 0;
	for (LONG i = 0; i < size; i++)
		if (text[i] == '\n')
			lines++;
	d->ref = AllocVec((lines + 1u) * 16u, MEMF_ANY);
	if (d->ref == NULL)
	{
		FreeVec(text);
		return FALSE;
	}

	LONG pos = 0;
	while (pos < size)
	{
		LONG end = pos;
		while (end < size && text[end] != '\n')
			end++;
		LONG last = end;
		while (last > pos && (text[last - 1] == '\r' || text[last - 1] == ' '))
			last--;
		if (text[pos] != '#' && last - pos >= 32)
		{
			UBYTE *dig = d->ref[d->ref_count];
			BOOL ok = TRUE;
			for (LONG k = 0; k < 16 && ok; k++)
			{
				int hi = hexval(text[last - 32 + 2 * k]), lo = hexval(text[last - 32 + 2 * k + 1]);
				ok = hi >= 0 && lo >= 0;
				dig[k] = (UBYTE)((hi << 4) | lo);
			}
			if (ok)
				d->ref_count++;
		}
		pos = end + 1;
	}
	FreeVec(text);
	kv_unum("ref.count", d->ref_count);
	return d->ref_count > 0;
}

/**
 * digest_text() - A digest as 32 lower-case hexadecimal digits.
 *
 * @dig: the 16 bytes
 * @out: receives the text and a terminating NUL
 */
static void digest_text(const UBYTE *dig, char out[33])
{
	static const char hex[] = "0123456789abcdef";
	for (ULONG i = 0; i < 16; i++)
	{
		out[2 * i] = hex[dig[i] >> 4];
		out[2 * i + 1] = hex[dig[i] & 15];
	}
	out[32] = 0;
}

/**
 * plane_rows() - One plane's visible rows: hashed, and written out, as ffmpeg's rawvideo packs them.
 * @d:     the decode
 * @m:     the frame's digest
 * @base:  the plane
 * @pitch: its bytes per row
 * @x:     the visible area's left, in bytes
 * @y:     its top row
 * @w:     its bytes per row
 * @rows:  its rows
 */
static void plane_rows(struct decode *d, struct md5 *m, const UBYTE *base, ULONG pitch, ULONG x, ULONG y, ULONG w, ULONG rows)
{
	if (x == 0 && pitch == w)
	{
		if (d->hash)
			md5_update(m, base + y * pitch, w * rows);
		if (d->outfile != 0)
			Write(d->outfile, (APTR)(base + y * pitch), (LONG)(w * rows));
		return;
	}
	for (ULONG r = 0; r < rows; r++)
	{
		const UBYTE *p = base + (y + r) * pitch + x;
		if (d->hash)
			md5_update(m, p, w);
		if (d->outfile != 0)
			Write(d->outfile, (APTR)p, (LONG)w);
	}
}

#define COLUMN_BYTES 128u    /* a column row's bytes */
#define COLUMN10_SAMPLES 96u /* the 10-bit column format's samples a row: three in each 32 bits, the first lowest, the word's low byte first */
#define SAMPLE10_BITS 10u
#define SAMPLE10_MASK 0x3ffu

/**
 * column_samples() - A column format's samples across a column.
 * @format: VCF_NV12_COL128 or VCF_NV12_10_COL128
 *
 * Return: 128 for 8-bit samples, 96 for 10-bit ones.
 */
static ULONG column_samples(ULONG format)
{
	return format == VCF_NV12_10_COL128 ? COLUMN10_SAMPLES : COLUMN_BYTES;
}

/**
 * column_row_hash() - Some samples of one row of a column into a digest.
 * @m:      the digest
 * @row:    the row's 128 bytes
 * @format: the frame's format
 * @first:  the first sample
 * @count:  how many
 *
 * An 8-bit sample goes in as its byte, a 10-bit one as two bytes, the low
 * one first: what ffmpeg's yuv420p10le holds.
 */
static void column_row_hash(struct md5 *m, const UBYTE *row, ULONG format, ULONG first, ULONG count)
{
	if (format != VCF_NV12_10_COL128)
	{
		md5_update(m, row + first, count);
		return;
	}
	UBYTE wide[2u * COLUMN10_SAMPLES];
	for (ULONG i = 0; i < count; i++)
	{
		ULONG sample = first + i;
		const UBYTE *w = row + sample / 3u * 4u;
		ULONG word = (ULONG)w[0] | (ULONG)w[1] << 8 | (ULONG)w[2] << 16 | (ULONG)w[3] << 24;
		ULONG value = word >> (sample % 3u * SAMPLE10_BITS) & SAMPLE10_MASK;
		wide[2u * i] = (UBYTE)value;
		wide[2u * i + 1u] = (UBYTE)(value >> 8);
	}
	md5_update(m, wide, 2u * count);
}

/**
 * column_window_hash() - A column frame's visible window into a digest.
 * @m: the digest
 * @f: the frame, of a column format
 *
 * Column by column, luma lines then chroma lines, as the backend's
 * colmd5.py hashes ffmpeg's output: the padding the decoder writes is left
 * out.
 */
static void column_window_hash(struct md5 *m, const struct VCFrame *f)
{
	LONG across = (LONG)column_samples(f->Format);
	ULONG columns = f->Width / (ULONG)across, rows = f->Offset[1] / COLUMN_BYTES;
	LONG cx = f->Crop.X, cy = f->Crop.Y, cw = f->Crop.Width, ch = f->Crop.Height;
	for (ULONG c = 0; c < columns; c++)
	{
		LONG b0 = cx - (LONG)c * across, b1 = cx + cw - (LONG)c * across;
		const UBYTE *col = (const UBYTE *)f->Data + c * f->Pitch[0];
		if (b0 < 0)
			b0 = 0;
		if (b1 > across)
			b1 = across;
		if (b1 <= b0)
			continue;
		for (LONG r = cy; r < cy + ch; r++)
			column_row_hash(m, col + (ULONG)r * COLUMN_BYTES, f->Format, (ULONG)b0, (ULONG)(b1 - b0));
		for (LONG r = cy / 2; r < (cy + ch) / 2; r++)
			column_row_hash(m, col + (rows + (ULONG)r) * COLUMN_BYTES, f->Format, (ULONG)b0, (ULONG)(b1 - b0));
	}
}

/**
 * handle_frame() - A decoded frame: its visible area hashed and written, planes Y U V back to back as ffmpeg does.
 * @d: the decode
 * @f: the frame
 */
static void handle_frame(struct decode *d, const struct VCFrame *f)
{
	LONG cx = f->Crop.X, cy = f->Crop.Y, cw = f->Crop.Width, ch = f->Crop.Height;
	if (cw <= 0 || ch <= 0 || cx < 0 || cy < 0 || (d->outfmt == VCF_I420 && f->Planes < 3))
	{
		kv_str("fail", "a frame without a picture");
		kv_note("frame %lu: no picture in it (%ldx%ld, %lu planes)", d->frames, cw, ch, f->Planes);
		d->failed = TRUE;
		return;
	}
	if (d->frames == 0)
		d->first_after = d->in_buffers;
	if (!d->geometry_printed)
	{
		kv_num("frame.first.width", cw);
		kv_num("frame.first.height", ch);
		kv_num("frame.first.x", cx);
		kv_num("frame.first.y", cy);
		kv_unum("frame.first.mem_width", f->Width);
		kv_unum("frame.first.mem_height", f->Height);
		kv_unum("frame.first.planes", f->Planes);
		kv_unum("frame.first.pitch", f->Pitch[0]);
		kv_hex("frame.first.flags", f->Flags);
		kv_note("first frame: pitch %lu/%lu, offsets %lu/%lu/%lu, pts %lu", f->Pitch[0], f->Pitch[1], f->Offset[0], f->Offset[1],
		     f->Offset[2], (ULONG)f->Pts);
		d->geometry_printed = TRUE;
	}
	if (d->flushed && f->Pts == VC_TIME_UNKNOWN)
		d->untimed++;
	else if (d->flushed && f->Pts < (VCTime)d->run * FLUSH_PTS)
	{
		if (d->stale++ < 3)
			kv_note("frame %lu after the flush is stale: pts %lu", d->frames, (ULONG)f->Pts);
	}
	else if (d->flushed)
		d->after_flush++;
	if (d->outfmt != VCF_I420 && !fmt_column(d->outfmt))
	{
		d->out_bytes += (u64)f->Pitch[0] * (ULONG)ch; /* a packed picture: counted, not hashed, written as its visible rows */
		if (d->outfile != 0)
		{
			ULONG bpp = fmt_bpp(d->outfmt);
			const UBYTE *rows = (const UBYTE *)f->Data + f->Offset[0] + (ULONG)cx * bpp;
			for (LONG r = cy; r < cy + ch; r++)
				Write(d->outfile, (APTR)(rows + (ULONG)r * f->Pitch[0]), (LONG)((ULONG)cw * bpp));
		}
		d->frames++;
		return;
	}

	const UBYTE *data = f->Data;
	struct md5 m;
	md5_init(&m);
	u32 t0 = get_time(&d->t->waiter.clock);
	if (fmt_column(d->outfmt))
	{
		ULONG bytes = f->Pitch[0] * (f->Width / column_samples(d->outfmt));
		if (d->hash)
			column_window_hash(&m, f);
		if (d->outfile != 0)
			Write(d->outfile, (APTR)data, (LONG)bytes); /* written out whole */
		d->out_bytes += bytes;
	}
	else
	{
		plane_rows(d, &m, data + f->Offset[0], f->Pitch[0], (ULONG)cx, (ULONG)cy, (ULONG)cw, (ULONG)ch);
		plane_rows(d, &m, data + f->Offset[1], f->Pitch[1], (ULONG)cx / 2u, (ULONG)cy / 2u, (ULONG)cw / 2u, (ULONG)ch / 2u);
		plane_rows(d, &m, data + f->Offset[2], f->Pitch[2], (ULONG)cx / 2u, (ULONG)cy / 2u, (ULONG)cw / 2u, (ULONG)ch / 2u);
		d->out_bytes += (u64)cw * (ULONG)ch * 3u / 2u;
	}
	if (d->hash)
		md5_final(&m, d->digest);
	d->t_hash += get_time(&d->t->waiter.clock) - t0;
	if (d->hash && d->hashes)
	{
		char a[33];
		digest_text(d->digest, a);
		kv_str(kv_at("frame", d->frames, "md5"), a);
	}

	if (d->hash && d->ref != NULL && d->frames < d->ref_count)
	{
		BOOL same = TRUE;
		for (ULONG i = 0; i < 16; i++)
			same = same && d->digest[i] == d->ref[d->frames][i];
		if (!same)
		{
			if (d->mismatches < 3 || d->verbose) /* the first three, or every one */
			{
				char a[33], e[33];
				digest_text(d->digest, a);
				digest_text(d->ref[d->frames], e);
				kv_unum(kv_at("mismatch", d->mismatches, "frame"), d->frames);
				kv_str(kv_at("mismatch", d->mismatches, "md5"), a);
				kv_str(kv_at("mismatch", d->mismatches, "ref"), e);
			}
			d->mismatches++;
		}
	}
	else if (d->hash && d->ref == NULL && (d->frames < 2 || (d->frames % 100u) == 0))
	{
		char a[33];
		digest_text(d->digest, a);
		kv_note("frame %lu: md5 %s", d->frames, a);
	}
	d->frames++;
}

/**
 * fill_packet() - A packet the session handed back: the next piece of the stream, or the end mark once.
 * @d:  the decode
 * @pk: the packet
 */
static void fill_packet(struct decode *d, struct VCPacket *pk)
{
	if (d->eof_sent || d->failed)
	{
		if (d->idle_n < DECODE_PACKETS)
			d->idle[d->idle_n++] = pk; /* nothing more to send: idle, unless the stream is sent again */
		return;
	}
	ULONG flags = 0;
	VCTime ts = VC_TIME_UNKNOWN;
	LONG n;
	if (d->framed)
	{
		/* one access unit per packet (split over several when larger), with timestamps in decode order */
		if (d->au_len == 0)
		{
			ULONG s, e;
			if (next_au(d, &s, &e))
			{
				d->au_pos = s;
				d->au_len = e - s;
				flags |= VCPF_FrameStart;
			}
		}
		n = (LONG)(d->au_len < pk->Capacity ? d->au_len : pk->Capacity);
		if (n > 0)
		{
			for (LONG i = 0; i < n; i++)
				((UBYTE *)pk->Data)[i] = d->stream[d->au_pos + (ULONG)i];
			d->au_pos += (ULONG)n;
			d->au_len -= (ULONG)n;
			if (!d->nopts)
				ts = (VCTime)d->run * FLUSH_PTS + (VCTime)d->au_index * 1000000 / (VCTime)d->fps;
			if (d->au_len == 0)
			{
				flags |= VCPF_FrameEnd;
				d->sent_frames++;
				d->au_index++;
			}
		}
	}
	else
	{
		n = Read(d->file, pk->Data, (LONG)pk->Capacity);
		if (n < 0)
		{
			PrintFault(IoErr(), (CONST_STRPTR) "read");
			kv_str("fail", "reading the stream failed");
			d->failed = TRUE;
			return;
		}
	}
	if (n > 0)
		md5_update(&d->in_md5, pk->Data, (ULONG)n);
	/* the end mark goes with the file's last data: the JPEG decoder ignores an empty one */
	BOOL last = n == 0 || (!d->framed && d->in_bytes + (ULONG)n >= d->file_size);
	pk->Length = (ULONG)n;
	pk->Flags = last ? flags | VCPF_EndOfStream : flags;
	pk->Pts = ts;
	if (last)
		d->eof_sent = TRUE;
	LONG rc = VC_SendPacket(d->s, pk);
	if (rc != 0)
	{
		kv_num("packet.error", rc);
		kv_str("fail", "VC_SendPacket failed");
		d->failed = TRUE;
		return;
	}
	d->in_bytes += (ULONG)n;
	d->in_buffers++;
}

/**
 * stream_restart() - Drop what the session holds, then send the stream again from its start (FLUSH, AGAIN).
 * @d: the decode
 *
 * Return: VC_Flush()'s error, the run failed, or 0.
 */
static LONG stream_restart(struct decode *d)
{
	d->flushed = TRUE;
	d->run++;
	d->scan_pos = 0;
	d->au_len = 0;
	d->au_index = 0;
	if (!d->framed)
		Seek(d->file, 0, OFFSET_BEGINNING);
	d->in_bytes = 0; /* the last packet is known by them */
	d->eof_sent = FALSE;
	LONG rc = VC_Flush(d->s);
	if (rc != 0)
	{
		kv_str("fail", "VC_Flush failed");
		d->failed = TRUE;
		return rc;
	}
	ULONG idle_n = d->idle_n; /* fill_packet() may park them again */
	d->idle_n = 0;
	for (ULONG i = 0; i < idle_n; i++)
		fill_packet(d, d->idle[i]);
	return 0;
}

/**
 * starve_hold() - STARVE: keep a picture that comes when the flush is due, so that the decoder runs out of frames.
 * @d: the decode
 * @f: the picture
 *
 * Return: TRUE when the picture is kept: the flush gives it back.
 */
static BOOL starve_hold(struct decode *d, struct VCFrame *f)
{
	if (!d->starve || d->flushed || d->frames < d->flush_at || d->starved_n == UNCONVERTED_FRAMES)
		return FALSE;
	d->starved[d->starved_n++] = f;
	return TRUE;
}

/**
 * starve_release() - Give kept pictures back to the decoder, the newest first.
 * @d:    the decode
 * @left: how many stay kept
 */
static void starve_release(struct decode *d, ULONG left)
{
	while (d->starved_n > left)
		VC_ReleaseFrame(d->s, d->starved[--d->starved_n]);
}

/**
 * decode_flush() - FLUSH: the stream again from its start, in mid-stream.
 * @d: the decode
 *
 * With STARVE the flush waits until the rig holds every frame the decoder
 * has, and a while longer: the decoder then has pictures decoded and no
 * frame to put them in.  All but one frame go back just before the flush and
 * the last one after it, as a player's do that drops the pictures it had
 * waiting and keeps the one on its display.
 */
static void decode_flush(struct decode *d)
{
	if (d->starve && d->starved_n < UNCONVERTED_FRAMES)
		return;
	if (d->starve)
	{
		Delay(STARVE_TICKS);
		starve_release(d, 1);
	}
	kv_unum("flush.after", d->frames);
	d->flush_rc = stream_restart(d);
	kv_num("flush.rc", d->flush_rc);
	starve_release(d, 0);
}

/**
 * handle_event() - A session event: the stream's shape (stream.N.*), its end, or an error.
 * @d: the decode
 * @e: the event
 */
static void handle_event(struct decode *d, const struct VCEvent *e)
{
	switch (e->Event)
	{
	case VCEV_StreamInfo:
		d->si = e->Stream;
		d->have_stream = TRUE;
		d->geometry_printed = FALSE;
		kv_str(kv_at("stream", d->streams, "format"), format_name(e->Stream.Format));
		kv_num(kv_at("stream", d->streams, "width"), e->Stream.Crop.Width);
		kv_num(kv_at("stream", d->streams, "height"), e->Stream.Crop.Height);
		kv_unum(kv_at("stream", d->streams, "mem_width"), e->Stream.Width);
		kv_unum(kv_at("stream", d->streams, "mem_height"), e->Stream.Height);
		kv_num(kv_at("stream", d->streams, "fps_num"), e->Stream.FrameRate.Num);
		kv_num(kv_at("stream", d->streams, "fps_den"), e->Stream.FrameRate.Den);
		kv_num(kv_at("stream", d->streams, "par_num"), e->Stream.Par.Num);
		kv_num(kv_at("stream", d->streams, "par_den"), e->Stream.Par.Den);
		kv_unum(kv_at("stream", d->streams, "colorspace"), e->Stream.ColorSpace);
		d->streams++;
		break;
	case VCEV_EndOfStream:
		d->eos_seen = TRUE;
		break;
	case VCEV_Error:
		kv_num("session.error", e->Status);
		kv_str("fail", "the session reported an error");
		d->failed = TRUE;
		break;
	default:
		kv_note("event %lu", e->Event);
		break;
	}
}

/**
 * codec_of() - The codec ENCODING names, or the file's extension tells.
 * @name: ENCODING, or NULL
 * @file: the stream's name
 *
 * Return: VCC_H264, VCC_H265 (H265 or HEVC; .h265, .hevc, .265) or VCC_MJPEG (a .jpg too: one picture per packet
 * through the video decoder); VCC_None for a bad name.
 */
static ULONG codec_of(const char *name, const char *file)
{
	if (name != NULL)
	{
		if ((name[0] == 'H' || name[0] == 'h') && name[1] == '2' && name[2] == '6' && name[3] == '5')
			return VCC_H265;
		if ((name[0] == 'H' || name[0] == 'h') && (name[1] == 'E' || name[1] == 'e'))
			return VCC_H265;
		if (name[0] == 'H' || name[0] == 'h')
			return VCC_H264;
		if ((name[0] == 'M' || name[0] == 'm') && (name[1] == 'J' || name[1] == 'j'))
			return VCC_MJPEG;
		return VCC_None;
	}
	u32 n = (u32)strlen(file);
	const char *ext = file + n;
	while (ext > file && ext[-1] != '.' && ext[-1] != '/' && ext[-1] != ':')
		ext--;
	BOOL jpeg = (ext[0] == 'j' || ext[0] == 'J') && (ext[1] == 'p' || ext[1] == 'P');
	BOOL mjpeg = (ext[0] == 'm' || ext[0] == 'M') && (ext[1] == 'j' || ext[1] == 'J');
	BOOL hevc = ((ext[0] == 'h' || ext[0] == 'H') && ext[1] == '2' && ext[2] == '6' && ext[3] == '5') ||
	            ((ext[0] == 'h' || ext[0] == 'H') && (ext[1] == 'e' || ext[1] == 'E')) || (ext[0] == '2' && ext[1] == '6' && ext[2] == '5');
	return jpeg || mjpeg ? VCC_MJPEG : hevc ? VCC_H265 : VCC_H264;
}

/**
 * picture_sum() - A sum of a picture's visible bytes: every KEEP_ROW_STEP'th row, a packed picture's or an I420 one's luma.
 * @d: the decode
 * @f: the frame
 *
 * Return: the sum; 0 for a column frame, which KEEP does not check.
 */
static ULONG picture_sum(const struct decode *d, const struct VCFrame *f)
{
	if (fmt_column(d->outfmt))
		return 0;
	ULONG bpp = d->outfmt == VCF_I420 ? 1u : fmt_bpp(d->outfmt);
	ULONG row_bytes = (ULONG)f->Crop.Width * bpp;
	const UBYTE *plane = (const UBYTE *)f->Data + f->Offset[0] + (ULONG)f->Crop.X * bpp;
	ULONG sum = 0;
	for (LONG y = f->Crop.Y; y < f->Crop.Y + f->Crop.Height; y += (LONG)KEEP_ROW_STEP)
	{
		const UBYTE *row = plane + (ULONG)y * f->Pitch[0];
		for (ULONG i = 0; i < row_bytes; i++)
			sum = ((sum << 1) | (sum >> 31)) + row[i];
	}
	return sum;
}

/**
 * sessions_open() - The sessions open across every backend (VCInfo.Sessions).
 *
 * Return: their sum.
 */
static ULONG sessions_open(void)
{
	ULONG sum = 0;
	for (ULONG n = 0;; n++)
	{
		struct VCInfo vi;
		memset(&vi, 0, sizeof(vi));
		vi.Size = sizeof(vi);
		if (VC_GetBackendInfo(n, &vi) != 0)
			return sum;
		sum += vi.Sessions;
	}
}

/**
 * keep_release() - KEEP: the picture held checked, the sessions open noted, then released.
 * @d: the decode
 */
static void keep_release(struct decode *d)
{
	if (d->held == NULL)
		return;
	if (picture_sum(d, d->held) != d->held_sum)
		d->keep_changed++;
	ULONG open = sessions_open();
	if (open < d->keep_sessions_min)
		d->keep_sessions_min = open;
	if (open > d->keep_sessions_max)
		d->keep_sessions_max = open;
	VC_ReleaseFrame(d->s, d->held);
	d->held = NULL;
}

/**
 * keep_frame() - KEEP: hold a picture until the next comes, the one held before released.
 * @d: the decode
 * @f: the picture just handled
 */
static void keep_frame(struct decode *d, struct VCFrame *f)
{
	keep_release(d);
	d->held = f;
	d->held_sum = picture_sum(d, f);
}

/**
 * decode_resignal() - RESIGNAL: the session told to signal another bit, the waiter moved to it.
 * @d: the decode
 *
 * The old bit is freed: no wait looks at it again.
 */
static void decode_resignal(struct decode *d)
{
	struct waiter *w = &d->t->waiter;
	BYTE sig = AllocSignal(-1);
	d->resignaled = TRUE;
	kv_unum("resignal.at", d->frames);
	if (sig == -1)
	{
		kv_str("fail", "no second signal");
		d->failed = TRUE;
		return;
	}
	d->resignal_rc = VC_SetAttrsTags(d->s, VCA_SigMask, 1UL << sig, TAG_DONE);
	FreeSignal(w->sig);
	w->sig = sig;
}

/**
 * import_memory() - A block of the rig's memory to import, on a cache line, kept to be freed after the session.
 * @d:     the decode
 * @bytes: how much
 *
 * Return: the memory, or NULL without (printed, the run failed).
 */
static APTR import_memory(struct decode *d, ULONG bytes)
{
	APTR block = d->block_count < 2u * DECODE_IMPORTS ? AllocVec(bytes + PICTURE_ALIGN, MEMF_PUBLIC | MEMF_FAST) : NULL;
	if (block == NULL)
	{
		kv_str("fail", "no memory to import");
		d->failed = TRUE;
		return NULL;
	}
	d->blocks[d->block_count++] = block;
	return (APTR)ALIGN_UP((ULONG)block, PICTURE_ALIGN);
}

/**
 * import_frames() - IMPORTFRAMES: the rig's memory as the session's output frames, released to be filled.
 * @d: the decode, its session open, nothing sent yet
 *
 * The memory is as large as any layout of a WIDTH x HEIGHT 4:2:0 frame:
 * the backend describes the frame it makes of it.
 */
static void import_frames(struct decode *d)
{
	ULONG bytes = ALIGN_UP(d->width, FRAME_ROW_ALIGN) * ALIGN_UP(d->height, FRAME_HEIGHT_ALIGN) * FRAME_PLANES_FACTOR;
	ULONG imported = 0;
	for (; imported < d->import_frames && !d->failed; imported++)
	{
		APTR memory = import_memory(d, bytes);
		struct VCFrame *frame = memory != NULL ? VC_ImportFrame(d->s, VCS_Output, memory) : NULL;
		if (frame == NULL)
			break;
		VC_ReleaseFrame(d->s, frame); /* an import starts in the client's hands: to the decoder with it */
	}
	kv_unum("decode.imported_frames", imported);
	if (imported != d->import_frames && !d->failed)
	{
		kv_str("fail", "VC_ImportFrame refused the memory");
		d->failed = TRUE;
	}
}

/**
 * import_packets() - IMPORT: the rig's memory as the session's input packets.
 * @d:       the decode, its session open, nothing sent yet
 * @packets: where the packets go, DECODE_IMPORTS of them at most
 *
 * Return: how many were imported; fewer than IMPORT failed the run.
 */
static ULONG import_packets(struct decode *d, struct VCPacket **packets)
{
	ULONG imported = 0;
	for (; imported < d->import_packets && !d->failed; imported++)
	{
		APTR memory = import_memory(d, d->chunk);
		packets[imported] = memory != NULL ? VC_ImportPacket(d->s, VCS_Input, memory, d->chunk) : NULL;
		if (packets[imported] == NULL)
			break;
	}
	kv_unum("decode.imported_packets", imported);
	if (imported != d->import_packets && !d->failed)
	{
		kv_str("fail", "VC_ImportPacket refused the memory");
		d->failed = TRUE;
	}
	return imported;
}

/**
 * decode_import() - IMPORT and IMPORTFRAMES: the rig's own memory as the session's packets and frames.
 * @d: the decode, its session open, nothing sent yet
 *
 * Everything is imported before the first send, as the library asks; the
 * imported packets start in the client's hands, so each is then filled and
 * sent.  A refused import fails the run.
 */
static void decode_import(struct decode *d)
{
	struct VCPacket *packets[DECODE_IMPORTS];
	if (d->import_packets > DECODE_IMPORTS || d->import_frames > DECODE_IMPORTS)
	{
		kv_str("fail", "IMPORT and IMPORTFRAMES: 8 at most");
		d->failed = TRUE;
		return;
	}
	ULONG imported = import_packets(d, packets);
	import_frames(d);
	for (ULONG i = 0; i < imported && !d->failed; i++)
		fill_packet(d, packets[i]);
}

/**
 * decode_backends() - Each backend's state while the session is open: open.backend.N.name, .sessions, .interface.
 *
 * A backend brings its hardware up for a session and may take it down once
 * the library's last opener has gone: this is the state to compare with.
 */
static void decode_backends(void)
{
	struct VCInfo info;
	for (ULONG n = 0;; n++)
	{
		memset(&info, 0, sizeof(info));
		info.Size = sizeof(info);
		if (VC_GetBackendInfo(n, &info) != 0)
			break;
		kv_str(kv_at("open.backend", n, "name"), (const char *)info.Backend);
		kv_unum(kv_at("open.backend", n, "sessions"), info.Sessions);
		kv_str(kv_at("open.backend", n, "interface"), (const char *)info.Interface);
	}
}

/**
 * decode_free_imports() - The memory IMPORT and IMPORTFRAMES gave, back once the session is closed.
 * @d: the decode, its session closed
 */
static void decode_free_imports(struct decode *d)
{
	while (d->block_count != 0)
		FreeVec(d->blocks[--d->block_count]);
}

/**
 * decode_switch() - SWITCH: ask for the other kind of pictures, the converter's or the decoder's own.
 * @d: the decode, opened with UNCONVERTED
 *
 * The caller still holds the picture it just took: it stays its own across
 * the change, and its release finds where it came from.
 */
static void decode_switch(struct decode *d)
{
	d->unconverted = !d->unconverted;
	d->switch_next += d->switch_every;
	d->switches++;
	LONG rc = VC_SetAttrsTags(d->s, VCA_Unconverted, (ULONG)d->unconverted, TAG_DONE);
	if (rc != 0)
	{
		kv_num("decode.switch_rc", rc);
		kv_str("fail", "VCA_Unconverted was refused");
		d->failed = TRUE;
	}
}

/**
 * picture_is_converted() - Whether a picture came from the converter behind the decoder.
 * @d: the decode
 * @f: the picture
 *
 * Where no backend converts (a Pi 5 without its ISP) the session opens for
 * the decoder's own format alone, and every picture is one of its own.
 *
 * Return: TRUE for a converter's picture: one in UNCONVERTED's format of a session that has a converter.
 */
static BOOL picture_is_converted(const struct decode *d, const struct VCFrame *f)
{
	return d->unconverted_format != VCF_Unknown && d->has_converter && f->Format == d->unconverted_format;
}

/**
 * frame_take() - Take a picture from the session: check it, or with UNCONVERTED tell which kind it is first.
 * @d: the decode
 * @f: the picture
 *
 * Every picture polled after a change is of the kind asked for: one of the
 * other kind fails the run.  The decoder's own are checked as ever
 * (handle_frame()); the converter's are counted.
 */
static void frame_take(struct decode *d, const struct VCFrame *f)
{
	BOOL converted = picture_is_converted(d, f);
	if (d->unconverted_format != VCF_Unknown && converted == d->unconverted)
	{
		kv_unum("decode.wrong_kind_at", d->frames);
		kv_str("fail", converted ? "a converted picture while the decoder's own were asked for" : "one of the decoder's own pictures while converted ones were asked for");
		d->failed = TRUE;
		return;
	}
	if (converted)
	{
		d->converted++;
		d->frames++;
	}
	else
		handle_frame(d, f);
	if (d->switch_every != 0 && !d->failed && d->frames >= d->switch_next)
		decode_switch(d);
}

/**
 * config_load() - CONFIG: read a file whole as the codec configuration.
 * @d:    the decode; gets the bytes (config, freed by the caller) and their count (config_len)
 * @name: the file
 *
 * Return: TRUE when the file was read.
 */
static BOOL config_load(struct decode *d, const char *name)
{
	BPTR cf = Open((CONST_STRPTR)name, MODE_OLDFILE);
	LONG csize = -1;
	if (cf != 0)
	{
		Seek(cf, 0, OFFSET_END);
		csize = Seek(cf, 0, OFFSET_BEGINNING);
	}
	d->config = csize > 0 ? AllocVec((ULONG)csize, MEMF_ANY) : NULL;
	BOOL read_ok = d->config != NULL && Read(cf, d->config, csize) == csize;
	if (cf != 0)
		Close(cf);
	if (read_ok)
		d->config_len = (ULONG)csize;
	return read_ok;
}

/**
 * unconverted_args() - Read UNCONVERTED, SWITCH and PRESENT, and settle the format the session is opened for.
 * @d:       the decode, its OUTFORMAT read
 * @args:    the arguments
 * @has_ref: REF was given
 *
 * Return: TRUE, or FALSE with the failure printed.
 */
static BOOL unconverted_args(struct decode *d, LONG *args, BOOL has_ref)
{
	const char *name = arg_str(args, ARG_UNCONVERTED);
	d->unconverted_format = name != NULL ? format_of_name(name) : VCF_Unknown;
	d->unconverted = d->unconverted_format != VCF_Unknown;
	d->switch_every = arg_num(args, ARG_SWITCH, 0);
	d->switch_next = d->switch_every;
	d->open_format = d->unconverted ? d->unconverted_format : d->outfmt;
	d->unconverted_count = d->unconverted ? UNCONVERTED_FRAMES : 0u;
	BOOL present = args[ARG_PRESENT] != 0;
	if ((name != NULL && !d->unconverted) || (d->switch_every != 0 && (!d->unconverted || has_ref)) || (present && !d->unconverted))
	{
		kv_str("fail", "UNCONVERTED: a format as OUTFORMAT takes; SWITCH needs UNCONVERTED, and no REF; PRESENT needs UNCONVERTED");
		return FALSE;
	}
	d->present = present_new(d->t, present);
	return TRUE;
}

/**
 * unconverted_summary() - UNCONVERTED: print how many pictures of each kind came, and the changes made.
 * @d: the decode, done
 */
static void unconverted_summary(const struct decode *d)
{
	if (d->unconverted_format == VCF_Unknown)
		return;
	kv_unum("decode.unconverted", d->frames - d->converted);
	kv_unum("decode.converted", d->converted);
	kv_unum("decode.switches", d->switches);
}

/**
 * frame_dispose() - A picture was checked: show it, keep it, or give it back to the session.
 * @d: the decode
 * @f: the picture
 *
 * PRESENT shows the decoder's own pictures, which stay the display's for a
 * while (present.c); the converter's are not for the display.
 */
static void frame_dispose(struct decode *d, struct VCFrame *f)
{
	if (!picture_is_converted(d, f) && present_frame(d->present, f, d->si.ColorSpace))
		return;
	if (starve_hold(d, f))
		return;
	if (d->keep)
		keep_frame(d, f);
	else
		VC_ReleaseFrame(d->s, f);
}

/**
 * decode_loop() - Collect, feed, wait, until the end, a failure or FRAMES.
 * @d: the decode
 */
static void decode_loop(struct decode *d)
{
	for (;;)
	{
		struct VCItem it;
		present_poll(d->present, d->s);
		while (!d->failed && !d->eos_seen && d->frames < d->max_frames && VC_Poll(d->s, &it))
		{
			switch (it.Type)
			{
			case VCIT_PacketReturned:
				fill_packet(d, it.u.Packet);
				break;
			case VCIT_Frame:
				if (d->verbose)
					kv_note("frame back: %ldx%ld, pts %lu, flags %lx", it.u.Frame->Crop.Width, it.u.Frame->Crop.Height, (ULONG)it.u.Frame->Pts,
					     it.u.Frame->Flags);
				frame_take(d, it.u.Frame);
				frame_dispose(d, it.u.Frame);
				if (d->flush_at != 0 && !d->flushed && d->frames >= d->flush_at)
					decode_flush(d);
				if (d->resignal_at != 0 && !d->resignaled && d->frames >= d->resignal_at)
					decode_resignal(d);
				break;
			case VCIT_Event:
				handle_event(d, &it.u.Event);
				break;
			default:
				kv_note("item %lu?", it.Type);
				break;
			}
		}
		if (d->failed || d->eos_seen || d->frames >= d->max_frames)
			return;
		u32 w0 = get_time(&d->t->waiter.clock);
		ULONG seen = waiter_wait(&d->t->waiter, 0, IDLE_MS);
		d->t_wait += get_time(&d->t->waiter.clock) - w0;
		if ((seen & waiter_sigmask(&d->t->waiter)) == 0)
		{
			kv_bool("decode.idle", seen == 0);
			kv_str("fail", seen == 0 ? "nothing happened" : "stopped");
			kv_note("nothing happened for %lu ms (or Ctrl-C): %lu frames, input %lu bytes in %lu packets%s", (ULONG)IDLE_MS, d->frames,
			     d->in_bytes, d->in_buffers, d->have_stream ? "" : " (no stream shape yet: not a stream the decoder takes)");
			d->failed = TRUE;
			return;
		}
	}
}

/**
 * run_late() - AGAIN: the frames that come after their run's end.
 * @d: the decode, its end of stream seen
 *
 * Until the session has given nothing for LATE_MS.
 *
 * Return: how many.
 */
static ULONG run_late(struct decode *d)
{
	ULONG late = 0;
	do
	{
		struct VCItem it;
		while (VC_Poll(d->s, &it))
		{
			if (it.Type == VCIT_PacketReturned)
				fill_packet(d, it.u.Packet); /* the end is sent: it is kept for the next run */
			else if (it.Type == VCIT_Event)
				handle_event(d, &it.u.Event);
			else if (it.Type == VCIT_Frame)
			{
				kv_note("a frame after the end: pts %lu", (ULONG)it.u.Frame->Pts);
				VC_ReleaseFrame(d->s, it.u.Frame);
				late++;
			}
		}
	} while ((waiter_wait(&d->t->waiter, 0, LATE_MS) & waiter_sigmask(&d->t->waiter)) != 0);
	return late;
}

/**
 * decode_again() - AGAIN: after the stream's end, the flush and the stream again, so many times.
 * @d: the decode, its first run over
 *
 * Every run's facts go out as run.N.*, the first run's too.  A run that
 * fails, or finds no end, is the last.
 */
static void decode_again(struct decode *d)
{
	if (d->again == 0)
		return;
	ULONG first = d->frames;
	for (ULONG n = 0; d->eos_seen && !d->failed; n++)
	{
		ULONG late = run_late(d);
		kv_unum(kv_at("run", n, "frames"), d->frames);
		kv_unum(kv_at("run", n, "late"), late);
		if (d->frames != first)
			d->again_why = "a run after the end of stream gave another number of frames";
		else if (late != 0)
			d->again_why = "frames came after their end of stream";
		if (n == d->again)
			return;
		keep_release(d);
		d->frames = 0;
		d->eos_seen = FALSE;
		if (stream_restart(d) == 0)
			decode_loop(d);
	}
}

/**
 * decode_summary() - The run's numbers, and its verdict.
 * @d:     the decode
 * @total: the run's microseconds
 *
 * Return: RETURN_OK; RETURN_FAIL when it failed; RETURN_WARN when a check failed (fail=).
 */
static int decode_summary(struct decode *d, u32 total)
{
	ULONG ms = total / 1000u;
	kv_unum("decode.frames", d->frames);
	kv_num("decode.width", d->si.Crop.Width);
	kv_num("decode.height", d->si.Crop.Height);
	kv_unum("decode.ms", ms);
	kv_fixed1("decode.fps", d->frames * 1000u, ms);
	kv_unum("decode.in_bytes", d->in_bytes);
	kv_unum("decode.in_packets", d->in_buffers);
	kv_unum("decode.first_frame_after", d->first_after);
	kv_unum("decode.out_kib", (ULONG)(d->out_bytes >> 10));
	kv_unum("decode.hash_ms", d->t_hash / 1000u);
	kv_unum("decode.wait_ms", d->t_wait / 1000u);
	kv_unum("decode.busy_pct", total != 0 ? (ULONG)(((u64)(total - d->t_wait)) * 100u / total) : 0);
	kv_bool("decode.eos", d->eos_seen);
	UBYTE in_digest[16];
	char in_text[33];
	md5_final(&d->in_md5, in_digest);
	digest_text(in_digest, in_text);
	kv_str("input.md5", in_text);
	kv_unum("input.aus", d->sent_frames);
	const char *why = d->again_why;
	if (d->ref != NULL)
	{
		BOOL count_differs = d->frames != d->ref_count && d->max_frames == NO_LIMIT;
		kv_unum("ref.compared", d->frames < d->ref_count ? d->frames : d->ref_count);
		kv_unum("ref.mismatches", d->mismatches);
		kv_bool("ref.count_differs", count_differs);
		if (d->mismatches != 0)
			why = "frames differ from the reference";
		else if (count_differs)
			why = "the frame count differs from the reference";
	}
	if (d->keep)
	{
		kv_unum("keep.changed", d->keep_changed);
		kv_unum("keep.sessions_min", d->keep_sessions_min);
		kv_unum("keep.sessions_max", d->keep_sessions_max);
		if (why == NULL && d->keep_changed != 0)
			why = "a held picture changed while it was held";
	}
	if (d->resignal_at != 0)
	{
		kv_num("resignal.rc", d->resignal_rc);
		if (why == NULL && (!d->resignaled || d->resignal_rc != 0))
			why = "the session was not moved to the other signal";
	}
	if (d->flush_at != 0)
	{
		kv_unum("flush.frames", d->after_flush);
		kv_unum("flush.stale", d->stale);
		kv_unum("flush.untimed", d->untimed);
		if (why == NULL && (!d->flushed || d->after_flush == 0 || d->stale != 0 || d->untimed != 0))
			why = "the flush left stale or untimed frames, or no frames";
	}
	if (d->failed)
		return RETURN_FAIL;
	if (d->frames == 0)
		why = "no frames";
	if (why != NULL)
	{
		kv_str("fail", why);
		return RETURN_WARN;
	}
	return RETURN_OK;
}

/**
 * decode_names() - DECODE's named arguments: ENCODING and COLORSPACE.
 * @t:    the tool; its color_space is set
 * @args: decode_template's
 * @file: the stream's name, whose suffix gives the codec without ENCODING
 *
 * Return: VCC_* of the stream, VCC_None (fail= printed) for a name this does not know.
 */
static ULONG decode_names(struct tool *t, LONG *args, const char *file)
{
	t->color_space = color_space_of_name(arg_str(args, ARG_COLORSPACE));
	if (t->color_space == COLOR_SPACE_UNNAMED)
	{
		kv_str("fail", "COLORSPACE: BT601, BT709, JPEG, BT709FULL, BT2020 or BT2020FULL");
		return VCC_None;
	}
	ULONG codec = codec_of(arg_str(args, ARG_ENCODING), file);
	if (codec == VCC_None)
		kv_str("fail", "ENCODING: H264, H265 or MJPEG");
	return codec;
}

/**
 * do_decode() - DECODE: the file through a native decoder session.
 * @t:    the tool
 * @args: decode_template's
 *
 * Return: RETURN_OK; RETURN_WARN when a check failed; RETURN_FAIL for arguments that make
 * no sense, a refused session or a failure; RETURN_ERROR when a file or memory is missing.
 */
int do_decode(struct tool *t, LONG *args)
{
	static struct decode d;
	memset(&d, 0, sizeof(d));
	const char *file = arg_str(args, ARG_FILE), *ref = arg_str(args, ARG_REF), *outname = arg_str(args, ARG_OUT);
	const char *outfmt_name = arg_str(args, ARG_OUTFORMAT);
	d.t = t;
	d.verbose = args[ARG_VERBOSE] != 0;
	d.hashes = args[ARG_HASHES] != 0;
	d.framed = args[ARG_FRAMED] != 0;
	d.nopts = args[ARG_NOPTS] != 0;
	d.norate = args[ARG_NORATE] != 0;
	d.fps = arg_num(args, ARG_FPS, 30u);
	d.max_frames = arg_num(args, ARG_FRAMES, NO_LIMIT);
	d.outfmt = outfmt_name != NULL ? format_of_name(outfmt_name) : VCF_I420;
	d.hash = args[ARG_NOHASH] == 0 && (d.outfmt == VCF_I420 || fmt_column(d.outfmt));
	d.flush_at = arg_num(args, ARG_FLUSH, 0);
	d.again = arg_num(args, ARG_AGAIN, 0);
	d.keep = args[ARG_KEEP] != 0;
	d.starve = args[ARG_STARVE] != 0;
	d.keep_sessions_min = NO_LIMIT;
	d.resignal_at = arg_num(args, ARG_RESIGNAL, 0);
	d.import_packets = arg_num(args, ARG_IMPORT, 0);
	d.import_frames = arg_num(args, ARG_IMPORTFRAMES, 0);
	d.width = arg_num(args, ARG_WIDTH, 0);
	d.height = arg_num(args, ARG_HEIGHT, 0);
	t->backend = arg_str(args, ARG_BACKEND);
	md5_init(&d.in_md5);
	ULONG codec = decode_names(t, args, file);
	if (codec == VCC_None)
		return RETURN_FAIL;
	d.hevc = codec == VCC_H265;
	BOOL extradata = args[ARG_EXTRADATA] != 0;
	const char *config_name = arg_str(args, ARG_CONFIG);
	const char *tag_text = arg_str(args, ARG_TAG);
	ULONG codec_tag = tag_text != NULL ? tag_of_name(tag_text) : 0u;
	if (tag_text != NULL && codec_tag == 0)
	{
		kv_str("fail", "TAG: one to four characters");
		return RETURN_FAIL;
	}
	if (d.outfmt == 0 || d.fps == 0 || (d.flush_at != 0 && (!d.framed || ref != NULL)) ||
	    (extradata && (!d.framed || (codec != VCC_H264 && codec != VCC_H265) || config_name != NULL)))
	{
		kv_str("fail", "OUTFORMAT: I420, NV12_COL128, NV12_10_COL128, RGB16, RGB24, BGR24, BGRA32 or RGBA32; FPS: 1 or more; FLUSH needs FRAMED, and no REF; "
		               "EXTRADATA needs FRAMED and H.264 or H.265, and no CONFIG");
		return RETURN_FAIL;
	}
	if (!unconverted_args(&d, args, ref != NULL))
		return RETURN_FAIL;
	kv_str("decode.file", file);
	kv_str("decode.codec", codec_name(codec));
	if (tag_text != NULL)
		kv_str("decode.tag", tag_text);
	kv_bool("decode.framed", d.framed);
	kv_bool("decode.hash", d.hash);
	kv_str("decode.out_format", format_name(d.outfmt));

	int rc = RETURN_ERROR;
	d.file = Open((CONST_STRPTR)file, MODE_OLDFILE);
	if (d.file == 0)
	{
		PrintFault(IoErr(), (CONST_STRPTR)file);
		kv_str("fail", "the stream did not open");
		return RETURN_ERROR;
	}
	Seek(d.file, 0, OFFSET_END);
	LONG size = Seek(d.file, 0, OFFSET_BEGINNING);
	d.file_size = size > 0 ? (ULONG)size : 0;
	if (d.framed)
	{
		d.stream = size > 0 ? AllocVec((ULONG)size, MEMF_ANY) : NULL;
		if (d.stream == NULL || Read(d.file, d.stream, size) != size)
		{
			kv_str("fail", "cannot read the stream into memory");
			goto out_files;
		}
		d.stream_len = (ULONG)size;
		if (extradata && !split_config(&d, arg_num(args, ARG_PAD, 0)))
		{
			kv_str("fail", "EXTRADATA: no SPS or PPS before the first picture, or no memory");
			goto out_files;
		}
		if (extradata)
			kv_unum("decode.extradata", d.config_len);
	}
	if (config_name != NULL)
	{
		if (!config_load(&d, config_name))
		{
			kv_str("fail", "CONFIG: the file did not read");
			goto out_files;
		}
		kv_unum("decode.extradata", d.config_len);
	}
	if (ref != NULL && !load_ref(&d, ref))
	{
		kv_str("fail", "the reference did not load");
		goto out_files;
	}
	if (outname != NULL)
	{
		d.outfile = Open((CONST_STRPTR)outname, MODE_NEWFILE);
		if (d.outfile == 0)
		{
			PrintFault(IoErr(), (CONST_STRPTR)outname);
			kv_str("fail", "the output file did not open");
			goto out_files;
		}
	}

	/* a native decoder session: the backend's own packets (an access unit mostly fits whole when framed; MJPEG takes a
	   whole picture per packet, so a JPEG file goes in one) */
	LONG err = 0;
	char backend_name[VC_BACKEND_NAME_SIZE];   /* what the open chose */
	char converter_name[VC_BACKEND_NAME_SIZE]; /* and put behind the decoder */
	d.chunk = arg_num(args, ARG_PACKET, d.framed ? 262144u : codec == VCC_MJPEG && d.file_size > 65536u ? d.file_size : 65536u);
	ULONG rate = d.framed && !d.norate ? d.fps : 0u;
	d.s = VC_OpenSessionTags(VCA_Codec, codec, VCA_Kind, VCK_Decoder, VCA_SigTask, (ULONG)t->waiter.task, VCA_SigMask, waiter_sigmask(&t->waiter),
	                         VCA_Framed, (ULONG)d.framed, VCA_FrameRateNum, rate, VCA_FrameRateDen, 1, VCA_InputCount, DECODE_PACKETS,
	                         VCA_InputSize, d.chunk, VCA_OutputFormat, d.open_format, VCA_Unconverted, (ULONG)d.unconverted,
	                         VCA_UnconvertedCount, d.unconverted_count, BACKEND_TAG(t), VCA_Extradata, (ULONG)d.config,
	                         VCA_ExtradataSize, d.config_len, VCA_CodecTag, codec_tag, VCA_Width, d.width, VCA_Height, d.height,
	                         COLOR_SPACE_TAG(t), VCA_ErrorPtr, (ULONG)&err, VCA_BackendName, (ULONG)backend_name,
	                         VCA_ConverterName, (ULONG)converter_name, TAG_DONE);
	kv_str("decode.session", d.s != NULL ? "open" : "refused");
	kv_str("decode.backend", backend_name);
	kv_str("decode.converter", converter_name);
	d.has_converter = converter_name[0] != 0;
	if (d.s == NULL)
	{
		kv_num("error", err);
		kv_str("fail", "the session was refused");
		rc = RETURN_FAIL;
		goto out_files;
	}
	u32 t_start = get_time(&t->waiter.clock);
	decode_import(&d);
	decode_loop(&d);
	decode_again(&d);
	keep_release(&d);
	unconverted_summary(&d);
	d.failed |= !present_close(d.present, d.s);
	rc = decode_summary(&d, get_time(&t->waiter.clock) - t_start);
	decode_backends();
	VC_CloseSession(d.s);
	d.s = NULL;
	decode_free_imports(&d);
out_files:
	if (d.outfile != 0)
		Close(d.outfile);
	Close(d.file);
	if (d.ref != NULL)
		FreeVec(d.ref);
	if (d.stream != NULL)
		FreeVec(d.stream);
	if (d.config != NULL)
		FreeVec(d.config);
	return rc;
}
