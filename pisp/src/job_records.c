/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (C) 2021 - 2025, Raspberry Pi Ltd
 *
 * job_records.c - writes the tile records of a job (struct pisp_tile), which
 * the PiSP Back End reads from memory.
 *
 * A port to C of the part of libpisp's backend_prepare.cpp that fills in the
 * tiles, reduced to one input picture and one output branch.
 * tests/logic/test_pispjob.py compares the records with libpisp's own.
 */
#include <exec/types.h>

#include <byteorder.h>
#include <memory.h>

#include <job_internal.h>

#define COLUMN10_WORD_SAMPLES 3u /* 10-bit samples in one 32-bit word of a column format */
#define COLUMN10_WORD_BYTES 4u

/**
 * record_u16() - Convert a value to a 16-bit field of a tile record.
 * @value: the value; bits that do not fit are dropped
 *
 * Return: the value in the block's byte order.
 */
static __le16 record_u16(s32 value)
{
	return le16((u16)value);
}

/**
 * phase_set() - Set a phase for all channels of an output branch.
 * @phases: the field of the tile record
 * @branch: the output branch
 * @phase:  the phase
 */
static void phase_set(__le16 phases[PISP_TILE_CHANNELS][PISP_TILE_BRANCHES], u32 branch, u32 phase)
{
	for (u32 channel = 0; channel < PISP_TILE_CHANNELS; channel++)
		phases[channel][branch] = record_u16((s32)phase);
}

/**
 * input_offsets() - Work out where a pixel of the input picture is stored.
 * @surfaces: the job's formats and strides
 * @x:        the pixel's column
 * @y:        its row
 * @luma:     receives its offset in bytes from the start of the first plane
 * @chroma:   receives the offset of its chroma from the start of the chroma plane
 *
 * In a column format, each column of the picture is stored as a whole, one
 * after the other.  The strides are then the distances between columns.
 */
static void input_offsets(const struct job_surfaces *surfaces, u32 x, u32 y, u32 *luma, u32 *chroma)
{
	if ((surfaces->in_format & PISP_FORMAT_COLUMNS) == 0)
	{
		*luma = y * surfaces->in_stride + x;
		*chroma = y / 2 * surfaces->in_stride2 + x / 2;
		return;
	}
	BOOL is_10bit = (surfaces->in_format & PISP_FORMAT_BITS_MASK) == PISP_FORMAT_BITS_10;
	u32 samples = is_10bit ? PISP_COLUMN_SAMPLES_10 : PISP_COLUMN_SAMPLES_8;
	u32 column = x / samples;
	u32 sample = x % samples;
	u32 bytes = is_10bit ? sample / COLUMN10_WORD_SAMPLES * COLUMN10_WORD_BYTES : sample;
	*luma = column * surfaces->in_stride + y * PISP_COLUMN_BYTES + bytes;
	*chroma = column * surfaces->in_stride2 + y / 2 * PISP_COLUMN_BYTES + bytes;
}

/**
 * output_pixel_bytes() - Return the bytes per pixel of an output format.
 * @format: the value of the output's format register, for a format with one plane
 *
 * Return: 4 with a fourth byte, 2 for 4:2:2, otherwise 3.
 */
static u32 output_pixel_bytes(u32 format)
{
	if (format & PISP_FORMAT_32BPP)
		return 4;
	return (format & PISP_FORMAT_SAMPLING_MASK) == PISP_FORMAT_422 ? 2 : 3;
}

/**
 * downscale_phase() - Work out the downscaler's phase at the start of a tile.
 * @offset: the tile's first pixel in the picture the downscaler produces
 * @factor: the downscaler's factor in this direction
 *
 * The phase is the part of the first input pixel that belongs to this tile:
 * PISP_SCALE_ONE if the tile starts exactly on an input pixel, as in libpisp.
 * If the direction is not reduced, the specification asks for 0 (7.5.40).
 * libpisp does not treat that case separately.
 *
 * Return: the phase, with PISP_SCALE_SHIFT fraction bits.
 */
static u32 downscale_phase(s32 offset, s32 factor)
{
	if (factor == (s32)PISP_SCALE_ONE)
		return 0;
	return PISP_SCALE_ONE - ((u32)(offset * factor) & (PISP_SCALE_ONE - 1));
}

/**
 * resample_phase() - Work out the resampler's phase at the start of a tile.
 * @offset: the tile's first pixel in the output picture
 * @factor: the resampler's factor in this direction
 *
 * Return: the phase, rounded down to one of the filter's PISP_RESAMPLE_PHASES,
 * with PISP_SCALE_SHIFT fraction bits.
 */
static u32 resample_phase(s32 offset, s32 factor)
{
	u32 position = ((u32)offset * PISP_RESAMPLE_PHASES * (u32)factor) >> PISP_SCALE_SHIFT;
	return ((position % PISP_RESAMPLE_PHASES) << PISP_SCALE_SHIFT) / PISP_RESAMPLE_PHASES;
}

/**
 * part_fits() - Check that a tile has the smallest size at every stage, in one direction.
 * @part: the tile's position and size in that direction
 *
 * Return: TRUE if it has.
 */
static BOOL part_fits(const struct pisp_tile_part *part)
{
	const s32 min = (s32)PISP_TILE_MIN;
	return part->in_length - part->crop_start - part->crop_end >= min && part->resample_in_length >= min && part->out_length >= min;
}

/**
 * tile_fits() - Check that the block can process a tile.
 * @tiling: both directions of the job
 * @x:      the tile's horizontal position and size
 * @y:      its vertical position and size
 *
 * The last tile of a row may be narrower than the smallest size after the
 * input.  No other tile may.
 *
 * Return: TRUE if it can.
 */
static BOOL tile_fits(const struct job_tiling *tiling, const struct pisp_tile_part *x, const struct pisp_tile_part *y)
{
	const s32 min = (s32)PISP_TILE_MIN;
	BOOL last_of_row = x->out_offset + x->out_length == tiling->x.output_size;
	return x->in_length >= min && y->in_length >= min && part_fits(y) && (last_of_row || part_fits(x));
}

/**
 * record_write() - Write the record of one tile.
 * @tiling:   both directions of the job
 * @surfaces: the job's formats and strides
 * @x:        the tile's horizontal position and size
 * @y:        its vertical position and size
 * @edges:    PISP_TILE_EDGE_* of the picture's edges the tile lies on
 * @tile:     receives the record
 *
 * The scalers' phases differ from tile to tile, so that the scaled tiles join
 * without a visible seam.
 */
static void record_write(const struct job_tiling *tiling, const struct job_surfaces *surfaces, const struct pisp_tile_part *x,
                         const struct pisp_tile_part *y, u8 edges, struct pisp_tile *tile)
{
	const u32 branch = surfaces->branch;
	u32 luma, chroma;
	input_offsets(surfaces, (u32)x->in_offset, (u32)y->in_offset, &luma, &chroma);
	memset(tile, 0, sizeof(*tile));
	tile->edges = edges;
	tile->input_addr_offset = le32(luma);
	tile->input_addr_offset2 = le32(chroma);
	tile->input_x = record_u16(x->in_offset);
	tile->input_y = record_u16(y->in_offset);
	tile->input_width = record_u16(x->in_length);
	tile->input_height = record_u16(y->in_length);
	tile->crop_x_start[branch] = record_u16(x->crop_start);
	tile->crop_x_end[branch] = record_u16(x->crop_end);
	tile->crop_y_start[branch] = record_u16(y->crop_start);
	tile->crop_y_end[branch] = record_u16(y->crop_end);
	if (tiling->x.downscale)
	{
		phase_set(tile->downscale_phase_x, branch, downscale_phase(x->resample_in_offset, tiling->x.downscale_factor));
		phase_set(tile->downscale_phase_y, branch, downscale_phase(y->resample_in_offset, tiling->y.downscale_factor));
	}
	tile->resample_in_width[branch] = record_u16(x->resample_in_length);
	tile->resample_in_height[branch] = record_u16(y->resample_in_length);
	if (tiling->x.resample)
	{
		phase_set(tile->resample_phase_x, branch, resample_phase(x->out_offset, tiling->x.resample_factor));
		phase_set(tile->resample_phase_y, branch, resample_phase(y->out_offset, tiling->y.resample_factor));
	}
	tile->output_x[branch] = record_u16(x->out_offset);
	tile->output_y[branch] = record_u16(y->out_offset);
	tile->output_width[branch] = record_u16(x->out_length);
	tile->output_height[branch] = record_u16(y->out_length);
	tile->output_addr_offset[branch] = le32((u32)y->out_offset * surfaces->out_stride + (u32)x->out_offset * output_pixel_bytes(surfaces->out_format));
}

/**
 * pisp_records_write() - Write the records of all tiles of a job.
 * @tiling:   both directions of the job
 * @surfaces: the job's formats and strides
 * @across:   the horizontal position and size of each column of tiles
 * @columns:  the number of columns
 * @down:     the vertical position and size of each row of tiles
 * @rows:     the number of rows
 * @tiles:    receives @columns x @rows records, row by row, which is the order the block requires
 *
 * Return: TRUE; FALSE if a tile is smaller than the block can process.
 */
BOOL pisp_records_write(const struct job_tiling *tiling, const struct job_surfaces *surfaces, const struct pisp_tile_part *across,
                        u32 columns, const struct pisp_tile_part *down, u32 rows, struct pisp_tile *tiles)
{
	for (u32 row = 0; row < rows; row++)
	{
		u8 row_edges = (u8)((row == 0 ? PISP_TILE_EDGE_TOP : 0) | (row == rows - 1 ? PISP_TILE_EDGE_BOTTOM : 0));
		for (u32 column = 0; column < columns; column++)
		{
			u8 edges = (u8)(row_edges | (column == 0 ? PISP_TILE_EDGE_LEFT : 0) | (column == columns - 1 ? PISP_TILE_EDGE_RIGHT : 0));
			if (!tile_fits(tiling, &across[column], &down[row]))
				return FALSE;
			record_write(tiling, surfaces, &across[column], &down[row], edges, tiles++);
		}
	}
	return TRUE;
}
