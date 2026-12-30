/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * picture_place.h - where a picture goes in an output frame, and how a
 * session's output tags change: the rules every backend's converter keeps
 * (libraries/videocodec.h, VCA_DestRect and VCA_KeepAspect;
 * libraries/videocodec_backend.h, VCSPF_OutputGeometry).  Built into the
 * backends that convert and into videocodec.library, which merges a change
 * for the converter it reopens.
 */
#ifndef PICTURE_PLACE_H
#define PICTURE_PLACE_H

#include <exec/types.h>
#include <libraries/videocodec_backend.h>
#include <types.h>

struct VCRect rect_whole(u32 width, u32 height);
BOOL rect_inside(const struct VCRect *rect, u32 width, u32 height);
BOOL rect_equal(const struct VCRect *first, const struct VCRect *second);
LONG picture_place(const struct VCSessionParams *params, u32 source_w, u32 source_h, u32 width, u32 height, u32 row_pixels,
                   struct VCRect *dest);
void picture_output_merge(struct VCSessionParams *params, const struct VCSessionParams *changes);
BOOL picture_output_same(const struct VCSessionParams *first, const struct VCSessionParams *second);

#endif /* PICTURE_PLACE_H */
