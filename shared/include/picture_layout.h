/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * picture_layout.h - how a picture of each pixel format (VCF_*) is laid out
 * in its buffer: its planes, their offsets and pitches, and its size.  The
 * formats are described in libraries/videocodec.h.  Built into the backends
 * that convert pictures.
 */
#ifndef PICTURE_LAYOUT_H
#define PICTURE_LAYOUT_H

#include <exec/types.h>
#include <libraries/videocodec.h>
#include <types.h>

#define PICTURE_PLANES_MAX 3u /* the most planes a format has */

/*
 * The column formats (VCF_NV12_COL128, VCF_NV12_10_COL128) cut a picture into
 * vertical columns, stored one after the other.  Each row of a column is 128
 * bytes long, whatever the sample depth.
 */
#define COLUMN_BYTES 128u    /* bytes in one row of a column; at 8 bits also its samples */
#define COLUMN10_SAMPLES 96u /* 10-bit samples in one row of a column: three in each 32-bit word */

/* A picture's layout in a buffer */
struct vc_geometry
{
	u32 planes;                      /* 1 for a packed format, 2 with interleaved chroma, 3 with Y, U and V apart */
	u32 offset[PICTURE_PLANES_MAX];  /* each plane's start in the buffer, in bytes */
	u32 pitch[PICTURE_PLANES_MAX];   /* each plane's bytes per row; for a column format, the bytes of one column */
	u32 width, height;               /* the buffer: pixels per row, rows */
	u32 size;                        /* bytes of the whole picture */
};

BOOL format_is_planar(ULONG format);
BOOL format_is_column(ULONG format);
u32 format_bytes_per_pixel(ULONG format);
BOOL picture_geometry(ULONG format, u32 width, u32 height, u32 pitch, struct vc_geometry *geometry);
void frame_set_layout(struct VCFrame *frame, const struct vc_geometry *geometry);

#endif /* PICTURE_LAYOUT_H */
