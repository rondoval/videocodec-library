/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_codecs.c - the codec table (VCB_QueryCodec()).  It has one row: a
 * converter for sessions.
 */
#include <exec/types.h>

#include <memory.h>
#include <strutil.h>

#include <pisp_private.h>

/**
 * codec_count() - Return the number of rows in the codec table.
 * @base: the library base, its lock held
 *
 * The first call starts the block once to read its version (pisp_probe()).
 * Without a usable block the table is empty, and videocodec.library uses another
 * backend or reports that there is none.
 *
 * Return: 1 with a block of a known version, otherwise 0.
 */
ULONG codec_count(struct PispBase *base)
{
	pisp_probe(base);
	return pisp_formats_written(base->version) != 0 ? 1 : 0;
}

/**
 * codec_query() - Return one row of the codec table (VCB_QueryCodec()).
 * @base:  the library base, its lock held
 * @index: the row, starting at 0
 * @info:  receives the row, as far as its Size allows
 *
 * The output formats depend on the version of the block
 * (pisp_formats_written()).
 *
 * Return: 0, or VCERR_BADPARAM if there is no such row.
 */
LONG codec_query(struct PispBase *base, ULONG index, struct VCCodecInfo *info)
{
	if (index >= codec_count(base))
		return VCERR_BADPARAM;
	struct VCCodecInfo row;
	memset(&row, 0, sizeof(row));
	row.Size = sizeof(row);
	row.Codec = VCC_Raw;
	row.Kind = VCK_Converter;
	row.MaxWidth = PISP_MAX_WIDTH;
	row.MaxHeight = PISP_MAX_HEIGHT;
	row.OutputFormats = pisp_formats_written(base->version);
	strlcpy((char *)row.Backend, LIBRARY_NAME, sizeof(row.Backend));
	row.Priority = VCB_PRIORITY_HARDWARE;
	row.Flags = VCCF_Session;
	row.InputFormats = pisp_formats_read();
	ULONG size = umin(info->Size, sizeof(row));
	memcpy(info, &row, size);
	info->Size = size;
	return 0;
}
