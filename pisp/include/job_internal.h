/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * job_internal.h - what the job builder's source files share:
 *
 *   job_build.c    chooses the stages of a job and works out their registers
 *   job_tables.c   the colour matrices and the resampler's filters
 *   job_tiles.c    divides one direction of the picture into tiles
 *   job_records.c  writes the tile records from the tiles of both directions
 */
#ifndef JOB_INTERNAL_H
#define JOB_INTERNAL_H

#include <pisp_job.h>

/* The values of a matrix stage: output = coeffs * input + offsets */
struct pisp_matrix
{
	s16 coeffs[PISP_MATRIX_COEFFS];   /* row by row; PISP_MATRIX_ONE is 1.0 */
	s32 offsets[PISP_MATRIX_OFFSETS]; /* 65536 << PISP_MATRIX_FRACTION is full scale */
};

/* The resampler's filters */
enum pisp_filter
{
	PISP_FILTER_LANCZOS3, /* for enlarging to twice the size and more */
	PISP_FILTER_LANCZOS2, /* for anything between twice and half the size */
	PISP_FILTER_MITCHELL, /* for reducing to less than half ("michel-netravali" in libpisp) */
	PISP_FILTER_COUNT
};

/* One direction of a job (horizontal or vertical), as the tiling needs it.  All sizes are in pixels. */
struct tile_axis
{
	s32 input_size;       /* the size of the input picture */
	s32 input_align;      /* a tile's start in the input must be a multiple of this */
	s32 crop_offset;      /* the part of the input to convert */
	s32 crop_length;
	BOOL downscale;       /* the downscaler is used */
	s32 downscale_factor; /* its factor, input over output; PISP_SCALE_ONE is 1 */
	s32 downscale_size;   /* the size of the picture it produces */
	BOOL resample;        /* the resampler is used */
	s32 resample_factor;  /* its factor, input over output */
	s32 output_size;      /* the size of the picture written, in the output format's pixels */
	s32 align_best;       /* an output tile should end on a multiple of this */
	s32 align_min;        /* an output tile must end on a multiple of this */
	s32 tile_max;         /* the longest tile */
};

/* Both directions of a job */
struct job_tiling
{
	struct tile_axis x, y;
};

/* The picture formats and memory layout of a job, as the tile records need them */
struct job_surfaces
{
	u32 branch;                /* the output branch used */
	u32 in_format;             /* the value of the input's format register */
	u32 in_stride, in_stride2; /* as in struct pisp_request */
	u32 out_format;            /* the value of the output's format register */
	u32 out_stride;
};

/* job_tables.c */
const struct pisp_matrix *pisp_matrix_for(ULONG colour);
const s16 *pisp_filter_coeffs(enum pisp_filter filter);

/* job_tiles.c */
u32 pisp_axis_tile(const struct tile_axis *axis, struct pisp_tile_part *parts, u32 limit);

/* job_records.c */
BOOL pisp_records_write(const struct job_tiling *tiling, const struct job_surfaces *surfaces, const struct pisp_tile_part *across,
                        u32 columns, const struct pisp_tile_part *down, u32 rows, struct pisp_tile *tiles);

#endif /* JOB_INTERNAL_H */
