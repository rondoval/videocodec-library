/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (C) 2021 - 2025, Raspberry Pi Ltd
 *
 * job_build.c - works out the job for a conversion: which stages of the PiSP
 * Back End are used, and the values of their registers.  job_tiles.c and
 * job_records.c add the tiles.
 *
 * A picture passes through the block as follows.  The input reads YCbCr
 * samples straight into the RGB half of the pipe.  The first matrix (CCM)
 * converts them to RGB, with the channels in the order in which the output
 * writes them to memory.  One output branch then crops, scales and writes the
 * picture.
 *
 * The scaling rules, the choice of filter and the workaround for the missing
 * 32-bit output of the BCM2712 C0 are ported from libpisp to C and to integer
 * arithmetic (updateSmartResize() and finaliseConfig() in
 * backend_prepare.cpp, and examples/convert.cpp).
 */
#include <exec/types.h>

#include <memory.h>

#include <job_internal.h>

/* An output format */
struct out_layout
{
	ULONG format;   /* VCF_* */
	u8 channels[3]; /* the channel in each of the first three bytes: 0 is R, 1 is G, 2 is B */
	u8 bytes;       /* bytes per pixel */
	BOOL alpha;     /* the fourth byte is alpha and must be 255 */
};

static const struct out_layout layouts[] = {
    {VCF_RGB24, {0, 1, 2}, 3, FALSE},  {VCF_BGR24, {2, 1, 0}, 3, FALSE},  {VCF_RGBX32, {0, 1, 2}, 4, FALSE},
    {VCF_BGRX32, {2, 1, 0}, 4, FALSE}, {VCF_RGBA32, {0, 1, 2}, 4, TRUE},  {VCF_BGRA32, {2, 1, 0}, 4, TRUE},
};

/* Values of the format registers */
#define FORMAT_COLUMNS_8 (PISP_FORMAT_THREE_CHANNELS | PISP_FORMAT_COLUMNS | PISP_FORMAT_420 | PISP_FORMAT_SEMI_PLANAR | PISP_FORMAT_BITS_8)
#define FORMAT_COLUMNS_10 (PISP_FORMAT_THREE_CHANNELS | PISP_FORMAT_COLUMNS | PISP_FORMAT_420 | PISP_FORMAT_SEMI_PLANAR | PISP_FORMAT_BITS_10)
#define FORMAT_I420 (PISP_FORMAT_THREE_CHANNELS | PISP_FORMAT_420 | PISP_FORMAT_PLANAR | PISP_FORMAT_BITS_8)
#define FORMAT_UYVY (PISP_FORMAT_THREE_CHANNELS | PISP_FORMAT_422 | PISP_FORMAT_ORDER)

#define ROUND_TO_8_BITS (128 << PISP_MATRIX_FRACTION) /* half an 8-bit step in 16-bit samples, as a matrix offset */
#define AVERAGE_FACTOR_MAX 5u /* the largest reduction for which the six-tap filter covers every input pixel */
#define TILE_WIDTH_UNIT 16u   /* the version register gives the widest tile in units of this many pixels */

/* The size of the picture at each scaling step, in one direction, in pixels */
struct scaling
{
	u32 input;      /* the part of the input to convert */
	u32 downscaled; /* after the downscaler; equal to input if it is not used */
	u32 output;     /* the picture written */
};

/*
 * A job while it is being built.
 *
 * The C0's block cannot write four bytes per pixel.  libpisp's workaround is
 * to write 4:2:2 (U Y V Y) at twice the width: each pair of 4:2:2 pixels has
 * four bytes, and they are stored where one 32-bit pixel belongs.  The fourth byte
 * then holds a copy of another channel.  The output is one pixel narrower
 * than twice the width, as in libpisp.
 */
struct job_build
{
	const struct pisp_request *request;
	struct pisp_job *job;
	const struct out_layout *layout;
	BOOL rgbx_as_422;    /* use the workaround described above */
	BOOL downscale;      /* use the downscaler */
	BOOL resample;       /* use the resampler */
	struct scaling x, y; /* with rgbx_as_422, x.output counts 4:2:2 pixels */
	u32 enables;         /* PISP_RGB_*: the stages to enable */
	struct job_tiling tiling;
	struct job_surfaces surfaces;
};

/* ---- versions and formats -------------------------------------------------------------- */

/**
 * version_minor() - Return the minor version of a block.
 * @version: the block's version register
 *
 * Return: 0 for a BCM2712 C0, 1 for a D0.
 */
static u32 version_minor(u32 version)
{
	return version & PISP_VERSION_MINOR_MASK;
}

/**
 * pisp_version_known() - Check whether the job builder supports a version of the block.
 * @version: the block's version register
 *
 * If the register reads 0 there is no block: a real one always states the width
 * of its widest tile.
 *
 * Return: TRUE for the two versions in the BCM2712, major 0 with minor 0 or 1.
 */
BOOL pisp_version_known(u32 version)
{
	return (version & PISP_VERSION_MAJOR_MASK) == 0 && version_minor(version) <= 1 && (version & PISP_VERSION_TILE_WIDTH_MASK) != 0;
}

/**
 * pisp_formats_read() - Return the picture formats that a job can read.
 *
 * Return: VCF_MASK() of each format.
 */
ULONG pisp_formats_read(void)
{
	return VCF_MASK(VCF_NV12_COL128) | VCF_MASK(VCF_NV12_10_COL128) | VCF_MASK(VCF_I420);
}

/**
 * pisp_formats_written() - Return the picture formats that a version of the block can write.
 * @version: the block's version register
 *
 * Minor version 0 cannot write 32-bit pixels directly.  The workaround (struct
 * job_build) does not set the fourth byte to 255, so the formats with an alpha
 * byte are not available there.
 *
 * Return: VCF_MASK() of each format, 0 for an unknown version.
 */
ULONG pisp_formats_written(u32 version)
{
	ULONG formats = 0;
	if (!pisp_version_known(version))
		return 0;
	for (u32 i = 0; i < ARRAY_SIZE(layouts); i++)
		if (!layouts[i].alpha || version_minor(version) >= 1)
			formats |= VCF_MASK(layouts[i].format);
	return formats;
}

/**
 * layout_of() - Look up an output format.
 * @format: VCF_*
 *
 * Return: its layout, or NULL for a format that no version of the block writes.
 */
static const struct out_layout *layout_of(ULONG format)
{
	for (u32 i = 0; i < ARRAY_SIZE(layouts); i++)
		if (layouts[i].format == format)
			return &layouts[i];
	return NULL;
}

/**
 * pisp_output_bytes() - Return the bytes per pixel of an output format.
 * @format: VCF_*
 *
 * Return: 3 or 4; 0 for a format that no version of the block writes.
 */
u32 pisp_output_bytes(ULONG format)
{
	const struct out_layout *layout = layout_of(format);
	return layout != NULL ? layout->bytes : 0;
}

/**
 * downscaler_branch() - Find an output branch that has a downscaler.
 * @version: the block's version register
 * @branch:  receives the first such branch
 *
 * Return: TRUE if there is one.
 */
static BOOL downscaler_branch(u32 version, u32 *branch)
{
	u32 downscalers = mask_extract(version, PISP_VERSION_DOWNSCALERS_MASK);
	for (u32 i = 0; i < PISP_TILE_BRANCHES; i++)
	{
		if (downscalers & BIT(i))
		{
			*branch = i;
			return TRUE;
		}
	}
	return FALSE;
}

/* ---- adding registers to a job ------------------------------------------------------------ */

/**
 * reg_add() - Add a register to the job.
 * @job:    the job
 * @offset: the register's offset
 * @value:  the value to write
 */
static void reg_add(struct pisp_job *job, u32 offset, u32 value)
{
	if (job->reg_count < PISP_JOB_REGS_MAX)
		job->regs[job->reg_count++] = (struct pisp_reg){(u16)offset, value};
}

/**
 * pack_halves() - Pack two 16-bit values into one register value.
 * @low:  the value for bits 15:0
 * @high: the value for bits 31:16
 *
 * Negative values are stored as 16-bit two's complement, as libpisp does.
 *
 * Return: the register value.
 */
static u32 pack_halves(s32 low, s32 high)
{
	return ((u32)low & 0xFFFFu) | (((u32)high & 0xFFFFu) << 16);
}

/**
 * matrix_add() - Add the registers of a matrix stage to the job.
 * @job:    the job
 * @offset: the offset of the stage's first register
 * @matrix: the values
 */
static void matrix_add(struct pisp_job *job, u32 offset, const struct pisp_matrix *matrix)
{
	for (u32 i = 0; i < PISP_MATRIX_COEFFS; i += 2)
		reg_add(job, offset + 2 * i, pack_halves(matrix->coeffs[i], i + 1 < PISP_MATRIX_COEFFS ? matrix->coeffs[i + 1] : 0));
	for (u32 i = 0; i < PISP_MATRIX_OFFSETS; i++)
		reg_add(job, offset + PISP_MATRIX_TO_OFFSETS + 4 * i, (u32)matrix->offsets[i]);
}

/* ---- the colours --------------------------------------------------------------------------- */

/**
 * offset_fits() - Check whether a matrix offset fits the block's registers.
 * @version: the block's version register
 * @offset:  the offset
 *
 * Return: FALSE if the version is minor 0 and the offset needs more than the 27
 * bits it uses.
 */
static BOOL offset_fits(u32 version, s32 offset)
{
	s32 limit = (s32)1 << (PISP_OFFSET_BITS_MINOR0 - 1);
	return version_minor(version) >= 1 || (offset >= -limit && offset < limit);
}

/**
 * colours_add() - Add the matrix stages that convert the input's colours to RGB.
 * @build: the job, its output branch chosen
 *
 * The first matrix (CCM) converts YCbCr to RGB.  Its rows are in the order in
 * which the output format stores the channels.
 *
 * The branch's matrix (CSC) is needed in two cases only:
 *
 * - Minor version 0 cannot hold the offset of limited-range blue.  The CCM then
 *   uses half of all values of that row, and the CSC doubles the channel again.
 *   Nothing is lost, as the halved channel stays below full scale and negative
 *   results would be clipped by the output anyway.
 * - With rgbx_as_422, the 4:2:2 output stores the first channel second, so the
 *   CSC swaps the first two channels.  It also rounds to 8 bits, as libpisp's
 *   convert example does.
 */
static void colours_add(struct job_build *build)
{
	const struct pisp_request *request = build->request;
	const struct pisp_matrix *rgb = pisp_matrix_for(request->colour);
	const u32 branch = build->job->branch;
	struct pisp_matrix ccm, csc;
	BOOL any_halved = FALSE;
	memset(&csc, 0, sizeof(csc));
	for (u32 row = 0; row < 3; row++)
	{
		const u32 channel = build->layout->channels[row];
		const s16 *coeffs = &rgb->coeffs[3 * channel];
		const BOOL halved = !offset_fits(request->version, rgb->offsets[channel]);
		const u32 csc_row = build->rgbx_as_422 && row < 2 ? 1 - row : row;
		for (u32 column = 0; column < 3; column++)
			ccm.coeffs[3 * row + column] = (s16)(halved ? (coeffs[column] + 1) >> 1 : coeffs[column]);
		ccm.offsets[row] = halved ? rgb->offsets[channel] >> 1 : rgb->offsets[channel];
		csc.coeffs[3 * csc_row + row] = (s16)(halved ? 2 * PISP_MATRIX_ONE : PISP_MATRIX_ONE);
		csc.offsets[row] = build->rgbx_as_422 ? ROUND_TO_8_BITS : 0;
		any_halved = any_halved || halved;
	}
	build->enables |= PISP_RGB_CCM;
	matrix_add(build->job, PISP_REG_CCM_MATRIX, &ccm);
	if (build->rgbx_as_422 || any_halved)
	{
		build->enables |= PISP_RGB_CSC(branch);
		matrix_add(build->job, PISP_REG_CSC_MATRIX(branch), &csc);
	}
}

/* ---- the scaling ---------------------------------------------------------------------------- */

/**
 * downscaled_size_set() - Choose the size of the downscaled picture in one direction.
 * @scaling: the direction, its input and output sizes set
 *
 * The resampler can reduce to half the size with good quality.  The downscaler
 * does the rest, with a factor between PISP_DOWNSCALE_MIN and PISP_DOWNSCALE_MAX.
 */
static void downscaled_size_set(struct scaling *scaling)
{
	scaling->downscaled = scaling->input;
	if (scaling->output * 2 < scaling->input)
		scaling->downscaled =
		    clamp_val(scaling->output * 2, DIV_CEIL(scaling->input, PISP_DOWNSCALE_MAX), scaling->input / PISP_DOWNSCALE_MIN);
}

/**
 * average_filter_make() - Make a resampler filter that averages all input pixels an output pixel covers.
 * @coeffs:      receives PISP_RESAMPLE_COEFFS coefficients
 * @numerator:   the reduction's numerator: the resampler's input size minus one
 * @denominator: its denominator: the output size minus one
 *
 * An output pixel covers numerator / denominator input pixels.  Each coefficient
 * is the share of one input pixel in that range: a part of the first pixel, then
 * whole pixels, then a part of the last one.  libpisp uses floating point, which
 * sometimes rounds an exact result down by one; the integers here are exact.
 */
static void average_filter_make(s16 *coeffs, u32 numerator, u32 denominator)
{
	if (numerator >= AVERAGE_FACTOR_MAX * denominator)
	{
		numerator = AVERAGE_FACTOR_MAX;
		denominator = 1;
	}
	const u32 taps = DIV_CEIL(numerator, denominator);
	const u32 phase_weight = PISP_MATRIX_ONE / PISP_RESAMPLE_PHASES;
	const u32 pixel = PISP_RESAMPLE_PHASES * denominator; /* one whole input pixel, in the units of remaining */
	memset(coeffs, 0, PISP_RESAMPLE_COEFFS * sizeof(*coeffs));
	for (u32 phase = 0; phase < PISP_RESAMPLE_PHASES; phase++)
	{
		s16 *row = coeffs + phase * PISP_RESAMPLE_TAPS;
		u32 remaining = PISP_RESAMPLE_PHASES * numerator - (PISP_RESAMPLE_PHASES - phase) * denominator;
		row[0] = (s16)((PISP_MATRIX_ONE - phase_weight * phase) * denominator / numerator);
		for (u32 tap = 1; tap <= taps; tap++)
		{
			u32 covered = umin(remaining, pixel);
			row[tap] = (s16)(covered * phase_weight / numerator);
			remaining -= covered;
		}
	}
}

/**
 * filter_make() - Choose or make the resampler's filter for a job.
 * @build:  the job, its scaling chosen
 * @coeffs: receives the filter
 *
 * A picture that is reduced by more than 2.1, and by about the same factor in
 * both directions, gets an averaging filter.  Otherwise the horizontal factor
 * selects one of the filters in job_tables.c.
 */
static void filter_make(const struct job_build *build, s16 *coeffs)
{
	/* the factors in both directions, as fractions: x_in / x_out and y_in / y_out */
	const u32 x_in = build->x.downscaled - 1, x_out = build->x.output - 1;
	const u32 y_in = build->y.downscaled - 1, y_out = build->y.output - 1;
	const BOOL reduced = 10 * x_in > 21 * x_out;
	const BOOL similar = 10 * x_in * y_out < 11 * y_in * x_out && 10 * y_in * x_out < 11 * x_in * y_out;
	if (reduced && similar)
	{
		average_filter_make(coeffs, x_in, x_out);
		return;
	}
	enum pisp_filter filter = PISP_FILTER_MITCHELL;
	if (2 * x_in <= x_out)
		filter = PISP_FILTER_LANCZOS3;
	else if (x_in <= 2 * x_out)
		filter = PISP_FILTER_LANCZOS2;
	memcpy(coeffs, pisp_filter_coeffs(filter), PISP_RESAMPLE_COEFFS * sizeof(*coeffs));
}

/**
 * scale_ratio() - Return the ratio of two sizes in the scalers' format.
 * @numerator:   one size
 * @denominator: the other
 *
 * Return: the ratio with PISP_SCALE_SHIFT fraction bits, rounded down.
 */
static u32 scale_ratio(u32 numerator, u32 denominator)
{
	return (numerator << PISP_SCALE_SHIFT) / denominator;
}

/**
 * resample_factor_valid() - Check that the resampler supports a factor.
 * @factor: input over output, with PISP_SCALE_SHIFT fraction bits
 *
 * Return: TRUE if it does.
 */
static BOOL resample_factor_valid(u32 factor)
{
	return factor >= PISP_RESAMPLE_MIN && factor < PISP_RESAMPLE_END;
}

/**
 * downscaler_add() - Add the downscaler's registers to the job.
 * @build: the job, its scaling chosen
 */
static void downscaler_add(struct job_build *build)
{
	struct pisp_job *job = build->job;
	const u32 reg = PISP_REG_DOWNSCALE_SCALE(job->branch);
	const u32 x_factor = scale_ratio(build->x.input, build->x.downscaled);
	const u32 y_factor = scale_ratio(build->y.input, build->y.downscaled);
	build->enables |= PISP_RGB_DOWNSCALE(job->branch);
	reg_add(job, reg, x_factor | (y_factor << PISP_SCALE_VERTICAL_SHIFT));
	reg_add(job, reg + PISP_DOWNSCALE_TO_RECIP, scale_ratio(build->x.downscaled, build->x.input) |
	                                                (scale_ratio(build->y.downscaled, build->y.input) << PISP_SCALE_VERTICAL_SHIFT));
	build->tiling.x.downscale_factor = (s32)x_factor;
	build->tiling.y.downscale_factor = (s32)y_factor;
}

/**
 * resampler_add() - Add the resampler's registers to the job.
 * @build: the job, its scaling chosen
 *
 * Return: 0, or VCERR_UNSUPPORTED for a factor the resampler does not support.
 */
static LONG resampler_add(struct job_build *build)
{
	struct pisp_job *job = build->job;
	const u32 reg = PISP_REG_RESAMPLE_SCALE(job->branch);
	const u32 x_factor = scale_ratio(build->x.downscaled - 1, build->x.output - 1);
	const u32 y_factor = scale_ratio(build->y.downscaled - 1, build->y.output - 1);
	s16 coeffs[PISP_RESAMPLE_COEFFS];
	if (!resample_factor_valid(x_factor) || !resample_factor_valid(y_factor))
		return VCERR_UNSUPPORTED;
	build->enables |= PISP_RGB_RESAMPLE(job->branch);
	reg_add(job, reg, x_factor | (y_factor << PISP_SCALE_VERTICAL_SHIFT));
	filter_make(build, coeffs);
	for (u32 i = 0; i < PISP_RESAMPLE_COEFFS; i += 2)
		reg_add(job, reg + PISP_RESAMPLE_TO_COEFFS + 2 * i, pack_halves(coeffs[i], coeffs[i + 1]));
	build->tiling.x.resample_factor = (s32)x_factor;
	build->tiling.y.resample_factor = (s32)y_factor;
	return 0;
}

/**
 * scaling_choose() - Choose the scalers to use and the output branch.
 * @build: the job, its request checked
 *
 * The downscaler is used if the request allows it and at least one direction is
 * reduced to less than half.  Not every branch has a downscaler, so this also
 * decides the branch.  The resampler is used unless the picture already has the
 * size of the output.
 */
static void scaling_choose(struct job_build *build)
{
	const struct pisp_request *request = build->request;
	u32 branch;
	build->x.input = (u32)request->source.Width;
	build->y.input = (u32)request->source.Height;
	build->x.output = build->rgbx_as_422 ? request->out_width * 2 - 1 : request->out_width;
	build->y.output = request->out_height;
	build->x.downscaled = build->x.input;
	build->y.downscaled = build->y.input;
	if (request->downscaler && downscaler_branch(request->version, &branch) &&
	    (build->x.output * 2 < build->x.input || build->y.output * 2 < build->y.input))
	{
		build->downscale = TRUE;
		build->job->branch = branch;
		downscaled_size_set(&build->x);
		downscaled_size_set(&build->y);
	}
	build->resample = build->x.downscaled != build->x.output || build->y.downscaled != build->y.output;
}

/* ---- the input and the output ---------------------------------------------------------------- */

/**
 * input_format_reg() - Return the input format register's value for a format.
 * @format: VCF_*
 *
 * Return: the value, 0 for a format that a job cannot read.
 */
static u32 input_format_reg(ULONG format)
{
	switch (format)
	{
	case VCF_NV12_COL128:
		return FORMAT_COLUMNS_8;
	case VCF_NV12_10_COL128:
		return FORMAT_COLUMNS_10;
	case VCF_I420:
		return FORMAT_I420;
	default:
		return 0;
	}
}

/**
 * input_align_pixels() - Return the alignment of a tile's start in the input, in pixels.
 * @format: the value of the input's format register
 *
 * A tile must start on a multiple of PISP_INPUT_ALIGN bytes in every plane, and
 * on an even pixel.  At 8 bits that is 4 pixels.  At 10 bits it is 6, as 4 bytes
 * hold three samples.  With separate chroma planes it is 8, because those have
 * half the width.
 *
 * Return: the alignment.
 */
static s32 input_align_pixels(u32 format)
{
	if ((format & PISP_FORMAT_BITS_MASK) == PISP_FORMAT_BITS_10)
		return 6;
	return (format & PISP_FORMAT_PLANARITY_MASK) == PISP_FORMAT_PLANAR ? 8 : 4;
}

/**
 * output_format_reg() - Return the output format register's value for a job.
 * @build: the job
 *
 * Return: the value.
 */
static u32 output_format_reg(const struct job_build *build)
{
	if (build->rgbx_as_422)
		return FORMAT_UYVY;
	if (build->layout->bytes == 3)
		return PISP_FORMAT_THREE_CHANNELS;
	return PISP_FORMAT_THREE_CHANNELS | PISP_FORMAT_32BPP | (build->layout->alpha ? PISP_FORMAT_PAD_FF : 0);
}

/**
 * output_align_pixels() - Convert an alignment in the output from bytes to pixels.
 * @build: the job
 * @bytes: the alignment in bytes, a multiple of 16
 *
 * For 24-bit pixels the result is the number of bytes, as in libpisp.  That is
 * more than necessary, but always a whole number of pixels.
 *
 * Return: the alignment in pixels.
 */
static s32 output_align_pixels(const struct job_build *build, u32 bytes)
{
	if (build->rgbx_as_422)
		return (s32)(bytes / 2);
	return (s32)(build->layout->bytes == 4 ? bytes / 4 : bytes);
}

/**
 * input_is_valid() - Check the size, position and strides of a request's input.
 * @request: the request, its input format supported
 *
 * Return: TRUE if the block can read it.
 */
static BOOL input_is_valid(const struct pisp_request *request)
{
	const struct VCRect *source = &request->source;
	const u32 align = input_format_reg(request->in_format) & PISP_FORMAT_COLUMNS ? PISP_COLUMN_ALIGN : PISP_PLANAR_ALIGN;
	const BOOL even = ((source->X | source->Y | source->Width | source->Height) & 1) == 0;
	return even && source->X >= 0 && source->Y >= 0 && source->Width >= (LONG)PISP_TILE_MIN && source->Height >= (LONG)PISP_TILE_MIN &&
	       request->in_stride != 0 && request->in_stride % align == 0 && request->in_stride2 % align == 0;
}

/**
 * output_is_valid() - Check the size and stride of a request's output.
 * @request: the request
 * @layout:  the output format's layout
 *
 * Return: TRUE if the block can write it.
 */
static BOOL output_is_valid(const struct pisp_request *request, const struct out_layout *layout)
{
	return request->out_width >= PISP_TILE_MIN && request->out_height >= PISP_TILE_MIN &&
	       request->out_stride >= request->out_width * layout->bytes && request->out_stride % PISP_OUTPUT_STRIDE_ALIGN == 0;
}

/**
 * request_check() - Check whether a job can be built for a request.
 * @request: the request
 * @layout:  the output format's layout, NULL for an unsupported format
 *
 * Return: 0; VCERR_UNSUPPORTED for a format or version; VCERR_BADPARAM for an
 * invalid size or stride.
 */
static LONG request_check(const struct pisp_request *request, const struct out_layout *layout)
{
	if (layout == NULL || input_format_reg(request->in_format) == 0 || (pisp_formats_written(request->version) & VCF_MASK(request->out_format)) == 0)
		return VCERR_UNSUPPORTED;
	return input_is_valid(request) && output_is_valid(request, layout) ? 0 : VCERR_BADPARAM;
}

/**
 * surfaces_set() - Fill in the job's picture formats and strides.
 * @build: the job, its output branch chosen
 */
static void surfaces_set(struct job_build *build)
{
	const struct pisp_request *request = build->request;
	build->surfaces = (struct job_surfaces){
	    .branch = build->job->branch,
	    .in_format = input_format_reg(request->in_format),
	    .in_stride = request->in_stride,
	    .in_stride2 = request->in_stride2,
	    .out_format = output_format_reg(build),
	    .out_stride = request->out_stride,
	};
}

/**
 * tiling_set() - Fill in what the tiling needs, except the scaling factors.
 * @build: the job, its scaling chosen and its surfaces set
 *
 * Input rows are used in pairs, because 4:2:0 chroma has one row for two rows
 * of luma.
 */
static void tiling_set(struct job_build *build)
{
	const struct pisp_request *request = build->request;
	const struct VCRect *source = &request->source;
	const u32 tile_width = (mask_extract(request->version, PISP_VERSION_TILE_WIDTH_MASK) + 1) * TILE_WIDTH_UNIT;
	build->tiling.x = (struct tile_axis){
	    .input_size = source->X + source->Width,
	    .input_align = input_align_pixels(build->surfaces.in_format),
	    .crop_offset = source->X,
	    .crop_length = source->Width,
	    .downscale = build->downscale,
	    .downscale_size = (s32)build->x.downscaled,
	    .resample = build->resample,
	    .output_size = (s32)build->x.output,
	    .align_best = output_align_pixels(build, PISP_OUTPUT_ALIGN_BEST),
	    .align_min = output_align_pixels(build, PISP_OUTPUT_ALIGN_MIN),
	    .tile_max = (s32)tile_width,
	};
	build->tiling.y = (struct tile_axis){
	    .input_size = source->Y + source->Height,
	    .input_align = 2,
	    .crop_offset = source->Y,
	    .crop_length = source->Height,
	    .downscale = build->downscale,
	    .downscale_size = (s32)build->y.downscaled,
	    .resample = build->resample,
	    .output_size = (s32)build->y.output,
	    .align_best = 1,
	    .align_min = 1,
	    .tile_max = (s32)PISP_TILE_ROWS_MAX,
	};
}

/**
 * input_add() - Add the input's registers to the job, except the addresses.
 * @build: the job, its surfaces and tiling set
 */
static void input_add(struct job_build *build)
{
	struct pisp_job *job = build->job;
	reg_add(job, PISP_REG_INPUT_SIZE, pack_halves(build->tiling.x.input_size, build->tiling.y.input_size));
	reg_add(job, PISP_REG_INPUT_FORMAT, build->surfaces.in_format);
	reg_add(job, PISP_REG_INPUT_STRIDE, build->surfaces.in_stride);
	reg_add(job, PISP_REG_INPUT_STRIDE2, build->surfaces.in_stride2);
}

/**
 * output_add() - Add the output's registers to the job, except the addresses.
 * @build: the job, its surfaces and scaling set
 */
static void output_add(struct job_build *build)
{
	struct pisp_job *job = build->job;
	const u32 output = PISP_REG_OUTPUT(job->branch);
	build->enables |= PISP_RGB_OUTPUT(job->branch);
	reg_add(job, output + PISP_OUTPUT_SIZE, pack_halves((s32)build->x.output, (s32)build->y.output));
	reg_add(job, output + PISP_OUTPUT_FORMAT, build->surfaces.out_format);
	reg_add(job, output + PISP_OUTPUT_STRIDE, build->surfaces.out_stride);
	reg_add(job, output + PISP_OUTPUT_STRIDE2, 0);
	reg_add(job, output + PISP_OUTPUT_TRANSFORM, 0);
	reg_add(job, output + PISP_OUTPUT_CLIP, PISP_CLIP_NONE);
	reg_add(job, output + PISP_OUTPUT_CLIP2, PISP_CLIP_NONE);
}

/**
 * tiles_make() - Divide the picture into tiles and write their records.
 * @build: the job, its surfaces and tiling complete
 * @tiles: receives the records
 *
 * Return: 0, or VCERR_UNSUPPORTED if the picture cannot be divided into at
 * most PISP_TILES_MAX tiles that the block can process.
 */
static LONG tiles_make(struct job_build *build, struct pisp_tile *tiles)
{
	struct pisp_job *job = build->job;
	const u32 columns = pisp_axis_tile(&build->tiling.x, job->parts[0], PISP_TILES_MAX);
	const u32 rows = columns != 0 ? pisp_axis_tile(&build->tiling.y, job->parts[1], PISP_TILES_MAX / columns) : 0;
	if (rows == 0 || !pisp_records_write(&build->tiling, &build->surfaces, job->parts[0], columns, job->parts[1], rows, tiles))
		return VCERR_UNSUPPORTED;
	job->tile_count = columns * rows;
	return 0;
}

/**
 * pisp_job_build() - Build the job for a conversion.
 * @request: the conversion
 * @job:     receives the registers, the number of tiles and the output branch
 * @tiles:   receives the tile records; must have room for PISP_TILES_MAX
 *
 * The job contains all registers except the addresses and the control
 * register.  For each picture the caller writes the address of the tiles
 * (PISP_REG_TILE_ADDR_LO), those of the input's planes (PISP_REG_INPUT_ADDR)
 * and those of the output (PISP_REG_OUTPUT_ADDR() of the job's branch).
 *
 * Return: 0; VCERR_UNSUPPORTED for a format, a version or a scaling factor
 * that the block does not support; VCERR_BADPARAM for an invalid size or stride.
 */
LONG pisp_job_build(const struct pisp_request *request, struct pisp_job *job, struct pisp_tile *tiles)
{
	struct job_build build = {.request = request, .job = job, .layout = layout_of(request->out_format)};
	LONG error = request_check(request, build.layout);
	if (error != 0)
		return error;
	job->branch = 0;
	job->reg_count = 0;
	job->tile_count = 0;
	build.enables = PISP_RGB_INPUT;
	build.rgbx_as_422 = build.layout->bytes == 4 && version_minor(request->version) == 0;
	scaling_choose(&build);
	surfaces_set(&build);
	tiling_set(&build);

	input_add(&build);
	colours_add(&build);
	if (build.downscale)
		downscaler_add(&build);
	if (build.resample)
		error = resampler_add(&build);
	if (error != 0)
		return error;
	output_add(&build);
	reg_add(job, PISP_REG_BAYER_ENABLE, 0);
	reg_add(job, PISP_REG_RGB_ENABLE, build.enables);
	return tiles_make(&build, tiles);
}
