/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvs_codecs.c - the codec table (VCB_QueryCodec()).  It has one row: a
 * presenter for sessions.
 */
#include <exec/types.h>

#include <memory.h>
#include <strutil.h>

#include <hvs_private.h>

/* Every picture format a plane can take, to ask place_format() about each */
static const UBYTE hvs_formats[] = {VCF_NV12_10_COL128, VCF_NV12_COL128, VCF_I420, VCF_NV12, VCF_BGRA32};

/**
 * hvs_formats_read() - Return the picture formats the display of this machine shows.
 * @base: the library base
 *
 * Return: VCF_MASK() of each; 0 without videoplane.resource.
 */
ULONG hvs_formats_read(const struct HvsBase *base)
{
	ULONG formats = 0;
	if (base->VideoPlaneBase == NULL)
		return 0;
	for (u32 i = 0; i < sizeof(hvs_formats); i++)
	{
		if ((base->display.Formats & VPF_MASK(place_format(hvs_formats[i]))) != 0)
			formats |= VCF_MASK(hvs_formats[i]);
	}
	return formats;
}

/**
 * codec_count() - Return the number of rows in the codec table.
 * @base: the library base
 *
 * Without planes the table is empty, and videocodec.library reports that no
 * backend presents.
 *
 * Return: 1 with a display that shows pictures, otherwise 0.
 */
ULONG codec_count(const struct HvsBase *base)
{
	return hvs_formats_read(base) != 0 && base->display.Planes != 0 ? 1 : 0;
}

/**
 * codec_query() - Return one row of the codec table (VCB_QueryCodec()).
 * @base:  the library base
 * @index: the row, starting at 0
 * @info:  receives the row, as far as its Size allows
 *
 * The sizes are those of the largest part of a picture a plane shows.
 *
 * Return: 0, or VCERR_BADPARAM if there is no such row.
 */
LONG codec_query(const struct HvsBase *base, ULONG index, struct VCCodecInfo *info)
{
	if (index >= codec_count(base))
		return VCERR_BADPARAM;
	struct VCCodecInfo row;
	memset(&row, 0, sizeof(row));
	row.Size = sizeof(row);
	row.Codec = VCC_Raw;
	row.Kind = VCK_Presenter;
	row.MaxWidth = base->display.MaxSourceWidth;
	row.MaxHeight = base->display.MaxSourceHeight;
	strlcpy((char *)row.Backend, LIBRARY_NAME, sizeof(row.Backend));
	row.Priority = VCB_PRIORITY_HARDWARE;
	row.Flags = VCCF_Session;
	row.InputFormats = hvs_formats_read(base);
	ULONG size = umin(info->Size, sizeof(row));
	memcpy(info, &row, size);
	info->Size = size;
	return 0;
}
