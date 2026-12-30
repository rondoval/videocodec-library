/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * narrow.h - 10-bit column pictures narrowed to 8-bit ones by the 68k, for
 * the ISP, which reads 8 bits only (docs/architecture.md 5.3).
 */
#ifndef VIDEOCORE_NARROW_H
#define VIDEOCORE_NARROW_H

#include <exec/types.h>

#include "session_internal.h"

#define NARROW_IN_COLUMNS 4  /* a group: four 10-bit columns of 96 samples ... */
#define NARROW_OUT_COLUMNS 3 /* ... into three 8-bit columns of 128 */

/**
 * narrow_groups() - Whole groups of 10-bit columns narrowed into 8-bit columns (narrow.S).
 * @in:     the 10-bit columns, @groups x 4 of them, 128 bytes wide
 * @out:    the 8-bit columns, @groups x 3 of them
 * @groups: groups of four input columns
 * @lines:  lines per column, luma and chroma rows alike: a column's bytes are @lines x 128
 *
 * The top eight bits of every sample; nothing is done for no group or no line.
 */
void narrow_groups(const void *in, void *out, ULONG groups, ULONG lines);

void narrow_picture(const struct vc_geometry *wide, const struct vc_geometry *narrow, const UBYTE *in, UBYTE *out);

#endif /* VIDEOCORE_NARROW_H */
