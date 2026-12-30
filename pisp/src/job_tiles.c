/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (C) 2021 - 2023, Raspberry Pi Ltd
 *
 * job_tiles.c - divides one direction of a job's picture into tiles.
 *
 * A port to C of libpisp's tiling (src/libpisp/backend/tiling/), reduced to
 * what pisp.codec uses of the block: one input picture, one output branch,
 * no mirroring, no compression.  The arithmetic follows libpisp exactly, so
 * the tiles are ones that the hardware is known to accept.
 * tests/logic/test_pispjob.py compares them with libpisp's own.
 *
 * How it works.  The horizontal and the vertical direction are tiled
 * separately, by the same code.  In each direction the picture passes
 * through a sequence of stages:
 *
 *   input      reads the picture from memory
 *   context    the common part of the pipe.  Its filters need some pixels
 *              around a tile, called the context, which it then removes
 *   split      passes the tile to the output branch
 *   crop       the branch cuts off what lies outside the part to convert
 *   downscale  \_ the scalers, if the job uses them
 *   resample   /
 *   output     writes the picture to memory
 *
 * Every stage can calculate which input pixels it needs for a range of output
 * pixels, and the other way round.  "Up" means towards the input and "down"
 * towards the output.  Each tile takes three passes over the stages, named as
 * in libpisp:
 *
 *   push_start_up   starts at the output, where the previous tile ended, and
 *                   calculates at which pixel each stage must start reading
 *   push_end_down   adds the longest tile to that start at the input, and
 *                   calculates how far each stage can get with those pixels.
 *                   On the way back (the *_push_end_up() functions) each
 *                   stage reduces its input to what the next stage uses
 *   push_crop_down  takes the pixels that the input really reads, and
 *                   records how many of them each stage has to cut off
 */
#include <exec/types.h>

#include <memory.h>

#include <job_internal.h>

#define CONTEXT_PIXELS 16     /* pixels the common part of the pipe needs on each side of a tile */
#define CONTEXT_ALIGN 2       /* a tile's start and end in the common part are multiples of this */
#define RESAMPLE_BEFORE 2     /* pixels the resampler's filter needs before the first one ... */
#define RESAMPLE_AFTER 3      /* ... and after the last one */
#define RESAMPLE_PHASE_ROOM 2 /* extra pixels at the end, for a tile that starts between two input pixels */
#define SCALE_ROUND_UP ((s32)PISP_SCALE_ONE - 1)

/* A range of pixels in one direction */
struct span
{
	s32 offset, length;
};

/* The pixels to cut off at the two ends of a span */
struct trim
{
	s32 start, end;
};

/* What one stage does with a tile */
struct region
{
	struct span in;  /* the pixels it receives */
	struct trim cut; /* the pixels it cuts off */
	struct span out; /* the pixels it produces */
};

/* The stages, in the order the picture passes through them */
enum stage_kind
{
	STAGE_INPUT,
	STAGE_CONTEXT,
	STAGE_SPLIT,
	STAGE_CROP,
	STAGE_DOWNSCALE,
	STAGE_RESAMPLE,
	STAGE_OUTPUT,
	STAGE_KINDS
};

/* The stages of one direction, and the tile being worked out */
struct pipe
{
	const struct tile_axis *axis;
	enum stage_kind kinds[STAGE_KINDS]; /* the stages in use, in order; a stage's index is its position here */
	s32 count;                          /* how many are in use */
	struct region regions[STAGE_KINDS]; /* indexed by kind; all zero for a stage not in use */
	BOOL first_tile;                    /* the tile is the first of the picture */
	BOOL failed;                        /* a stage cannot process the tile: the picture cannot be tiled */
};

static void push_start_up(struct pipe *pipe, s32 index, s32 output_start);
static s32 push_end_down(struct pipe *pipe, s32 index, s32 input_end);
static void push_crop_down(struct pipe *pipe, s32 index, struct span given);

/* ---- spans ---------------------------------------------------------------------------- */

/**
 * span_end() - Return the first pixel past a span.
 * @span: the span
 *
 * Return: its offset plus its length.
 */
static s32 span_end(const struct span *span)
{
	return span->offset + span->length;
}

/**
 * span_set_end() - Change the length of a span so that it ends at a given pixel.
 * @span: the span
 * @end:  the first pixel past its new end
 */
static void span_set_end(struct span *span, s32 end)
{
	span->length = end - span->offset;
}

/**
 * span_cut() - Work out what to cut off one span to get another.
 * @outer: the longer span
 * @inner: a span inside it
 *
 * Return: the pixels to cut off at the start and at the end.
 */
static struct trim span_cut(const struct span *outer, const struct span *inner)
{
	struct trim cut = {inner->offset - outer->offset, span_end(outer) - span_end(inner)};
	return cut;
}

/**
 * round_up_to() - Round a number up to a multiple.
 * @value: the number, not negative
 * @step:  the multiple; need not be a power of two, as ALIGN_UP() requires
 *
 * Return: the rounded number.
 */
static s32 round_up_to(s32 value, s32 step)
{
	return DIV_CEIL(value, step) * step;
}

/* ---- the stages' picture sizes ---------------------------------------------------------- */

/**
 * size_after() - Return the size of the whole picture as a stage produces it.
 * @pipe:  the pipe
 * @index: the stage's position
 *
 * Return: the size in pixels.
 */
static s32 size_after(const struct pipe *pipe, s32 index)
{
	for (; index >= 0; index--)
	{
		switch (pipe->kinds[index])
		{
		case STAGE_RESAMPLE:
			return pipe->axis->output_size;
		case STAGE_DOWNSCALE:
			return pipe->axis->downscale_size;
		case STAGE_CROP:
			return pipe->axis->crop_length;
		default:
			break; /* the stage does not change the size */
		}
	}
	return pipe->axis->input_size;
}

/**
 * size_before() - Return the size of the whole picture as a stage receives it.
 * @pipe:  the pipe
 * @index: the stage's position
 *
 * Return: the size in pixels.
 */
static s32 size_before(const struct pipe *pipe, s32 index)
{
	return size_after(pipe, index - 1);
}

/**
 * region_of() - Return the region of a stage.
 * @pipe:  the pipe
 * @index: the stage's position
 *
 * Return: the region.
 */
static struct region *region_of(struct pipe *pipe, s32 index)
{
	return &pipe->regions[pipe->kinds[index]];
}

/**
 * region_clear() - Mark a stage's region as empty.
 * @region: the region
 */
static void region_clear(struct region *region)
{
	memset(region, 0, sizeof(*region));
}

/* ---- the input ------------------------------------------------------------------------- */

/**
 * input_push_end_up() - Reduce the input's range to what the next stage uses.
 * @pipe:       the pipe
 * @index:      the input's position
 * @output_end: the first pixel the next stage does not need
 */
static void input_push_end_up(struct pipe *pipe, s32 index, s32 output_end)
{
	struct region *region = region_of(pipe, index);
	s32 input_end = round_up_to(output_end, pipe->axis->input_align);
	if (input_end > pipe->axis->input_size)
		input_end = pipe->axis->input_size;
	span_set_end(&region->out, output_end);
	span_set_end(&region->in, input_end);
}

/**
 * input_push_end_down() - Work out how far the input reads for a tile.
 * @pipe:      the pipe
 * @index:     the input's position
 * @input_end: the first pixel past the longest possible tile
 *
 * Return: the first pixel past the ones that the input reads.
 */
static s32 input_push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	struct region *region = region_of(pipe, index);
	if (input_end >= pipe->axis->input_size)
		input_end = pipe->axis->input_size;
	else
		input_end -= input_end % pipe->axis->input_align;
	span_set_end(&region->in, input_end);
	span_set_end(&region->out, input_end);
	input_push_end_up(pipe, index, push_end_down(pipe, index + 1, input_end));
	return span_end(&region->in);
}

/* ---- the context ------------------------------------------------------------------------ */

/**
 * context_push_start_up() - Work out where the common part of the pipe must start reading.
 * @pipe:         the pipe
 * @index:        the context's position
 * @output_start: the first pixel the branch needs
 */
static void context_push_start_up(struct pipe *pipe, s32 index, s32 output_start)
{
	struct region *region = region_of(pipe, index);
	s32 input_start = output_start - CONTEXT_PIXELS;
	if (input_start < 0)
		input_start = 0;
	input_start -= input_start % CONTEXT_ALIGN;
	region->out.offset = output_start;
	region->in.offset = input_start;
	push_start_up(pipe, index - 1, input_start);
}

/**
 * context_push_end_up() - Reduce the context's range to what the branch uses.
 * @pipe:       the pipe
 * @index:      the context's position
 * @output_end: the first pixel the branch does not need
 */
static void context_push_end_up(struct pipe *pipe, s32 index, s32 output_end)
{
	struct region *region = region_of(pipe, index);
	s32 input_end = round_up_to(output_end + CONTEXT_PIXELS, CONTEXT_ALIGN);
	if (input_end > size_before(pipe, index))
		input_end = size_before(pipe, index);
	span_set_end(&region->in, input_end);
	span_set_end(&region->out, output_end);
}

/**
 * context_push_end_down() - Work out how many pixels remain for the branch without the context.
 * @pipe:      the pipe
 * @index:     the context's position
 * @input_end: the first pixel past the available input
 *
 * Return: the first pixel past the ones that the context stage needs.
 */
static s32 context_push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	struct region *region = region_of(pipe, index);
	s32 output_end = input_end;
	if (input_end < size_before(pipe, index))
	{
		output_end -= output_end % CONTEXT_ALIGN;
		output_end -= CONTEXT_PIXELS;
	}
	span_set_end(&region->in, input_end);
	span_set_end(&region->out, output_end);
	context_push_end_up(pipe, index, push_end_down(pipe, index + 1, output_end));
	return span_end(&region->in);
}

/**
 * context_push_crop_down() - Record how many pixels the context stage removes.
 * @pipe:  the pipe
 * @index: the context's position
 * @given: the pixels it receives
 */
static void context_push_crop_down(struct pipe *pipe, s32 index, struct span given)
{
	struct region *region = region_of(pipe, index);
	BOOL aligned = given.offset % CONTEXT_ALIGN == 0 &&
	               (span_end(&given) % CONTEXT_ALIGN == 0 || span_end(&given) == size_before(pipe, index));
	region->out = aligned ? given : region->in;
	region->in = given;
	region->cut = span_cut(&region->in, &region->out);
	push_crop_down(pipe, index + 1, region->out);
}

/* ---- the split into output branches, of which one is used ------------------------------- */

/**
 * split_push_end_down() - Work out how far the output branch reads for a tile.
 * @pipe:      the pipe
 * @index:     the split's position
 * @input_end: the first pixel past the available input
 *
 * With several branches the longest range would decide, and every branch would
 * be told about it.  The second push_end_down() is that step of libpisp.
 *
 * Return: the first pixel past the ones that the branch needs.  If it can use
 * none, the tiling is marked as failed.
 */
static s32 split_push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	struct region *region = region_of(pipe, index);
	span_set_end(&region->in, 0);
	s32 branch_end = push_end_down(pipe, index + 1, input_end);
	if (branch_end > span_end(&region->in))
		span_set_end(&region->in, branch_end);
	if (region->in.length == 0)
	{
		pipe->failed = TRUE;
		return 0;
	}
	(void)push_end_down(pipe, index + 1, span_end(&region->in));
	return span_end(&region->in);
}

/* ---- the crop ---------------------------------------------------------------------------- */

/**
 * crop_usable() - Check whether a span is long enough for the block.
 * @span: the pixels left after the crop
 *
 * Return: TRUE if it has at least the smallest size of a tile.
 */
static BOOL crop_usable(const struct span *span)
{
	return span_end(span) >= (s32)PISP_TILE_MIN && span->length >= (s32)PISP_TILE_MIN;
}

/**
 * crop_push_end_up() - Reduce the crop's range to what the next stage uses.
 * @pipe:       the pipe
 * @index:      the crop's position
 * @output_end: the first pixel the next stage does not need
 */
static void crop_push_end_up(struct pipe *pipe, s32 index, s32 output_end)
{
	struct region *region = region_of(pipe, index);
	span_set_end(&region->in, output_end + pipe->axis->crop_offset);
	span_set_end(&region->out, output_end);
	if (!crop_usable(&region->out))
		region_clear(region);
}

/**
 * crop_push_end_down() - Work out which pixels of a tile lie in the part to convert.
 * @pipe:      the pipe
 * @index:     the crop's position
 * @input_end: the first pixel past the available input
 *
 * Return: the first pixel past the ones that the crop needs, 0 if the tile has
 * no usable pixels for the branch.
 */
static s32 crop_push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	struct region *region = region_of(pipe, index);
	s32 output_end = input_end - pipe->axis->crop_offset;
	if (output_end > pipe->axis->crop_length)
		output_end = pipe->axis->crop_length;
	span_set_end(&region->out, output_end);
	if (!crop_usable(&region->out))
	{
		region_clear(region);
		return 0;
	}
	span_set_end(&region->in, input_end);
	crop_push_end_up(pipe, index, push_end_down(pipe, index + 1, output_end));
	return span_end(&region->in);
}

/**
 * crop_push_crop_down() - Record how many pixels the crop removes.
 * @pipe:  the pipe
 * @index: the crop's position
 * @given: the pixels it receives
 */
static void crop_push_crop_down(struct pipe *pipe, s32 index, struct span given)
{
	struct region *region = region_of(pipe, index);
	if (!crop_usable(&region->out))
	{
		region_clear(region);
		return;
	}
	region->in = given;
	given.offset -= pipe->axis->crop_offset;
	region->cut = span_cut(&given, &region->out);
	push_crop_down(pipe, index + 1, region->out);
}

/* ---- the downscaler and the resampler ------------------------------------------------------ */

/**
 * scale_factor() - Return the factor of a scaling stage.
 * @pipe:  the pipe
 * @index: the stage's position
 *
 * Return: input size over output size; PISP_SCALE_ONE is 1.
 */
static s32 scale_factor(const struct pipe *pipe, s32 index)
{
	return pipe->kinds[index] == STAGE_DOWNSCALE ? pipe->axis->downscale_factor : pipe->axis->resample_factor;
}

/**
 * scale_push_start_up() - Work out where a scaling stage must start reading.
 * @pipe:         the pipe
 * @index:        the stage's position
 * @output_start: the first pixel the next stage needs
 *
 * The resampler's filter also needs pixels before the first one, except at the
 * start of the picture, where there are none.
 */
static void scale_push_start_up(struct pipe *pipe, s32 index, s32 output_start)
{
	struct region *region = region_of(pipe, index);
	s32 input_start = (output_start * scale_factor(pipe, index)) >> PISP_SCALE_SHIFT;
	if (pipe->kinds[index] == STAGE_RESAMPLE)
		input_start -= RESAMPLE_BEFORE;
	if (pipe->first_tile && input_start < 0)
		input_start = 0;
	region->out.offset = output_start;
	region->in.offset = input_start;
	push_start_up(pipe, index - 1, input_start);
}

/**
 * scale_push_end_up() - Reduce a scaling stage's range to what the output uses.
 * @pipe:       the pipe
 * @index:      the stage's position
 * @output_end: the first pixel the output does not need
 *
 * The downscaler reads all input pixels that its last output pixel covers.  The
 * resampler also needs the pixels its filter uses after the last one, and
 * RESAMPLE_PHASE_ROOM more.
 */
static void scale_push_end_up(struct pipe *pipe, s32 index, s32 output_end)
{
	struct region *region = region_of(pipe, index);
	s32 factor = scale_factor(pipe, index);
	s32 input_end;
	if (pipe->kinds[index] == STAGE_DOWNSCALE)
		input_end = (output_end * factor + SCALE_ROUND_UP) >> PISP_SCALE_SHIFT;
	else
		input_end = (((output_end - 1) * factor) >> PISP_SCALE_SHIFT) + RESAMPLE_AFTER + RESAMPLE_PHASE_ROOM + 1;
	if (input_end > size_before(pipe, index))
		input_end = size_before(pipe, index);
	span_set_end(&region->out, output_end);
	span_set_end(&region->in, input_end);
}

/**
 * scale_output_end() - Work out how many output pixels a scaling stage can produce.
 * @pipe:      the pipe
 * @index:     the stage's position
 * @input_end: the first pixel past the available input
 *
 * Return: the first pixel past the ones it can produce, limited to the picture
 * and to the longest tile.
 */
static s32 scale_output_end(struct pipe *pipe, s32 index, s32 input_end)
{
	const struct region *region = region_of(pipe, index);
	s32 factor = scale_factor(pipe, index);
	s32 output_end;
	if (pipe->kinds[index] == STAGE_DOWNSCALE)
		output_end = (s32)(((u32)input_end << PISP_SCALE_SHIFT) / (u32)factor);
	else
	{
		s32 last = input_end - 1;
		if (input_end < size_before(pipe, index))
			last -= RESAMPLE_AFTER + RESAMPLE_PHASE_ROOM;
		output_end = ((last << PISP_SCALE_SHIFT) + SCALE_ROUND_UP) / factor + 1;
	}
	if (output_end > size_after(pipe, index))
		output_end = size_after(pipe, index);
	if (output_end > region->out.offset + pipe->axis->tile_max) /* when enlarging */
		output_end = region->out.offset + pipe->axis->tile_max;
	return output_end;
}

/**
 * scale_push_end_down() - Work out how far a scaling stage gets with the available input.
 * @pipe:      the pipe
 * @index:     the stage's position
 * @input_end: the first pixel past the available input
 *
 * If the tile would leave fewer pixels at the end of the picture than the
 * smallest tile needs, the calculation is repeated with a shorter tile.
 *
 * Return: the first pixel past the ones that the stage needs.
 */
static s32 scale_push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	struct region *region = region_of(pipe, index);
	for (u32 attempt = 0; attempt < 2; attempt++)
	{
		span_set_end(&region->in, input_end);
		s32 output_end = scale_output_end(pipe, index, input_end);
		span_set_end(&region->out, output_end);
		scale_push_end_up(pipe, index, push_end_down(pipe, index + 1, output_end));
		s32 limit = size_before(pipe, index) - (s32)PISP_TILE_MIN;
		if (span_end(&region->out) >= size_after(pipe, index) || span_end(&region->in) <= limit)
			break;
		input_end = limit;
	}
	return span_end(&region->in);
}

/**
 * scale_push_crop_down() - Record how many pixels must be cut off before a scaling stage.
 * @pipe:  the pipe
 * @index: the stage's position
 * @given: the pixels it receives
 */
static void scale_push_crop_down(struct pipe *pipe, s32 index, struct span given)
{
	struct region *region = region_of(pipe, index);
	region->cut = span_cut(&given, &region->in);
	region->in = given;
	push_crop_down(pipe, index + 1, region->out);
}

/* ---- the output ---------------------------------------------------------------------------- */

/**
 * output_aligned_end() - Move the end of an output tile back to a multiple.
 * @end:   the first pixel past the tile
 * @size:  the size of the picture
 * @align: the multiple
 *
 * Return: the new end.  The end of the picture is returned unchanged.
 */
static s32 output_aligned_end(s32 end, s32 size, s32 align)
{
	return end < size ? end - end % align : end;
}

/**
 * output_push_end_down() - Work out where an output tile ends.
 * @pipe:      the pipe
 * @index:     the output's position
 * @input_end: the first pixel past the available input
 *
 * Uses the alignment that suits the memory system best if the tile then has at
 * least that many pixels, and the required alignment otherwise.
 *
 * Return: the first pixel past the ones written.
 */
static s32 output_push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	struct region *region = region_of(pipe, index);
	const struct tile_axis *axis = pipe->axis;
	s32 size = size_before(pipe, index);
	s32 output_end = input_end;
	s32 best = output_aligned_end(input_end, size, axis->align_best);
	s32 needed = output_aligned_end(input_end, size, axis->align_min);
	if (best >= region->out.offset + axis->align_best)
		output_end = best;
	else if (needed > region->out.offset || region->in.offset < size)
		output_end = needed;
	span_set_end(&region->in, output_end);
	span_set_end(&region->out, output_end);
	return output_end;
}

/**
 * output_push_crop_down() - Record how many pixels must be cut off before the output.
 * @pipe:  the pipe
 * @index: the output's position
 * @given: the pixels it receives
 */
static void output_push_crop_down(struct pipe *pipe, s32 index, struct span given)
{
	struct region *region = region_of(pipe, index);
	region->in = given;
	region->cut = span_cut(&given, &region->out);
}

/* ---- the three passes over the stages --------------------------------------------------- */

/**
 * push_start_up() - Work out where a stage, and every stage before it, must start reading.
 * @pipe:         the pipe
 * @index:        the stage's position
 * @output_start: the first pixel the stage must produce
 */
static void push_start_up(struct pipe *pipe, s32 index, s32 output_start)
{
	struct region *region = region_of(pipe, index);
	switch (pipe->kinds[index])
	{
	case STAGE_INPUT: /* its start may have to move back to a multiple */
		region->out.offset = output_start;
		region->in.offset = output_start - output_start % pipe->axis->input_align;
		break;
	case STAGE_CONTEXT:
		context_push_start_up(pipe, index, output_start);
		break;
	case STAGE_SPLIT:
		region->in.offset = output_start;
		region->in.length = 0;
		push_start_up(pipe, index - 1, output_start);
		break;
	case STAGE_CROP:
		region->out.offset = output_start;
		region->in.offset = output_start + pipe->axis->crop_offset;
		if (region->in.offset < 0)
			pipe->failed = TRUE;
		else
			push_start_up(pipe, index - 1, region->in.offset);
		break;
	case STAGE_DOWNSCALE:
	case STAGE_RESAMPLE:
		scale_push_start_up(pipe, index, output_start);
		break;
	default: /* STAGE_OUTPUT */
		region->out.offset = region->in.offset = output_start;
		push_start_up(pipe, index - 1, output_start);
		break;
	}
}

/**
 * push_end_down() - Work out how far a stage, and every stage after it, gets with the available input.
 * @pipe:      the pipe
 * @index:     the stage's position
 * @input_end: the first pixel past the available input
 *
 * Return: the first pixel past the ones that the stage needs.
 */
static s32 push_end_down(struct pipe *pipe, s32 index, s32 input_end)
{
	if (pipe->failed)
		return 0;
	switch (pipe->kinds[index])
	{
	case STAGE_INPUT:
		return input_push_end_down(pipe, index, input_end);
	case STAGE_CONTEXT:
		return context_push_end_down(pipe, index, input_end);
	case STAGE_SPLIT:
		return split_push_end_down(pipe, index, input_end);
	case STAGE_CROP:
		return crop_push_end_down(pipe, index, input_end);
	case STAGE_DOWNSCALE:
	case STAGE_RESAMPLE:
		return scale_push_end_down(pipe, index, input_end);
	default:
		return output_push_end_down(pipe, index, input_end);
	}
}

/**
 * push_crop_down() - Record how many pixels a stage, and every stage after it, cuts off.
 * @pipe:  the pipe
 * @index: the stage's position
 * @given: the pixels the stage receives
 */
static void push_crop_down(struct pipe *pipe, s32 index, struct span given)
{
	struct region *region = region_of(pipe, index);
	switch (pipe->kinds[index])
	{
	case STAGE_INPUT:
		region->cut = (struct trim){0, 0};
		region->out = given;
		push_crop_down(pipe, index + 1, given);
		break;
	case STAGE_CONTEXT:
		context_push_crop_down(pipe, index, given);
		break;
	case STAGE_SPLIT:
		region->in = given;
		push_crop_down(pipe, index + 1, given);
		break;
	case STAGE_CROP:
		crop_push_crop_down(pipe, index, given);
		break;
	case STAGE_DOWNSCALE:
	case STAGE_RESAMPLE:
		scale_push_crop_down(pipe, index, given);
		break;
	default:
		output_push_crop_down(pipe, index, given);
		break;
	}
}

/* ---- one direction ----------------------------------------------------------------------------- */

/**
 * pipe_make() - List the stages that one direction uses.
 * @pipe: receives the stages, with an empty tile
 * @axis: the direction
 */
static void pipe_make(struct pipe *pipe, const struct tile_axis *axis)
{
	memset(pipe, 0, sizeof(*pipe));
	pipe->axis = axis;
	pipe->kinds[pipe->count++] = STAGE_INPUT;
	pipe->kinds[pipe->count++] = STAGE_CONTEXT;
	pipe->kinds[pipe->count++] = STAGE_SPLIT;
	pipe->kinds[pipe->count++] = STAGE_CROP;
	if (axis->downscale)
		pipe->kinds[pipe->count++] = STAGE_DOWNSCALE;
	if (axis->resample)
		pipe->kinds[pipe->count++] = STAGE_RESAMPLE;
	pipe->kinds[pipe->count++] = STAGE_OUTPUT;
}

/**
 * pipe_tile_part() - Return the position and size of the tile just worked out.
 * @pipe: the pipe
 * @part: receives them
 *
 * The branch has one crop.  It cuts off what the crop stage removes and also what
 * must be cut off before the first stage after it.
 *
 * Return: TRUE; FALSE if the input would have to read other pixels than the pipe
 * needs, or if the tile writes nothing.
 */
static BOOL pipe_tile_part(const struct pipe *pipe, struct pisp_tile_part *part)
{
	const struct tile_axis *axis = pipe->axis;
	const struct region *input = &pipe->regions[STAGE_INPUT];
	const struct region *crop = &pipe->regions[STAGE_CROP];
	const struct region *downscale = &pipe->regions[STAGE_DOWNSCALE];
	const struct region *resample = &pipe->regions[STAGE_RESAMPLE];
	const struct region *output = &pipe->regions[STAGE_OUTPUT];
	const struct region *after_crop = axis->downscale ? downscale : axis->resample ? resample : output;
	if (input->out.offset != input->in.offset || input->out.length != input->in.length || crop->out.length == 0 || output->out.length == 0)
		return FALSE;
	part->in_offset = input->in.offset;
	part->in_length = input->in.length;
	part->crop_start = after_crop->cut.start + crop->cut.start;
	part->crop_end = after_crop->cut.end + crop->cut.end;
	if (axis->downscale)
	{
		part->resample_in_offset = downscale->out.offset;
		part->resample_in_length = downscale->out.length;
	}
	else
	{
		part->resample_in_offset = crop->out.offset - resample->cut.start;
		part->resample_in_length = crop->out.length - resample->cut.start - resample->cut.end;
	}
	part->out_offset = output->out.offset;
	part->out_length = output->out.length;
	return TRUE;
}

/**
 * pisp_axis_tile() - Divide one direction of a picture into tiles.
 * @axis:  the direction
 * @parts: receives the position and size of each tile
 * @limit: the most tiles allowed
 *
 * Return: the number of tiles; 0 if the picture cannot be divided within @limit.
 */
u32 pisp_axis_tile(const struct tile_axis *axis, struct pisp_tile_part *parts, u32 limit)
{
	struct pipe pipe;
	pipe_make(&pipe, axis);
	s32 last = pipe.count - 1;
	const struct region *output = &pipe.regions[STAGE_OUTPUT];
	const struct region *input = &pipe.regions[STAGE_INPUT];
	pipe.first_tile = TRUE;
	u32 count = 0;
	do
	{
		if (count == limit)
			return 0;
		push_start_up(&pipe, last, span_end(&output->out));
		(void)push_end_down(&pipe, 0, input->in.offset + axis->tile_max);
		if (pipe.failed)
			return 0;
		push_crop_down(&pipe, 0, input->in);
		if (!pipe_tile_part(&pipe, &parts[count++]))
			return 0;
		pipe.first_tile = FALSE;
	} while (span_end(&output->out) < size_before(&pipe, last));
	return count;
}
