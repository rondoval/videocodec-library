/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_job.h - the job builder: turns a conversion into the register values
 * and the tile records that the PiSP Back End needs for it
 * (docs/architecture.md, "pisp.codec"; pisp_regs.h explains the terms).
 *
 * The builder accesses no hardware and only the caller's memory, so the
 * logic tests run it on the PC (tests/logic/pispjob.c).
 */
#ifndef PISP_JOB_H
#define PISP_JOB_H

#include <exec/types.h>
#include <libraries/videocodec.h>
#include <types.h>

#include <pisp_regs.h>

#define PISP_TILES_MAX 64u    /* the most tiles of a job: libpisp's limit; the block's counter has 8 bits */
#define PISP_JOB_REGS_MAX 96u /* the most registers of a job; the largest job needs 83 */

/* A conversion to build a job for */
struct pisp_request
{
	u32 version;          /* the block's version register, which says what this chip can do */
	ULONG in_format;      /* VCF_NV12_COL128, VCF_NV12_10_COL128 or VCF_I420 */
	u32 in_stride;        /* bytes from row to row of the first plane; for a column format, from column to column */
	u32 in_stride2;       /* the same for the chroma planes */
	struct VCRect source; /* the part of the input picture to convert, in pixels; all four values even */
	ULONG out_format;     /* VCF_*, one of pisp_formats_written() */
	u32 out_width;        /* the size of the picture to write, in pixels */
	u32 out_height;
	u32 out_stride;       /* bytes from row to row of the output memory */
	ULONG colour;         /* VCCS_*: the colour space of the input */
	BOOL downscaler;      /* TRUE: use the downscaler for a reduction to less than half the size */
};

/* A register and the value to write to it */
struct pisp_reg
{
	u16 offset;
	u32 value;
};

/* A tile's position and size in one direction, at each stage; the grid of tiles combines the two directions */
struct pisp_tile_part
{
	s32 in_offset, in_length;                   /* the pixels read from the input */
	s32 crop_start, crop_end;                   /* the pixels the output branch cuts off at each end before it scales */
	s32 resample_in_offset, resample_in_length; /* the pixels the resampler receives */
	s32 out_offset, out_length;                 /* the pixels written */
};

/* A finished job */
struct pisp_job
{
	u32 branch;     /* the output branch that writes the picture: the output address goes into its registers */
	u32 reg_count;
	struct pisp_reg regs[PISP_JOB_REGS_MAX]; /* all registers of the job except the addresses */
	u32 tile_count; /* the number of tile records */
	struct pisp_tile_part parts[2][PISP_TILES_MAX]; /* working memory of the builder: horizontal, vertical */
};

ULONG pisp_formats_read(void);
ULONG pisp_formats_written(u32 version);
BOOL pisp_version_known(u32 version);
u32 pisp_output_bytes(ULONG format);
LONG pisp_job_build(const struct pisp_request *request, struct pisp_job *job, struct pisp_tile *tiles);

#endif /* PISP_JOB_H */
