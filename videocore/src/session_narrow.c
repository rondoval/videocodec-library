/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * session_narrow.c - a converter session whose input is the HEVC decoder's
 * 10-bit columns (VCF_NV12_10_COL128).
 *
 * The ISP reads 8 bits only.  So each of the session's input frames has two
 * memories: the 10-bit picture, which is what the client sees (its own
 * memory when imported), and an 8-bit column picture of the backend's in the
 * DMA pool, which is what the ISP reads.  At the send the 68k narrows the
 * one into the other: the top eight bits of every sample.  Everything else
 * about the frame is an input frame's.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <debug.h>
#include <dma_mem.h>

#include "videocore_private.h"
#include "session_internal.h"
#include "narrow.h"

/**
 * narrow_resolve() - Make a converter that was asked to read 10-bit columns read 8-bit ones of the backend's.
 * @session: a converter session at its open, its parameters the client's
 *
 * The client's layout is kept as the session's wide one; the parameters then
 * name the 8-bit column format with the same column bytes, which is what
 * the rest of the open resolves and gives the ISP.
 *
 * Return: 0; VCERR_UNSUPPORTED for an image call, which has no frames to
 * narrow into; VCERR_BADPARAM for no size or a column too short.
 */
LONG narrow_resolve(struct vc_session *session)
{
	struct VCSessionParams *params = &session->params;
	if (session->image_call)
		return VCERR_UNSUPPORTED;
	if (!picture_geometry(VCF_NV12_10_COL128, params->Width, params->Height, params->InputPitch, &session->wide_geometry))
		return VCERR_BADPARAM;
	session->narrows = TRUE;
	params->InputFormat = VCF_NV12_COL128;
	params->InputPitch = session->wide_geometry.pitch[0];
	return 0;
}

/**
 * narrow_own() - Give one of the backend's own input frames its 10-bit picture.
 * @session: a narrowing session
 * @object:  an input frame object the backend made: its memory is the 8-bit picture
 *
 * Return: 0, or VCERR_NOMEM.
 */
LONG narrow_own(struct vc_session *session, struct vc_object *object)
{
	struct VideoCoreBase *base = session->base;
	object->wide = dma_alloc(base->mmal.pool, DMA_ALIGN_MIN, session->wide_geometry.size);
	if (object->wide == NULL)
		return VCERR_NOMEM;
	object->wide_owned = TRUE;
	object->pub.frame.Data = object->wide;
	return 0;
}

/**
 * narrow_import() - Put the backend's 8-bit picture under an imported 10-bit frame.
 * @session: a narrowing session
 * @object:  an input frame object just made over the client's 10-bit memory
 *
 * The object keeps the client's memory as what the client sees, and gets
 * memory of the backend's as what goes to the ISP.  The client was never
 * given a frame of the backend's, so the poll hands this one out no second
 * time.
 *
 * Return: 0, or VCERR_NOMEM with the object as it was.
 */
LONG narrow_import(struct vc_session *session, struct vc_object *object)
{
	struct VideoCoreBase *base = session->base;
	u32 size = session->input_geometry.size;
	APTR narrow = dma_alloc(base->mmal.pool, DMA_ALIGN_MIN, size);
	if (narrow == NULL)
		return VCERR_NOMEM;
	object->wide = object->memory;
	object->buffer.data = narrow;
	object->buffer.room = ALIGN_UP(size, DMA_ALIGN_MIN);
	object->memory = narrow;
	object->capacity = size;
	object->owned = TRUE;
	object->handed = TRUE;
	return 0;
}

/**
 * narrow_send() - Narrow an input frame's 10-bit picture into what the ISP reads, before the send.
 * @session: a narrowing session
 * @object:  the frame's object, in the client's hands
 */
void narrow_send(struct vc_session *session, struct vc_object *object)
{
	narrow_picture(&session->wide_geometry, &session->input_geometry, object->wide, object->buffer.data);
}
