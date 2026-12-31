/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvs_backend.c - the entry points of the backend ABI
 * (videocodec_backend.sfd).  Each one obtains the library's lock, looks up
 * the session and calls the function that does the work.  The entry points
 * for packets, image calls and output frames report that a presenter has
 * none.
 */
#include <exec/types.h>

#include <format.h>
#include <memory.h>
#include <strutil.h>

#include <backend_info.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <hvs_private.h>

/**
 * VCB_GetInfo() - Return information about the backend.
 * @info: the caller's structure, its Size set (A0)
 * @base: the library base (A6)
 *
 * Interface names the display's size.  The counters are:
 *
 * - shown:    pictures given to the display
 * - refused:  pictures the display did not take
 *
 * Return: 0, or VCERR_BADPARAM if the structure is too short.
 */
LONG VCB_GetInfo(struct VCInfo *info asm("a0"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	struct VCInfo all;
	if (!backend_info_begin(&all, info, LIBRARY_NAME))
		return VCERR_BADPARAM;
	ObtainSemaphore(&base->lock);
	all.Codecs = codec_count(base);
	all.Sessions = base->session_count;
	if (base->VideoPlaneBase != NULL)
		_SNPrintf(all.Interface, sizeof(all.Interface), (CONST_STRPTR) "HVS %lux%lu, %lu planes", (ULONG)base->display.DisplayWidth,
		          (ULONG)base->display.DisplayHeight, (ULONG)base->display.Planes);
	backend_info_counter(&all, "shown", base->shown);
	backend_info_counter(&all, "refused", base->refused);
	ReleaseSemaphore(&base->lock);
	backend_info_end(info, &all);
	return 0;
}

/**
 * VCB_QueryCodec() - Return one row of the codec table.
 * @index: the row, starting at 0 (D0)
 * @info:  the caller's structure, its Size set (A0)
 * @base:  the library base (A6)
 *
 * Return: 0, or VCERR_BADPARAM if there is no such row or the structure is too
 * short.
 */
LONG VCB_QueryCodec(ULONG index asm("d0"), struct VCCodecInfo *info asm("a0"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	if (info == NULL || !VC_HAS_FIELD(info->Size, struct VCCodecInfo, Kind))
		return VCERR_BADPARAM;
	ObtainSemaphore(&base->lock);
	LONG error = codec_query(base, index, info);
	ReleaseSemaphore(&base->lock);
	return error;
}

/**
 * VCB_OpenSession() - Open a presenter session.
 * @params: the parsed tags (A0)
 * @error:  receives 0 or a VCERR_* (A1); may be NULL
 * @base:   the library base (A6)
 *
 * Return: the session's handle, or NULL.
 */
APTR VCB_OpenSession(struct VCSessionParams *params asm("a0"), LONG *error asm("a1"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	LONG result = VCERR_BADPARAM;
	struct hvs_session *session = NULL;
	if (params != NULL && VC_HAS_FIELD(params->Size, struct VCSessionParams, ExtradataSize))
	{
		ObtainSemaphore(&base->lock);
		session = session_open(base, params, &result);
		ReleaseSemaphore(&base->lock);
	}
	if (error != NULL)
		*error = result;
	return session;
}

/**
 * VCB_CloseSession() - Close a session.
 * @handle: the session (A0); an invalid handle is ignored
 * @base:   the library base (A6)
 */
VOID VCB_CloseSession(APTR handle asm("a0"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ObtainSemaphore(&base->lock);
	struct hvs_session *session = session_lookup(base, handle);
	if (session != NULL)
		session_close(session);
	ReleaseSemaphore(&base->lock);
}

/**
 * VCB_ImportPacket() - Not supported: a presenter has no packets.
 * @handle:   the session (A0)
 * @side:     VCS_* (D0)
 * @data:     the buffer (A1)
 * @capacity: its size in bytes (D1)
 * @base:     the library base (A6)
 *
 * Return: NULL.
 */
struct VCPacket *VCB_ImportPacket(APTR handle asm("a0"), ULONG side asm("d0"), APTR data asm("a1"), ULONG capacity asm("d1"),
                                  struct HvsBase *base asm("a6"))
{
	(void)handle;
	(void)side;
	(void)data;
	(void)capacity;
	(void)base;
	return NULL;
}

/**
 * VCB_ImportFrame() - Import a client's buffer as a frame of the session.
 * @handle: the session (A0)
 * @side:   VCS_Input (D0)
 * @data:   the buffer (A1)
 * @base:   the library base (A6)
 *
 * Return: the frame, or NULL (session_import_frame()).
 */
struct VCFrame *VCB_ImportFrame(APTR handle asm("a0"), ULONG side asm("d0"), APTR data asm("a1"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ObtainSemaphore(&base->lock);
	struct hvs_session *session = session_lookup(base, handle);
	struct VCFrame *frame = session != NULL ? session_import_frame(session, side, data) : NULL;
	ReleaseSemaphore(&base->lock);
	return frame;
}

/**
 * VCB_SendPacket() - Not supported: a presenter has no packets.
 * @handle: the session (A0)
 * @packet: the packet (A1)
 * @base:   the library base (A6)
 *
 * Return: VCERR_UNSUPPORTED.
 */
LONG VCB_SendPacket(APTR handle asm("a0"), struct VCPacket *packet asm("a1"), struct HvsBase *base asm("a6"))
{
	(void)handle;
	(void)packet;
	(void)base;
	return VCERR_UNSUPPORTED;
}

/**
 * VCB_SendFrame() - Show a picture from the next vertical blank on.
 * @handle: the session (A0)
 * @frame:  an input frame (A1)
 * @base:   the library base (A6)
 *
 * Return: 0 or a VCERR_* (session_send_frame()); VCERR_BADPARAM for an invalid
 * session or no frame.
 */
LONG VCB_SendFrame(APTR handle asm("a0"), struct VCFrame *frame asm("a1"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ObtainSemaphore(&base->lock);
	struct hvs_session *session = session_lookup(base, handle);
	LONG error = session != NULL && frame != NULL ? session_send_frame(session, frame) : VCERR_BADPARAM;
	ReleaseSemaphore(&base->lock);
	return error;
}

/**
 * VCB_Poll() - Return the next item a session has for its client.
 * @handle: the session (A0)
 * @item:   receives the item (A1)
 * @base:   the library base (A6)
 *
 * Return: 1 with @item filled in; 0 with its Type set to VCIT_None if there is
 * nothing to return.
 */
LONG VCB_Poll(APTR handle asm("a0"), struct VCItem *item asm("a1"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	if (item == NULL)
		return 0;
	ObtainSemaphore(&base->lock);
	struct hvs_session *session = session_lookup(base, handle);
	BOOL ready = session != NULL && session_poll(session, item);
	ReleaseSemaphore(&base->lock);
	if (!ready)
		item->Type = VCIT_None;
	return ready ? 1 : 0;
}

/**
 * VCB_ReleaseFrame() - Nothing: a presenter gives out no output frames.
 * @handle: the session (A0)
 * @frame:  the frame (A1)
 * @base:   the library base (A6)
 */
VOID VCB_ReleaseFrame(APTR handle asm("a0"), struct VCFrame *frame asm("a1"), struct HvsBase *base asm("a6"))
{
	(void)handle;
	(void)frame;
	(void)base;
}

/**
 * VCB_ReleasePacket() - Not supported: a presenter has no packets.
 * @handle: the session (A0)
 * @packet: the packet (A1)
 * @base:   the library base (A6)
 */
VOID VCB_ReleasePacket(APTR handle asm("a0"), struct VCPacket *packet asm("a1"), struct HvsBase *base asm("a6"))
{
	(void)handle;
	(void)packet;
	(void)base;
}

/**
 * VCB_Flush() - Take the picture off the display.
 * @handle: the session (A0)
 * @base:   the library base (A6)
 *
 * Return: 0 or a VCERR_* (session_flush()); VCERR_BADPARAM for an invalid session.
 */
LONG VCB_Flush(APTR handle asm("a0"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ObtainSemaphore(&base->lock);
	struct hvs_session *session = session_lookup(base, handle);
	LONG error = session != NULL ? session_flush(session) : VCERR_BADPARAM;
	ReleaseSemaphore(&base->lock);
	return error;
}

/**
 * VCB_SetAttrs() - Change the signal of a session, or the place of its pictures.
 * @handle: the session (A0)
 * @params: the values the client set (A1)
 * @base:   the library base (A6)
 *
 * Return: 0 or a VCERR_* (session_set_attrs()); VCERR_BADPARAM for an invalid
 * session or if the structure is too short.
 */
LONG VCB_SetAttrs(APTR handle asm("a0"), struct VCSessionParams *params asm("a1"), struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	if (params == NULL || !VC_HAS_FIELD(params->Size, struct VCSessionParams, ExtradataSize))
		return VCERR_BADPARAM;
	ObtainSemaphore(&base->lock);
	struct hvs_session *session = session_lookup(base, handle);
	LONG error = session != NULL ? session_set_attrs(session, params) : VCERR_BADPARAM;
	ReleaseSemaphore(&base->lock);
	return error;
}

/**
 * VCB_Image() - Not supported: the codec table has no row for image calls.
 * @params: the parameters of the call (A0)
 * @base:   the library base (A6)
 *
 * Return: VCERR_UNSUPPORTED.
 */
LONG VCB_Image(struct VCImageParams *params asm("a0"), struct HvsBase *base asm("a6"))
{
	(void)params;
	(void)base;
	return VCERR_UNSUPPORTED;
}

/**
 * VCB_Idle() - Give back what the sessions used, because no program has videocodec.library open.
 * @base: the library base (A6)
 *
 * Nothing happens while a session is open.
 */
VOID VCB_Idle(struct HvsBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ObtainSemaphore(&base->lock);
	if (base->session_count == 0)
		hvs_idle(base);
	ReleaseSemaphore(&base->lock);
}

/**
 * VCB_OutputFrame() - Not supported: only a decoder lists its output frames.
 * @handle: the session (A0)
 * @index:  the frame's number (D0)
 * @base:   the library base (A6)
 *
 * Return: NULL.
 */
struct VCFrame *VCB_OutputFrame(APTR handle asm("a0"), ULONG index asm("d0"), struct HvsBase *base asm("a6"))
{
	(void)handle;
	(void)index;
	(void)base;
	return NULL;
}
