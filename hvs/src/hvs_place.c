/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvs_place.c - a session's pictures and their place on the screen, as
 * videoplane.resource takes them (struct VPConfig): the format, the colour
 * space, the part of a picture to show and the rectangle of the screen it is
 * scaled to.
 */
#include <exec/types.h>

#include <memory.h>

#include <hvs_private.h>

#define HVS_COORD_MAX 0x7fff /* a place on the screen is a signed 16-bit number, a size an unsigned one no larger */

/**
 * place_format() - Return the resource's name for a picture format.
 * @format: VCF_*
 *
 * Return: VPF_*, or 0 for a format no plane takes.
 */
ULONG place_format(ULONG format)
{
	switch (format)
	{
	case VCF_NV12_10_COL128:
		return VPF_COLUMNS_10;
	case VCF_NV12_COL128:
		return VPF_COLUMNS_8;
	case VCF_I420:
		return VPF_I420;
	case VCF_NV12:
		return VPF_NV12;
	case VCF_BGRA32:
		return VPF_BGRA32;
	default:
		return 0;
	}
}

/**
 * place_colour() - Return the resource's name for a colour space.
 * @space: VCCS_*
 * @rows:  the picture's rows, for a space that is not known
 *
 * An unknown space is guessed as videocodec.library's decoders do
 * (VC_ColorSpaceOf()).
 *
 * Return: VPC_*.
 */
static ULONG place_colour(ULONG space, u32 rows)
{
	if (space == VCCS_Unknown)
		space = VC_ColorSpaceOf(VC_MATRIX_UNSPECIFIED, FALSE, rows);
	switch (space)
	{
	case VCCS_BT709:
		return VPC_BT709;
	case VCCS_JPEG:
		return VPC_BT601_FULL;
	case VCCS_BT709_Full:
		return VPC_BT709_FULL;
	case VCCS_BT2020:
		return VPC_BT2020;
	case VCCS_BT2020_Full:
		return VPC_BT2020_FULL;
	default:
		return VPC_BT601;
	}
}

/**
 * source_usable() - Check the part of a picture a session is to show.
 * @rect:     the part
 * @geometry: the layout of a frame
 *
 * Return: TRUE if it is not empty and lies in the frame.
 */
static BOOL source_usable(const struct VCRect *rect, const struct vc_geometry *geometry)
{
	return rect->X >= 0 && rect->Y >= 0 && rect->Width > 0 && rect->Height > 0 &&
	       (u32)rect->X + (u32)rect->Width <= geometry->width && (u32)rect->Y + (u32)rect->Height <= geometry->height;
}

/**
 * dest_usable() - Check the place on the screen a session's pictures go to.
 * @rect: the place, in the screen's pixels
 *
 * A place may reach past the screen's edges, where the display cuts it off.
 *
 * Return: TRUE if it is not empty and its numbers fit the resource's fields.
 */
static BOOL dest_usable(const struct VCRect *rect)
{
	return rect->X >= -HVS_COORD_MAX && rect->X <= HVS_COORD_MAX && rect->Y >= -HVS_COORD_MAX && rect->Y <= HVS_COORD_MAX && rect->Width > 0 &&
	       rect->Width <= HVS_COORD_MAX && rect->Height > 0 && rect->Height <= HVS_COORD_MAX;
}

/**
 * place_set() - Put a part and a place into a session's config.
 * @session: the session
 * @source:  the part of a picture to show
 * @dest:    the place on the screen
 *
 * Return: 0, or VCERR_BADPARAM for a rectangle that cannot be used; the config
 * is then unchanged.
 */
static LONG place_set(struct hvs_session *session, const struct VCRect *source, const struct VCRect *dest)
{
	if (!source_usable(source, &session->input) || !dest_usable(dest))
		return VCERR_BADPARAM;
	struct VPConfig *config = &session->config;
	config->SourceX = (UWORD)source->X;
	config->SourceY = (UWORD)source->Y;
	config->SourceWidth = (UWORD)source->Width;
	config->SourceHeight = (UWORD)source->Height;
	config->Left = (WORD)dest->X;
	config->Top = (WORD)dest->Y;
	config->Width = (UWORD)dest->Width;
	config->Height = (UWORD)dest->Height;
	return 0;
}

/**
 * place_source() - Return the part of a picture a session shows now.
 * @session: the session, its config made
 *
 * Return: the rectangle, in the picture's pixels.
 */
static struct VCRect place_source(const struct hvs_session *session)
{
	const struct VPConfig *config = &session->config;
	return (struct VCRect){config->SourceX, config->SourceY, config->SourceWidth, config->SourceHeight};
}

/**
 * place_dest() - Return the place on the screen a session's pictures go to now.
 * @session: the session, its config made
 *
 * Return: the rectangle, in the screen's pixels.
 */
static struct VCRect place_dest(const struct hvs_session *session)
{
	const struct VPConfig *config = &session->config;
	return (struct VCRect){config->Left, config->Top, config->Width, config->Height};
}

/**
 * place_config() - Make a session's config from the parameters of its open.
 * @session: the session; its format, its frame layout and its screen are set
 * @params:  the parsed tags
 *
 * Without a source rectangle the whole picture named by VCA_Width and
 * VCA_Height is shown, without a place it fills the screen.  A picture with
 * alpha (VCF_BGRA32) is laid over what is under it by each pixel's alpha.
 *
 * Return: 0, or VCERR_BADPARAM for a rectangle that cannot be used.
 */
LONG place_config(struct hvs_session *session, const struct VCSessionParams *params)
{
	struct VPConfig *config = &session->config;
	const struct vc_geometry *input = &session->input;
	memset(config, 0, sizeof(*config));
	config->Size = sizeof(*config);
	config->Screen = session->screen_memory;
	config->Format = place_format(session->format);
	config->ColorSpace = place_colour(params->ColorSpace, params->Height);
	/* the resource counts a column in rows, luma and chroma together */
	if (format_is_column(session->format))
		config->Pitch[0] = input->pitch[0] / COLUMN_BYTES;
	else
	{
		for (u32 i = 0; i < input->planes; i++)
			config->Pitch[i] = input->pitch[i];
	}
	config->Alpha = HVS_ALPHA_OPAQUE;
	config->Flags = session->format == VCF_BGRA32 ? VPCF_PIXELALPHA : 0;

	struct VCRect source = {0, 0, (LONG)params->Width, (LONG)params->Height};
	struct VCRect dest = {0, 0, (LONG)session->screen_width, (LONG)session->screen_height};
	return place_set(session, params->HaveSourceRect ? &params->SourceRect : &source, params->HaveDestRect ? &params->DestRect : &dest);
}

/**
 * place_change() - Change the part a session shows or its place (VCB_SetAttrs()).
 * @session: the session
 * @changes: the parsed tags; Changed says which were given
 *
 * A presenter has no output frames: a size, a format or a pitch for them is
 * refused, and so is VCA_KeepAspect, since the place is the caller's to
 * work out.
 *
 * Return: 0 with the config changed; VCERR_UNSUPPORTED for a tag a presenter
 * does not take, VCERR_BADPARAM for a rectangle that cannot be used.
 */
LONG place_change(struct hvs_session *session, const struct VCSessionParams *changes)
{
	if ((changes->Changed & ~(VCSPF_OutputGeometry | VCSPF_SourceRect)) != 0)
		return VCERR_UNSUPPORTED;
	if (changes->OutputFormat != 0 || changes->OutputWidth != 0 || changes->OutputHeight != 0 || changes->OutputPitch != 0 ||
	    changes->KeepAspect)
		return VCERR_UNSUPPORTED;
	struct VCRect source = place_source(session), dest = place_dest(session);
	if ((changes->Changed & VCSPF_SourceRect) != 0 && changes->HaveSourceRect)
		source = changes->SourceRect;
	if ((changes->Changed & VCSPF_OutputGeometry) != 0 && changes->HaveDestRect)
		dest = changes->DestRect;
	return place_set(session, &source, &dest);
}
