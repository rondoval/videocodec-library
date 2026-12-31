/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * backend_info.h - what every backend's VCB_GetInfo() does the same way:
 * the caller's structure checked and filled as far as its Size reaches, and
 * the counters listed (libraries/videocodec_backend.h, struct VCInfo).
 *
 *     struct VCInfo all;
 *     if (!backend_info_begin(&all, info, LIBRARY_NAME))
 *         return VCERR_BADPARAM;
 *     all.Codecs = ...;                        // the backend's own facts
 *     backend_info_counter(&all, "jobs", n);   // and counters
 *     backend_info_end(info, &all);
 */
#ifndef BACKEND_INFO_H
#define BACKEND_INFO_H

#include <exec/types.h>
#include <libraries/videocodec_backend.h>

BOOL backend_info_begin(struct VCInfo *all, const struct VCInfo *caller, const char *backend);
void backend_info_counter(struct VCInfo *all, const char *name, ULONG value);
void backend_info_end(struct VCInfo *caller, const struct VCInfo *all);

#endif /* BACKEND_INFO_H */
