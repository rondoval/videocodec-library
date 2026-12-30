/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_plan.c - works out a session's geometry from its parameters: the
 * layout of its input frames, where the picture goes in an output frame, and
 * the job that converts one to the other (pisp_job.h).  It accesses no
 * hardware.
 */
#include <exec/types.h>

#include <memory.h>
#include <picture_place.h>

#include <pisp_private.h>

#define FORMATS_END 32u /* VCF_* values are below this, so that VCF_MASK() works */

/**
 * format_in_mask() - Check whether a set of formats contains a format.
 * @formats: VCF_MASK() of each format in the set
 * @format:  any value a client may have passed
 *
 * Return: TRUE if it does.
 */
static BOOL format_in_mask(ULONG formats, ULONG format)
{
	return format < FORMATS_END && (formats & VCF_MASK(format)) != 0;
}

/**
 * plan_input() - Work out the layout of the input frames and the part to convert.
 * @params: the session's parameters
 * @plan:   receives both
 *
 * The size limit applies to the part to convert, not to the frame: a frame
 * with 10-bit columns can be wider than the largest picture, because its width
 * is rounded up to whole columns.  Pictures of another shape are accepted if
 * they have no more pixels than the largest one.
 *
 * Return: 0; VCERR_UNSUPPORTED for a format the block cannot read or a picture
 * that is too large; VCERR_BADPARAM for an empty picture, an invalid pitch or
 * a source rectangle outside the frame.
 */
static LONG plan_input(const struct VCSessionParams *params, struct pisp_plan *plan)
{
	const ULONG format = params->InputFormat;
	if (!format_in_mask(pisp_formats_read(), format))
		return VCERR_UNSUPPORTED;
	if (!picture_geometry(format, params->Width, params->Height, params->InputPitch, &plan->input))
		return VCERR_BADPARAM;
	plan->in_format = format;
	plan->in_align = format_is_column(format) ? PISP_COLUMN_ALIGN : PISP_PLANAR_ALIGN;
	plan->source = params->HaveSourceRect ? params->SourceRect : rect_whole(params->Width, params->Height);
	if (!rect_inside(&plan->source, params->Width, params->Height))
		return VCERR_BADPARAM;
	/* divided, not multiplied: the product of two large sizes does not fit 32 bits */
	if ((u32)plan->source.Height > PISP_MAX_WIDTH * PISP_MAX_HEIGHT / (u32)plan->source.Width)
		return VCERR_UNSUPPORTED;
	return 0;
}

/**
 * plan_place() - Adjust the picture's position in an output frame to the block's alignment.
 * @params: the session's parameters
 * @plan:   the plan; dest is adjusted, dest_offset and dest_bytes are set
 *
 * The address the block writes to must be a multiple of 16 bytes.  The left edge
 * of the picture must therefore be a multiple of 4 pixels at 32 bits per pixel,
 * and of 16 pixels at 24 bits.  A position that the backend chose itself
 * (VCA_KeepAspect) is moved to the left.  A client's rectangle is not changed.
 *
 * Return: 0, or VCERR_BADPARAM if a client's rectangle is not aligned.
 */
static LONG plan_place(const struct VCSessionParams *params, struct pisp_plan *plan)
{
	u32 step = PISP_OUTPUT_ALIGN_MIN / (plan->out_pixel_bytes == 4 ? 4u : 1u);
	u32 left = (u32)plan->dest.X;
	if (left % step != 0)
	{
		if (params->HaveDestRect && !params->KeepAspect)
			return VCERR_BADPARAM;
		plan->dest.X = (LONG)(left - left % step);
	}
	plan->dest_offset = (u32)plan->dest.Y * plan->out_pitch + (u32)plan->dest.X * plan->out_pixel_bytes;
	plan->dest_bytes = ((u32)plan->dest.Height - 1u) * plan->out_pitch + (u32)plan->dest.Width * plan->out_pixel_bytes;
	return 0;
}

/**
 * plan_output() - Work out the output frames and the picture's position in them.
 * @params:  the session's parameters
 * @version: the block's version register
 * @plan:    the plan, its input part complete
 *
 * Defaults: the size of the part to convert; BGRX32, which every version of the
 * block can write; and the pitch rounded up to the multiple of 64 bytes that the
 * block requires.
 *
 * Return: 0; VCERR_UNSUPPORTED for a format this version cannot write;
 * VCERR_BADPARAM for an invalid pitch or position.
 */
static LONG plan_output(const struct VCSessionParams *params, u32 version, struct pisp_plan *plan)
{
	ULONG format = params->OutputFormat != 0 ? params->OutputFormat : VCF_BGRX32;
	if (!format_in_mask(pisp_formats_written(version), format))
		return VCERR_UNSUPPORTED;
	u32 pixel_bytes = pisp_output_bytes(format);
	u32 width = params->OutputWidth != 0 ? params->OutputWidth : (u32)plan->source.Width;
	u32 height = params->OutputHeight != 0 ? params->OutputHeight : (u32)plan->source.Height;
	u32 pitch = params->OutputPitch != 0 ? params->OutputPitch : ALIGN_UP(width * pixel_bytes, PISP_OUTPUT_STRIDE_ALIGN);
	if (pitch < width * pixel_bytes || pitch % PISP_OUTPUT_STRIDE_ALIGN != 0)
		return VCERR_BADPARAM;
	plan->out_format = format;
	plan->out_pixel_bytes = pixel_bytes;
	plan->out_height = height;
	plan->out_pitch = pitch;
	plan->out_bytes = pitch * height;
	LONG error = picture_place(params, (u32)plan->source.Width, (u32)plan->source.Height, width, height, pitch / pixel_bytes, &plan->dest);
	return error != 0 ? error : plan_place(params, plan);
}

/**
 * plan_make() - Work out a session's geometry and its job.
 * @params:  the session's parameters
 * @version: the block's version register
 * @plan:    receives the geometry
 * @job:     receives the job
 * @tiles:   receives the job's tile records; must have room for PISP_TILES_MAX
 *
 * If the client did not set a colour space, the job builder uses full-range
 * BT.601, as videocore.codec does.  For a converter behind a decoder,
 * videocodec.library always sets the colour space of the stream.
 *
 * Return: 0; VCERR_UNSUPPORTED or VCERR_BADPARAM for parameters the block cannot
 * process.
 */
LONG plan_make(const struct VCSessionParams *params, u32 version, struct pisp_plan *plan, struct pisp_job *job,
               struct pisp_tile *tiles)
{
	memset(plan, 0, sizeof(*plan));
	LONG error = plan_input(params, plan);
	if (error == 0)
		error = plan_output(params, version, plan);
	if (error != 0)
		return error;
	struct pisp_request request = {
	    .version = version,
	    .in_format = plan->in_format,
	    .in_stride = plan->input.pitch[0],
	    .in_stride2 = plan->input.pitch[1],
	    .source = plan->source,
	    .out_format = plan->out_format,
	    .out_width = (u32)plan->dest.Width,
	    .out_height = (u32)plan->dest.Height,
	    .out_stride = plan->out_pitch,
	    .colour = params->ColorSpace,
	    .downscaler = TRUE,
	};
	return pisp_job_build(&request, job, tiles);
}
