/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * picture_layout.c - how a picture of each pixel format is laid out in its
 * buffer (picture_layout.h).  No hardware here: a backend checks for itself
 * whether its hardware takes the layout.
 */
#include <bits.h>
#include <memory.h>

#include <picture_layout.h>

#define ROW_GROUP 16u        /* planar and column pictures have a multiple of this many rows */
#define PLANAR_ROW_ALIGN 32u /* a planar picture's rows are a multiple of this many pixels unless the pitch says otherwise */

/* ---- pixel formats ---------------------------------------------------------------- */

/**
 * format_is_planar() - Check whether a format keeps luma and chroma in separate planes of rows.
 * @format: VCF_*
 *
 * Return: TRUE for I420, YV12, NV12, NV21 and I422.
 */
BOOL format_is_planar(ULONG format)
{
	return format == VCF_I420 || format == VCF_YV12 || format == VCF_NV12 || format == VCF_NV21 || format == VCF_I422;
}

/**
 * format_is_column() - Check whether a format lays the picture out in 128-byte columns.
 * @format: VCF_*
 *
 * Return: TRUE for the 8-bit and the 10-bit column format.
 */
BOOL format_is_column(ULONG format)
{
	return format == VCF_NV12_COL128 || format == VCF_NV12_10_COL128;
}

/**
 * format_bytes_per_pixel() - Return the bytes per pixel of a format's first plane.
 * @format: VCF_*
 *
 * Return: the bytes of a packed format, 1 for a planar one (its luma), 0 for
 * an unknown format.
 */
u32 format_bytes_per_pixel(ULONG format)
{
	switch (format)
	{
	case VCF_I420:
	case VCF_YV12:
	case VCF_NV12:
	case VCF_NV21:
	case VCF_I422:
	case VCF_NV12_COL128:
	case VCF_NV12_10_COL128:
	case VCF_CLUT8:
		return 1;
	case VCF_RGB16:
	case VCF_RGB16BE:
	case VCF_RGB15:
	case VCF_RGB15BE:
	case VCF_YUYV:
	case VCF_UYVY:
	case VCF_YVYU:
	case VCF_VYUY:
		return 2;
	case VCF_RGB24:
	case VCF_BGR24:
		return 3;
	case VCF_BGRA32:
	case VCF_RGBA32:
	case VCF_RGBX32:
	case VCF_BGRX32:
	case VCF_ARGB32:
	case VCF_ABGR32:
		return 4;
	default:
		return 0;
	}
}

/* ---- layouts ----------------------------------------------------------------------- */

/**
 * column_geometry() - Lay out a picture in a column format.
 * @format:   a column format
 * @width:    pixels per row
 * @height:   rows
 * @pitch:    bytes of one column, 0 for the natural size
 * @geometry: receives the layout, cleared by the caller
 *
 * A column holds its luma rows, then half as many rows of interleaved chroma.
 *
 * Return: TRUE; FALSE for a column size that is too small or not a multiple of 128 bytes.
 */
static BOOL column_geometry(ULONG format, u32 width, u32 height, u32 pitch, struct vc_geometry *geometry)
{
	u32 rows = ALIGN_UP(height, ROW_GROUP);
	u32 natural = COLUMN_BYTES * (rows + rows / 2u);
	u32 column_bytes = pitch != 0 ? pitch : natural;
	u32 samples = format == VCF_NV12_10_COL128 ? COLUMN10_SAMPLES : COLUMN_BYTES;
	u32 columns = DIV_CEIL(width, samples);
	if (column_bytes < natural || column_bytes % COLUMN_BYTES != 0)
		return FALSE;
	geometry->planes = 2;
	geometry->width = columns * samples;
	geometry->height = rows;
	geometry->pitch[0] = geometry->pitch[1] = column_bytes;
	geometry->offset[1] = COLUMN_BYTES * rows;
	geometry->size = columns * column_bytes;
	return TRUE;
}

/**
 * planar_geometry() - Lay out a picture whose luma and chroma are separate planes of rows.
 * @format:   a planar format
 * @width:    pixels per row
 * @height:   rows
 * @pitch:    bytes per luma row, 0 for the natural pitch
 * @geometry: receives the layout, cleared by the caller
 *
 * NV12 and NV21 keep their chroma right after the rows the caller names, as
 * a camera delivers them.  The other formats round the rows up first.
 *
 * Return: TRUE; FALSE for a pitch that is odd or shorter than a row.
 */
static BOOL planar_geometry(ULONG format, u32 width, u32 height, u32 pitch, struct vc_geometry *geometry)
{
	BOOL interleaved = format == VCF_NV12 || format == VCF_NV21;
	u32 rows = interleaved ? height : ALIGN_UP(height, ROW_GROUP);
	u32 row_bytes = pitch != 0 ? pitch : ALIGN_UP(width, PLANAR_ROW_ALIGN);
	if (row_bytes < width || (row_bytes & 1u) != 0)
		return FALSE;
	u32 luma = row_bytes * rows;
	geometry->width = row_bytes;
	geometry->height = rows;
	geometry->pitch[0] = row_bytes;
	if (interleaved)
	{
		geometry->planes = 2;
		geometry->pitch[1] = row_bytes;
		geometry->offset[1] = luma;
		geometry->size = luma + row_bytes * (rows / 2u);
		return TRUE;
	}
	u32 chroma_rows = format == VCF_I422 ? rows : rows / 2u;
	u32 chroma = (row_bytes / 2u) * chroma_rows;
	BOOL v_first = format == VCF_YV12;
	geometry->planes = 3;
	geometry->pitch[1] = geometry->pitch[2] = row_bytes / 2u;
	geometry->offset[1] = v_first ? luma + chroma : luma;
	geometry->offset[2] = v_first ? luma : luma + chroma;
	geometry->size = luma + 2u * chroma;
	return TRUE;
}

/**
 * packed_geometry() - Lay out a picture that is a single plane of whole pixels.
 * @bytes_per_pixel: the format's
 * @width:           pixels per row
 * @height:          rows
 * @pitch:           bytes per row, 0 for the natural pitch
 * @geometry:        receives the layout, cleared by the caller
 *
 * The pitch must be a whole number of pixels: an MMAL format has no stride,
 * so the VPU derives it from the width.
 *
 * Return: TRUE; FALSE for a pitch shorter than a row or not of whole pixels.
 */
static BOOL packed_geometry(u32 bytes_per_pixel, u32 width, u32 height, u32 pitch, struct vc_geometry *geometry)
{
	u32 row_bytes = pitch != 0 ? pitch : width * bytes_per_pixel;
	if (row_bytes < width * bytes_per_pixel || row_bytes % bytes_per_pixel != 0)
		return FALSE;
	geometry->planes = 1;
	geometry->width = row_bytes / bytes_per_pixel;
	geometry->height = height;
	geometry->pitch[0] = row_bytes;
	geometry->size = row_bytes * height;
	return TRUE;
}

/**
 * picture_geometry() - Work out a picture's layout in its buffer.
 * @format:   VCF_*
 * @width:    pixels per row of the buffer (not of the visible picture)
 * @height:   rows
 * @pitch:    bytes per row, or bytes per column for a column format; 0 for the natural value
 * @geometry: receives the layout
 *
 * Return: TRUE; FALSE for an unknown format, an empty picture, or a pitch the format cannot have.
 */
BOOL picture_geometry(ULONG format, u32 width, u32 height, u32 pitch, struct vc_geometry *geometry)
{
	u32 bytes_per_pixel = format_bytes_per_pixel(format);
	if (bytes_per_pixel == 0 || width == 0 || height == 0)
		return FALSE;
	memset(geometry, 0, sizeof(*geometry));
	if (format_is_column(format))
		return column_geometry(format, width, height, pitch, geometry);
	if (format_is_planar(format))
		return planar_geometry(format, width, height, pitch, geometry);
	return packed_geometry(bytes_per_pixel, width, height, pitch, geometry);
}

/**
 * frame_set_layout() - Describe a frame's buffer to the client: size, planes, offsets, pitches.
 * @frame:    the client's frame
 * @geometry: the layout
 */
void frame_set_layout(struct VCFrame *frame, const struct vc_geometry *geometry)
{
	frame->Width = geometry->width;
	frame->Height = geometry->height;
	frame->Planes = geometry->planes;
	for (u32 i = 0; i < PICTURE_PLANES_MAX; i++)
	{
		frame->Offset[i] = geometry->offset[i];
		frame->Pitch[i] = geometry->pitch[i];
	}
}
