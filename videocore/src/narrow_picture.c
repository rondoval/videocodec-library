/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * narrow_picture.c - converts a picture from the H.265 decoder's 10-bit
 * column format to the 8-bit one (VCF_NV12_10_COL128 and VCF_NV12_COL128 in
 * libraries/videocodec.h).  Each sample keeps its top eight bits.
 *
 * Both formats cut the picture into vertical columns 128 bytes wide, stored
 * one after the other.  A column holds its luma lines, then its chroma lines.
 * 128 bytes hold 128 samples at 8 bits, but only 96 at 10 bits, so four
 * 10-bit columns fill exactly three 8-bit ones.  Such a group of four is what
 * the fast assembly loop in narrow.S converts.  Columns that do not make up a
 * whole group are converted here, one sample at a time.
 *
 * The code works on the caller's buffers only: it allocates nothing and knows
 * nothing of sessions, so the tests can run it without an Amiga.
 */
#include <exec/types.h>

#include "narrow.h"

#define COLUMN_BYTES 128u     /* one line of a column, in both formats */
#define WIDE_SAMPLES 96u      /* 10-bit samples in one line of a column: 32 words of three */
#define WIDE_WORD_SAMPLES 3u  /* samples in a little-endian 32-bit word, first one lowest; the top two bits are unused */
#define WIDE_SAMPLE_BITS 10u  /* bits in a sample */
#define WIDE_DROPPED_BITS 2u  /* low bits dropped to make a sample 8 bits */

/**
 * wide_sample() - Read one sample of a 10-bit column picture as 8 bits.
 * @in:           the first 10-bit column
 * @column_bytes: the size of a whole column in bytes
 * @line:         the line within the column, counted through luma and chroma
 * @sample:       the sample's position in that line, counted across all columns
 *
 * Return: the sample's top eight bits.
 */
static UBYTE wide_sample(const UBYTE *in, ULONG column_bytes, ULONG line, ULONG sample)
{
	ULONG within = sample % WIDE_SAMPLES;
	const UBYTE *word = in + (sample / WIDE_SAMPLES) * column_bytes + line * COLUMN_BYTES + (within / WIDE_WORD_SAMPLES) * 4u;
	ULONG value = (ULONG)word[0] | (ULONG)word[1] << 8 | (ULONG)word[2] << 16 | (ULONG)word[3] << 24;
	value >>= WIDE_SAMPLE_BITS * (within % WIDE_WORD_SAMPLES);
	return (UBYTE)((value & ((1u << WIDE_SAMPLE_BITS) - 1u)) >> WIDE_DROPPED_BITS);
}

/**
 * narrow_rest() - Convert the columns after the last whole group, one sample at a time.
 * @in:           the first 10-bit column to convert
 * @in_columns:   the number of 10-bit columns left
 * @out:          the first 8-bit column to write
 * @out_columns:  the number of 8-bit columns to fill
 * @column_bytes: the size of a whole column in bytes, the same in both pictures
 *
 * The 8-bit columns can have room for more samples than the 10-bit ones hold.
 * That room is at the right, past the picture, and is filled with 0.
 */
static void narrow_rest(const UBYTE *in, ULONG in_columns, UBYTE *out, ULONG out_columns, ULONG column_bytes)
{
	ULONG lines = column_bytes / COLUMN_BYTES, held = in_columns * WIDE_SAMPLES;
	for (ULONG line = 0; line < lines; line++)
		for (ULONG sample = 0; sample < out_columns * COLUMN_BYTES; sample++)
			out[(sample / COLUMN_BYTES) * column_bytes + line * COLUMN_BYTES + sample % COLUMN_BYTES] =
			    sample < held ? wide_sample(in, column_bytes, line, sample) : 0;
}

/**
 * narrow_picture() - Convert a 10-bit column picture to an 8-bit one.
 * @wide:   the layout of the 10-bit picture
 * @narrow: the layout of the 8-bit picture
 * @in:     the 10-bit picture
 * @out:    where the 8-bit picture goes
 *
 * The two layouts describe the same picture and have the same column size in
 * bytes.  Their widths can differ, as each is rounded up to whole columns of
 * its own format.
 *
 * rpivid.codec rounds its 10-bit frames up to whole groups of four columns, so
 * narrow_groups() converts all of them.  Pictures of other widths leave up to
 * three columns for the slower narrow_rest().
 */
void narrow_picture(const struct vc_geometry *wide, const struct vc_geometry *narrow, const UBYTE *in, UBYTE *out)
{
	ULONG column_bytes = wide->pitch[0];
	ULONG in_columns = wide->width / WIDE_SAMPLES, out_columns = narrow->width / COLUMN_BYTES;
	ULONG groups = in_columns / NARROW_IN_COLUMNS;
	if (groups * NARROW_OUT_COLUMNS > out_columns) /* never write past the 8-bit picture */
		groups = out_columns / NARROW_OUT_COLUMNS;
	narrow_groups(in, out, groups, column_bytes / COLUMN_BYTES);
	in_columns -= groups * NARROW_IN_COLUMNS;
	out_columns -= groups * NARROW_OUT_COLUMNS;
	if (out_columns != 0)
		narrow_rest(in + groups * NARROW_IN_COLUMNS * column_bytes, in_columns, out + groups * NARROW_OUT_COLUMNS * column_bytes,
		            out_columns, column_bytes);
}
