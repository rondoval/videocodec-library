/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * videocore_codecs.c - what this backend does: the codec table the frontend
 * reads (VCB_QueryCodec()), and the questions asked of it.
 */
#include <devtree.h>
#include <emu68_features.h>
#include <memory.h>
#include <strutil.h>

#include <videocore_private.h>
#include <session_internal.h>

/* What the decoders write and the H.264 encoder reads: I420 natively, the RGB formats through the ISP */
#define PIPELINE_FORMATS \
	(VCF_MASK(VCF_I420) | VCF_MASK(VCF_RGB16) | VCF_MASK(VCF_RGB24) | VCF_MASK(VCF_BGR24) | VCF_MASK(VCF_BGRA32) | VCF_MASK(VCF_RGBA32))
/* What the converter reads and writes: those, NV12 and NV21, planar 4:2:2, the four packed 4:2:2 orders, and the RGB
   formats without alpha (as RGBA and BGRA) */
#define CONVERTER_FORMATS                                                                                                  \
	(PIPELINE_FORMATS | VCF_MASK(VCF_NV12) | VCF_MASK(VCF_NV21) | VCF_MASK(VCF_I422) | VCF_MASK(VCF_YUYV) |              \
	 VCF_MASK(VCF_UYVY) | VCF_MASK(VCF_YVYU) | VCF_MASK(VCF_VYUY) | VCF_MASK(VCF_RGBX32) | VCF_MASK(VCF_BGRX32))
/* One way only: it reads the H.265 decoder's column frames, the 10-bit ones in sessions only, where the 68k narrows them
   first (session_narrow.c); and writes YV12 (it would read its chroma planes swapped) */
#define CONVERTER_READS (CONVERTER_FORMATS | VCF_MASK(VCF_NV12_COL128) | VCF_MASK(VCF_NV12_10_COL128))
#define CONVERTER_WRITES (CONVERTER_FORMATS | VCF_MASK(VCF_YV12))
#define JPEG_ENCODER_READS (VCF_MASK(VCF_I420) | VCF_MASK(VCF_RGBA32))

#define BOTH (VCCF_Session | VCCF_Image)

/*
 * The still pictures are image calls only (videocore_image.c), written in
 * any format: by the pipeline itself where it writes that format and
 * layout, else through the converter.  output_formats is what a decoder or
 * converter writes; input_formats what an encoder or converter reads, which
 * its sessions keep to (codec_reads()).
 */
static const struct
{
	UWORD codec, kind, max_level, flags;
	ULONG output_formats, input_formats;
} codec_table[] = {
    {VCC_H264, VCK_Decoder, 42, VCCF_Session, PIPELINE_FORMATS, 0}, /* in real time at 4.2's ceiling; the level is not checked */
    {VCC_MJPEG, VCK_Decoder, 0, VCCF_Session, PIPELINE_FORMATS, 0},
    {VCC_JPEG, VCK_Decoder, 0, VCCF_Image, PIPELINE_FORMATS, 0},
    {VCC_PNG, VCK_Decoder, 0, VCCF_Image, PIPELINE_FORMATS, 0},
    {VCC_GIF, VCK_Decoder, 0, VCCF_Image, PIPELINE_FORMATS, 0},
    {VCC_BMP, VCK_Decoder, 0, VCCF_Image, PIPELINE_FORMATS, 0},
    {VCC_TGA, VCK_Decoder, 0, VCCF_Image, PIPELINE_FORMATS, 0},
    {VCC_PPM, VCK_Decoder, 0, VCCF_Image, PIPELINE_FORMATS, 0},
    {VCC_Raw, VCK_Converter, 0, BOTH, CONVERTER_WRITES, CONVERTER_READS},
    {VCC_JPEG, VCK_Encoder, 0, BOTH, 0, JPEG_ENCODER_READS},
    {VCC_H264, VCK_Encoder, 40, VCCF_Session, 0, PIPELINE_FORMATS}, /* specified at level 4.0; higher levels in the headers */
};

/**
 * codec_still() - Whether a codec is a still picture's, which only the image calls decode.
 * @codec: VCC_*
 *
 * Return: TRUE for JPEG, PNG, GIF, BMP, TGA and PPM.
 */
BOOL codec_still(ULONG codec)
{
	return image_codec_encoding(codec) != 0;
}

/**
 * codec_image_allowed() - Whether the image calls take a kind and codec.
 * @kind:  VCK_*
 * @codec: VCC_*
 *
 * Return: TRUE for a row of the table with VCCF_Image.
 */
BOOL codec_image_allowed(ULONG kind, ULONG codec)
{
	for (u32 i = 0; i < ARRAY_SIZE(codec_table); i++)
		if (codec_table[i].kind == kind && codec_table[i].codec == codec)
			return (codec_table[i].flags & VCCF_Image) != 0;
	return FALSE;
}

/**
 * codec_reads() - Whether an encoder or the converter reads a pixel format.
 * @kind:   VCK_*
 * @codec:  VCC_*
 * @format: VCF_*
 *
 * Return: TRUE for a format of the row's input formats.
 */
BOOL codec_reads(ULONG kind, ULONG codec, ULONG format)
{
	for (u32 i = 0; i < ARRAY_SIZE(codec_table); i++)
		if (codec_table[i].kind == kind && codec_table[i].codec == codec)
			return format < 32u && (codec_table[i].input_formats & VCF_MASK(format)) != 0;
	return FALSE;
}

/**
 * vpu_usable() - Whether this backend can use the VPU on this machine.
 * @SysBase:        exec
 * @DeviceTreeBase: devicetree.resource
 *
 * The device tree must have the message link (VCHIQ) that vchiq.device reaches
 * the VPU through, and Emu68 the cache opcodes that cache_ops.h uses.  On an
 * Emu68 without them the first cache operation would crash the machine.
 *
 * Return: FALSE on a Pi 5, whose firmware offers no codecs, where Emu68 keeps the link for itself, and on an
 * Emu68 without the opcodes.
 */
BOOL vpu_usable(struct ExecBase *SysBase, APTR DeviceTreeBase)
{
	if (!emu68_has_dcache_range_ops(SysBase))
	{
		Kprintf("[videocore] this Emu68 has no cache range opcodes\n");
		return FALSE;
	}
	return CDT_FindKeyByCompatible(DeviceTreeBase, NULL, (CONST_STRPTR) "brcm,bcm2711-vchiq", DT_STATUS_OKAY) != NULL || /* Pi 4, CM4 */
	       CDT_FindKeyByCompatible(DeviceTreeBase, NULL, (CONST_STRPTR) "brcm,bcm2836-vchiq", DT_STATUS_OKAY) != NULL;   /* Pi 3, Zero 2 W */
}

/**
 * codec_count() - The rows of the codec table.
 * @base: the library base
 *
 * A machine on which the VPU cannot be used (vpu_usable()) has none of these
 * codecs: with an empty table videocodec.library says so, or takes another
 * backend, before any session is opened.
 *
 * Return: how many rows codec_query() answers.
 */
ULONG codec_count(const struct VideoCoreBase *base)
{
	return base->vpu_usable ? ARRAY_SIZE(codec_table) : 0;
}

/**
 * codec_query() - One row of the codec table (VCB_QueryCodec()).
 * @base:  the library base
 * @index: the row, 0 upward
 * @info:  the caller's structure, filled as far as its Size reaches
 *
 * Every codec here runs on the VPU and claims 1920x1080.  The H.264 decoder
 * takes other shapes up to 2032 pixels wide and 8192 macroblocks too
 * (1080x1920 among them), and refuses larger ones (session_decoder.c).
 *
 * Return: 0, or VCERR_BADPARAM past the last row.
 */
LONG codec_query(const struct VideoCoreBase *base, ULONG index, struct VCCodecInfo *info)
{
	if (index >= codec_count(base))
		return VCERR_BADPARAM;
	struct VCCodecInfo row;
	memset(&row, 0, sizeof(row));
	row.Size = sizeof(row);
	row.Codec = codec_table[index].codec;
	row.Kind = codec_table[index].kind;
	row.MaxWidth = 1920;
	row.MaxHeight = 1080;
	row.MaxLevel = codec_table[index].max_level;
	row.OutputFormats = codec_table[index].output_formats;
	strlcpy((char *)row.Backend, LIBRARY_NAME, sizeof(row.Backend));
	row.Priority = VCB_PRIORITY_HARDWARE;
	row.Flags = codec_table[index].flags;
	row.InputFormats = codec_table[index].input_formats;
	ULONG size = umin(info->Size, sizeof(row));
	memcpy(info, &row, size);
	info->Size = size;
	return 0;
}
