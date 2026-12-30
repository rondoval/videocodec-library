/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * Copyright (C) 2021 - 2023, Raspberry Pi Ltd
 *
 * job_tables.c - the constant tables of the job builder: the matrices that
 * convert YCbCr samples to RGB, and the resampler's filters.
 *
 * The values are copied from libpisp
 * (src/libpisp/backend/backend_default_config.json: "ycbcr_inverse" of each
 * "colour_encoding", and "resample"), so the results match those of
 * Raspberry Pi's own software.
 */
#include <exec/types.h>

#include <job_internal.h>

/*
 * The YCbCr to RGB matrices, indexed by VCCS_*.  The three rows produce R, G
 * and B.  The block extends all samples to 16 bits, so 8-bit and 10-bit
 * pictures use the same values.
 */
static const struct pisp_matrix matrices[] = {
    [VCCS_BT601] = {{1192, 0, 1634, 1192, -401, -832, 1192, 2066, 0}, {-58437489, 35540222, -72570875}},
    [VCCS_BT709] = {{1192, 0, 1836, 1192, -218, -546, 1192, 2163, 0}, {-65031074, 20151458, -75768630}},
    [VCCS_JPEG] = {{1024, 0, 1436, 1024, -352, -731, 1024, 1815, 0}, {-47043259, 35509710, -59458469}},
    [VCCS_BT709_Full] = {{1024, 0, 1613, 1024, -192, -479, 1024, 1900, 0}, {-52835271, 21991737, -62267477}},
    [VCCS_BT2020] = {{1192, 0, 1719, 1192, -192, -666, 1192, 2193, 0}, {-61210735, 23226461, -76749732}},
    [VCCS_BT2020_Full] = {{1024, 0, 1510, 1024, -168, -585, 1024, 1927, 0}, {-49479366, 24692917, -63129308}},
};

/**
 * pisp_matrix_for() - Return the matrix that converts a colour space to RGB.
 * @colour: VCCS_*
 *
 * Return: the matrix.  A colour space without one (VCCS_Unknown) gets
 * full-range BT.601, as in videocore.codec.
 */
const struct pisp_matrix *pisp_matrix_for(ULONG colour)
{
	if (colour >= ARRAY_SIZE(matrices) || matrices[colour].coeffs[0] == 0)
		colour = VCCS_JPEG;
	return &matrices[colour];
}

/* Per filter: 16 phases of six coefficients, one for each input pixel used.  The six add up to PISP_MATRIX_ONE. */
static const s16 filters[PISP_FILTER_COUNT][PISP_RESAMPLE_COEFFS] = {
    [PISP_FILTER_LANCZOS3] = {
        0,  0,    1024, 0,   0,    0,  12, -48,  1018, 57,  -15,  0,  21, -87,  995, 124, -31,  2,  27, -116, 962, 197,  -50,  4,
        31, -136, 913,  278, -70,  8,  32, -148, 855,  363, -90,  12, 31, -152, 788, 450, -109, 16, 29, -148, 708, 539,  -125, 21,
        25, -139, 626,  626, -139, 25, 21, -125, 539,  708, -148, 29, 16, -109, 450, 788, -152, 31, 12, -90,  363, 855,  -148, 32,
        8,  -70,  278,  913, -136, 31, 4,  -50,  197,  962, -116, 27, 2,  -31,  124, 995, -87,  21, 0,  -15,  57,  1018, -48,  12,
    },
    [PISP_FILTER_LANCZOS2] = {
        0, 0,   1024, 0,   0,   0, 0, -36, 1015, 46,  -1,  0, 0, -61, 988, 101, -4,  0, 0, -78, 946, 166,  -10, 0,
        0, -86, 889,  239, -18, 0, 0, -87, 821,  318, -28, 0, 0, -83, 746, 401, -40, 0, 0, -75, 663, 488,  -52, 0,
        0, -64, 576,  576, -64, 0, 0, -52, 488,  663, -75, 0, 0, -40, 401, 746, -83, 0, 0, -28, 318, 821,  -87, 0,
        0, -18, 239,  889, -86, 0, 0, -10, 166,  946, -78, 0, 0, -4,  101, 988, -61, 0, 0, -1,  46,  1015, -36, 0,
    },
    [PISP_FILTER_MITCHELL] = {
        0, 57,  910, 57,  0,   0, 0, 28,  902, 95,  -1,  0, 0, 5,   881, 143, -5,  0, 0, -12, 846, 199, -9,  0,
        0, -24, 801, 262, -15, 0, 0, -32, 747, 330, -21, 0, 0, -36, 685, 402, -27, 0, 0, -37, 618, 475, -32, 0,
        0, -36, 548, 548, -36, 0, 0, -32, 475, 618, -37, 0, 0, -27, 402, 685, -36, 0, 0, -21, 330, 747, -32, 0,
        0, -15, 262, 801, -24, 0, 0, -9,  199, 846, -12, 0, 0, -5,  143, 881, 5,   0, 0, -1,  95,  902, 28,  0,
    },
};

/**
 * pisp_filter_coeffs() - Return the coefficients of one of the resampler's filters.
 * @filter: the filter
 *
 * Return: PISP_RESAMPLE_COEFFS coefficients, phase by phase.
 */
const s16 *pisp_filter_coeffs(enum pisp_filter filter)
{
	return filters[filter];
}
