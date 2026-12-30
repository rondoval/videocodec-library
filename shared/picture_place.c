/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * picture_place.c - where a picture goes in an output frame, and how a
 * session's output tags change (picture_place.h).  No hardware here: a
 * backend fits the place to what its own hardware writes.
 */
#include <picture_place.h>

/* ---- rectangles ------------------------------------------------------------------ */

/**
 * rect_whole() - The whole of a picture as a rectangle.
 * @width:  its width
 * @height: its height
 *
 * Return: the rectangle at 0,0.
 */
struct VCRect rect_whole(u32 width, u32 height)
{
	struct VCRect rect = {0, 0, (LONG)width, (LONG)height};
	return rect;
}

/**
 * rect_inside() - Whether a rectangle is a non-empty part of a picture.
 * @rect:   the rectangle
 * @width:  the picture's width
 * @height: its height
 *
 * Return: TRUE if it is not empty and lies within the picture.
 */
BOOL rect_inside(const struct VCRect *rect, u32 width, u32 height)
{
	return rect->X >= 0 && rect->Y >= 0 && rect->Width > 0 && rect->Height > 0 && (u32)(rect->X + rect->Width) <= width &&
	       (u32)(rect->Y + rect->Height) <= height;
}

/**
 * rect_equal() - Whether two rectangles are the same.
 * @first:  one
 * @second: the other
 *
 * Return: TRUE if place and size match.
 */
BOOL rect_equal(const struct VCRect *first, const struct VCRect *second)
{
	return first->X == second->X && first->Y == second->Y && first->Width == second->Width && first->Height == second->Height;
}

/* ---- the picture's place ------------------------------------------------------------ */

/**
 * picture_place() - Where the picture goes in an output frame.
 * @params:     the session's parameters
 * @source_w:   the picture's width as shown, its pixels' aspect taken in (0 while unknown)
 * @source_h:   its height
 * @width:      the frame's width
 * @height:     its height
 * @row_pixels: pixels per row of the frame's buffer
 * @dest:       where the rectangle goes
 *
 * The tags it takes, and what each combination gives:
 *
 *   neither              the whole frame: the picture stretched to fill it
 *   VCA_DestRect         the client's rectangle, inside the frame's buffer
 *                        (@row_pixels wide, so it may reach past @width into
 *                        the pitch)
 *   VCA_KeepAspect       the picture fitted inside the whole frame with its
 *                        aspect as shown kept, centred, size and position even
 *   both                 as VCA_KeepAspect: the rectangle is ignored
 *
 * While the picture's size is unknown, VCA_KeepAspect falls back to the
 * other two; a backend places the picture again once the stream's shape is
 * known.
 *
 * Return: 0, or VCERR_BADPARAM for a rectangle outside the frame's buffer.
 */
LONG picture_place(const struct VCSessionParams *params, u32 source_w, u32 source_h, u32 width, u32 height, u32 row_pixels,
                   struct VCRect *dest)
{
	if (params->KeepAspect && source_w != 0 && source_h != 0)
	{
		u32 fit_w = width, fit_h = source_h * width / source_w;
		if (fit_h > height)
		{
			fit_h = height;
			fit_w = source_w * height / source_h;
		}
		fit_w &= ~1u;
		fit_h &= ~1u;
		dest->X = (LONG)(((width - fit_w) / 2u) & ~1u);
		dest->Y = (LONG)(((height - fit_h) / 2u) & ~1u);
		dest->Width = (LONG)fit_w;
		dest->Height = (LONG)fit_h;
		return 0;
	}
	if (params->HaveDestRect)
	{
		*dest = params->DestRect;
		return rect_inside(dest, row_pixels, height) ? 0 : VCERR_BADPARAM;
	}
	*dest = rect_whole(width, height);
	return 0;
}

/* ---- a change of the output tags ------------------------------------------------------ */

/**
 * picture_output_merge() - Take the output tags a client set into a session's parameters.
 * @params:  the session's parameters
 * @changes: the output tags the client set; 0 for one it did not
 *
 * A field given replaces the one kept.  A new format or width without a
 * pitch drops the pitch kept; a destination rectangle and "keep the aspect"
 * replace each other.
 */
void picture_output_merge(struct VCSessionParams *params, const struct VCSessionParams *changes)
{
	if (changes->OutputFormat != 0)
		params->OutputFormat = changes->OutputFormat;
	if (changes->OutputWidth != 0)
		params->OutputWidth = changes->OutputWidth;
	if (changes->OutputHeight != 0)
		params->OutputHeight = changes->OutputHeight;
	if (changes->OutputPitch != 0)
		params->OutputPitch = changes->OutputPitch;
	else if (changes->OutputWidth != 0 || changes->OutputFormat != 0)
		params->OutputPitch = 0; /* a new width: the natural pitch again unless told */
	if (changes->HaveDestRect)
	{
		params->DestRect = changes->DestRect;
		params->HaveDestRect = 1;
		params->KeepAspect = 0;
	}
	if (changes->KeepAspect)
	{
		params->KeepAspect = 1;
		params->HaveDestRect = 0;
	}
}

/**
 * picture_output_same() - Whether two parameter sets ask for the same output.
 * @first:  one set
 * @second: the other
 *
 * Return: TRUE if format, size, pitch and placement all match.
 */
BOOL picture_output_same(const struct VCSessionParams *first, const struct VCSessionParams *second)
{
	return first->OutputFormat == second->OutputFormat && first->OutputWidth == second->OutputWidth &&
	       first->OutputHeight == second->OutputHeight && first->OutputPitch == second->OutputPitch &&
	       first->HaveDestRect == second->HaveDestRect && first->KeepAspect == second->KeepAspect &&
	       rect_equal(&first->DestRect, &second->DestRect);
}
