/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvs_session.c - the presenter sessions and their frames.
 *
 * A session is one plane of videoplane.resource.  A frame sent is queued on
 * the plane, which shows it from the next vertical blank on; the resource
 * names it again when the display has stopped reading it, and the next poll
 * returns it to the client.  The backend has no task: the resource signals
 * the client's task, and everything else happens in the client's calls.
 *
 * The calls wait for the vertical blank at times (VP_Configure(), VP_Hide(),
 * VP_FreePlane()), with the library's lock held: the sessions of the two
 * planes then wait for each other, a refresh at most.
 */
#include <exec/memory.h>
#include <intuition/screens.h>
#include <libraries/Picasso96.h>

#include <cache_ops.h>
#include <devtree.h>
#include <emu68_features.h>
#include <memory.h>
#include <minlist.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#include <proto/Picasso96.h>
#include <proto/videoplane.h>
#endif

#include <hvs_private.h>

#define HVS_P96_NAME "Picasso96API.library"
#define P96_VERSION 2
#define HVS_LAYER_MAX 1u /* VCA_Layer: the film's, and the one over it */

/* ---- what the sessions share ------------------------------------------------------------ */

/**
 * pool_make() - Make the pool the backend's own frames come from, once.
 * @base: the library base, its lock held
 *
 * The pool has the Pi's RAM that ends below the display's address limit.
 * The 68k fills such a frame, so the data cache is written back before the
 * display reads it, which needs Emu68's cache opcodes (cache_ops.h).
 *
 * Return: TRUE with base->pool set; FALSE on an Emu68 without the opcodes,
 * or without such memory.
 */
static BOOL pool_make(struct HvsBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (base->pool != NULL)
		return TRUE;
	if (!emu68_has_dcache_range_ops(SysBase))
	{
		Kprintf("[hvs] this Emu68 has no cache range opcodes: no frames of its own\n");
		return FALSE;
	}
	dma_mem_init(&base->ram, SysBase);
	if (base->display.AddressLimit != 0)
	{
		struct dt_dma_window window = {.start = 0, .end = base->display.AddressLimit, .offset = 0};
		if (!dma_mem_limit(&base->ram, &window, DMA_BUS_32BIT))
			return FALSE;
	}
	base->pool = dma_pool_create(&base->ram);
	return base->pool != NULL;
}

/**
 * hvs_idle() - Give back what sessions used and no session needs now (VCB_Idle()).
 * @base: the library base, its lock held, without a session
 */
void hvs_idle(struct HvsBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (base->pool != NULL)
		dma_pool_delete(base->pool);
	base->pool = NULL;
	if (base->P96Base != NULL)
		CloseLibrary(base->P96Base);
	base->P96Base = NULL;
}

/* ---- frames ----------------------------------------------------------------------------- */

/**
 * frame_of() - Check a frame the client passed.
 * @session: the session
 * @frame:   what the client passed
 *
 * Return: the session's frame, or NULL if it is none of them.
 */
static struct hvs_frame *frame_of(struct hvs_session *session, const struct VCFrame *frame)
{
	for (u32 i = 0; i < HVS_FRAMES_MAX; i++)
	{
		if (&session->frames[i].frame == frame && session->frames[i].state != HVS_FRAME_UNUSED)
			return &session->frames[i];
	}
	return NULL;
}

/**
 * frame_make() - Make a frame of a session over some memory.
 * @session: the session
 * @data:    the memory of the picture
 * @owned:   the backend allocated it
 *
 * Return: the frame, in the client's hands, or NULL if the session has
 * HVS_FRAMES_MAX frames already.
 */
static struct hvs_frame *frame_make(struct hvs_session *session, APTR data, BOOL owned)
{
	for (u32 i = 0; i < HVS_FRAMES_MAX; i++)
	{
		struct hvs_frame *f = &session->frames[i];
		if (f->state != HVS_FRAME_UNUSED)
			continue;
		memset(f, 0, sizeof(*f));
		f->frame.Size = sizeof(f->frame);
		f->frame.Data = data;
		f->frame.Format = session->format;
		frame_set_layout(&f->frame, &session->input);
		f->frame.Crop = (struct VCRect){0, 0, (LONG)session->input.width, (LONG)session->input.height};
		f->frame.Pts = VC_TIME_UNKNOWN;
		f->state = HVS_FRAME_CLIENT;
		f->owned = owned;
		return f;
	}
	return NULL;
}

/**
 * own_frames_make() - Allocate the frames the client asked the backend for (VCA_InputCount).
 * @session: the session, its frame layout set
 * @count:   how many
 *
 * Each is cleared, which for a picture with alpha is nothing to see, and
 * goes to the client with the first polls.
 *
 * Return: 0; VCERR_UNSUPPORTED without the memory pool, VCERR_BADPARAM for
 * too many, VCERR_NOMEM.
 */
static LONG own_frames_make(struct hvs_session *session, u32 count)
{
	struct HvsBase *base = session->base;
	if (count > HVS_FRAMES_MAX)
		return VCERR_BADPARAM;
	if (count != 0 && !pool_make(base))
		return VCERR_UNSUPPORTED;
	for (u32 i = 0; i < count; i++)
	{
		APTR data = dma_alloc(base->pool, HVS_OWN_ALIGN, session->input.size);
		struct hvs_frame *f = data != NULL ? frame_make(session, data, TRUE) : NULL;
		if (f == NULL)
		{
			dma_free(base->pool, data);
			return VCERR_NOMEM;
		}
		memset(data, 0, session->input.size);
		f->state = HVS_FRAME_READY;
	}
	return 0;
}

/**
 * own_frames_free() - Free the frames the backend allocated.
 * @session: the session, its plane freed: the display reads none of them
 */
static void own_frames_free(struct hvs_session *session)
{
	for (u32 i = 0; i < HVS_FRAMES_MAX; i++)
	{
		struct hvs_frame *f = &session->frames[i];
		if (f->state != HVS_FRAME_UNUSED && f->owned)
			dma_free(session->base->pool, f->frame.Data);
		f->state = HVS_FRAME_UNUSED;
	}
}

/* ---- sessions --------------------------------------------------------------------------- */

/**
 * session_lookup() - Check a client's session handle.
 * @base:   the library base
 * @handle: what the client passed
 *
 * Return: the session, or NULL if the handle is not an open session.
 */
struct hvs_session *session_lookup(struct HvsBase *base, APTR handle)
{
	for (struct MinNode *node = base->sessions.mlh_Head; node->mln_Succ != NULL; node = node->mln_Succ)
	{
		if ((APTR)node == handle)
			return (struct hvs_session *)node;
	}
	return NULL;
}

/**
 * screen_describe() - Learn what the resource and the config need of the session's screen.
 * @session: the session
 * @screen:  the client's screen (VCA_Screen)
 *
 * The resource knows a screen by the memory of its bitmap, which Picasso96
 * tells.  Picasso96API.library stays open until VCB_Idle().
 *
 * Return: 0; VCERR_UNSUPPORTED for a screen that is not Picasso96's.
 */
static LONG screen_describe(struct hvs_session *session, struct Screen *screen)
{
	struct HvsBase *base = session->base;
	struct ExecBase *SysBase = base->SysBase;
	if (base->P96Base == NULL)
		base->P96Base = OpenLibrary((CONST_STRPTR)HVS_P96_NAME, P96_VERSION);
	struct Library *P96Base = base->P96Base;
	if (P96Base == NULL)
		return VCERR_UNSUPPORTED;
	struct BitMap *bitmap = screen->RastPort.BitMap;
	if (!p96GetBitMapAttr(bitmap, P96BMA_ISP96))
		return VCERR_UNSUPPORTED;
	session->screen_memory = (APTR)p96GetBitMapAttr(bitmap, P96BMA_MEMORY);
	session->screen_width = (u32)screen->Width;
	session->screen_height = (u32)screen->Height;
	return 0;
}

/**
 * plane_take() - Take a plane of the display for a session and give it the session's config.
 * @session: the session, its config made
 * @params:  the parsed tags
 *
 * The plane signals the task that opened the session, or the one the tags
 * name.
 *
 * Return: 0; VCERR_DEVMEM when the display's planes are all in use,
 * VCERR_UNSUPPORTED when the display does not show the config.
 */
static LONG plane_take(struct hvs_session *session, const struct VCSessionParams *params)
{
	APTR VideoPlaneBase = session->base->VideoPlaneBase;
	session->plane = VP_AllocPlane((LONG)params->Layer, params->SigMask);
	if (session->plane == NULL)
		return VCERR_DEVMEM;
	if (params->SigTask != NULL)
		VP_SetSignal(session->plane, params->SigTask, params->SigMask);
	return VP_Configure(session->plane, &session->config) ? 0 : VCERR_UNSUPPORTED;
}

/**
 * session_setup() - Give a new session its frames' layout, its screen, its plane and its own frames.
 * @session: the session, cleared, its base and format set
 * @params:  the parsed tags
 *
 * Return: 0, or a VCERR_*: VCERR_BADPARAM for pictures without a size,
 * VCERR_UNSUPPORTED for a screen or a place the display cannot show pictures
 * on (a screen that is not Picasso96's, a scaled one) and for frames the 68k
 * writes (VCA_InputCached) on an Emu68 without the cache opcodes, and
 * plane_take()'s.
 */
static LONG session_setup(struct hvs_session *session, const struct VCSessionParams *params)
{
	struct ExecBase *SysBase = session->base->SysBase;
	session->cached = VC_HAS_FIELD(params->Size, struct VCSessionParams, InputCached) && params->InputCached != 0;
	if (session->cached && !emu68_has_dcache_range_ops(SysBase))
		return VCERR_UNSUPPORTED; /* nothing writes the 68k's pictures back for the display */
	if (params->Width == 0 || params->Height == 0 ||
	    !picture_geometry(params->InputFormat, params->Width, params->Height, params->InputPitch, &session->input))
		return VCERR_BADPARAM;
	LONG error = screen_describe(session, (struct Screen *)params->Screen);
	if (error == 0)
		error = place_config(session, params);
	if (error == 0)
		error = plane_take(session, params);
	return error != 0 ? error : own_frames_make(session, params->InputCount);
}

/**
 * session_open() - Open a presenter session.
 * @base:   the library base, its lock held
 * @params: the parsed tags
 * @error:  receives 0 or a VCERR_*
 *
 * Return: the session, or NULL.
 */
struct hvs_session *session_open(struct HvsBase *base, const struct VCSessionParams *params, LONG *error)
{
	struct ExecBase *SysBase = base->SysBase;
	*error = VCERR_BADPARAM;
	if (params->Kind != VCK_Presenter || params->Codec != VCC_Raw || !VC_HAS_FIELD(params->Size, struct VCSessionParams, Layer) ||
	    params->Screen == NULL || params->Layer > HVS_LAYER_MAX)
		return NULL;
	if ((hvs_formats_read(base) & VCF_MASK(params->InputFormat)) == 0 || place_format(params->InputFormat) == 0)
	{
		*error = VCERR_UNSUPPORTED;
		return NULL;
	}
	struct hvs_session *session = AllocMem(sizeof(*session), MEMF_PUBLIC | MEMF_CLEAR);
	if (session == NULL)
	{
		*error = VCERR_NOMEM;
		return NULL;
	}
	session->base = base;
	session->format = params->InputFormat;
	*error = session_setup(session, params);
	if (*error != 0)
	{
		session_close(session);
		return NULL;
	}
	AddTail((struct List *)&base->sessions, (struct Node *)&session->node);
	base->session_count++;
	return session;
}

/**
 * session_close() - Close a session, or undo an open that failed.
 * @session: the session; in the base's list if its plane and its frames were made
 *
 * VP_FreePlane() takes the picture off the display and waits until the
 * display reads none of the frames, so the client may free theirs after
 * the close.
 */
void session_close(struct hvs_session *session)
{
	struct HvsBase *base = session->base;
	struct ExecBase *SysBase = base->SysBase;
	APTR VideoPlaneBase = base->VideoPlaneBase;
	if (session->node.mln_Succ != NULL)
	{
		Remove((struct Node *)&session->node);
		base->session_count--;
	}
	if (session->plane != NULL)
		VP_FreePlane(session->plane);
	own_frames_free(session);
	FreeMem(session, sizeof(*session));
}

/**
 * session_import_frame() - Make a frame over a client's buffer (VCB_ImportFrame()).
 * @session: the session
 * @side:    VCS_Input
 * @data:    the buffer: a picture of the session's format and size, in memory the display reads
 *
 * The display of a Pi 4 reads the first GiB of the Pi's RAM only
 * (VPInfo.AddressLimit), and a 10-bit column picture starts on a multiple of
 * 32 bytes.  The frames of the Pi's decoders are such memory.
 *
 * Return: the frame, in the client's hands, or NULL.
 */
struct VCFrame *session_import_frame(struct hvs_session *session, ULONG side, APTR data)
{
	const struct HvsBase *base = session->base;
	ULONG start = (ULONG)data, limit = base->display.AddressLimit;
	if (side != VCS_Input || data == NULL || start + session->input.size < start)
		return NULL;
	if (limit != 0 && start + session->input.size > limit)
		return NULL;
	if (session->format == VCF_NV12_10_COL128 && (start & (HVS_COLUMNS10_ALIGN - 1u)) != 0)
		return NULL;
	struct hvs_frame *f = frame_make(session, data, FALSE);
	return f != NULL ? &f->frame : NULL;
}

/**
 * session_send_frame() - Show a picture from the next vertical blank on (VCB_SendFrame()).
 * @session: the session
 * @frame:   one of its frames, in the client's hands
 *
 * A frame that is only the end mark (VCFF_NoPicture) is not shown and comes
 * back with the next poll.  A frame of the backend's own was filled by the
 * 68k, and so was an imported one of a session opened with VCA_InputCached:
 * its bytes are written from the data cache to memory first.
 *
 * Return: 0; VCERR_BADPARAM for a frame that is not the session's or that
 * the display refuses, VCERR_BADSTATE for one not in the client's hands.
 */
LONG session_send_frame(struct hvs_session *session, struct VCFrame *frame)
{
	struct HvsBase *base = session->base;
	struct ExecBase *SysBase = base->SysBase;
	APTR VideoPlaneBase = base->VideoPlaneBase;
	struct hvs_frame *f = frame_of(session, frame);
	if (f == NULL)
		return VCERR_BADPARAM;
	if (f->state != HVS_FRAME_CLIENT)
		return VCERR_BADSTATE;
	BOOL last = (frame->Flags & VCFF_EndOfStream) != 0;
	if ((frame->Flags & VCFF_NoPicture) != 0)
	{
		f->state = HVS_FRAME_READY;
		session->end_pending = session->end_pending || last;
		return 0;
	}
	if (f->owned || session->cached)
		cache_pre_dma(frame->Data, session->input.size, DMA_ReadFromRAM);
	struct VPFrame picture = {.UserData = f};
	for (u32 i = 0; i < session->input.planes; i++)
		picture.Plane[i] = (UBYTE *)frame->Data + session->input.offset[i];
	if (!VP_QueueFrame(session->plane, &picture))
	{
		base->refused++;
		return VCERR_BADPARAM;
	}
	f->state = HVS_FRAME_DISPLAY;
	session->end_pending = session->end_pending || last; /* told only for a frame that went */
	base->shown++;
	return 0;
}

/**
 * ready_frame() - Find a frame the next poll returns without asking the display.
 * @session: the session
 *
 * Return: the frame, or NULL.
 */
static struct hvs_frame *ready_frame(struct hvs_session *session)
{
	for (u32 i = 0; i < HVS_FRAMES_MAX; i++)
	{
		if (session->frames[i].state == HVS_FRAME_READY)
			return &session->frames[i];
	}
	return NULL;
}

/**
 * session_poll() - Return the next item for the client (VCB_Poll()).
 * @session: the session
 * @item:    receives the item
 *
 * Frames come first: those the display has stopped reading, the backend's
 * own never used, an end mark.  The end of the stream is told when no frame
 * is left to return.
 *
 * Return: TRUE with @item filled in; FALSE if there is nothing.
 */
BOOL session_poll(struct hvs_session *session, struct VCItem *item)
{
	APTR VideoPlaneBase = session->base->VideoPlaneBase;
	struct hvs_frame *f = ready_frame(session);
	APTR back = NULL;
	if (f == NULL && VP_ReapFrame(session->plane, &back))
		f = back;
	if (f != NULL)
	{
		f->state = HVS_FRAME_CLIENT;
		f->frame.Flags = 0;
		item->Type = VCIT_FrameReturned;
		item->u.Frame = &f->frame;
		return TRUE;
	}
	if (!session->end_pending)
		return FALSE;
	session->end_pending = FALSE;
	memset(&item->u.Event, 0, sizeof(item->u.Event));
	item->Type = VCIT_Event;
	item->u.Event.Event = VCEV_EndOfStream;
	return TRUE;
}

/**
 * session_flush() - Take the picture off the display (VCB_Flush()).
 * @session: the session
 *
 * The frames the display had come back with the next polls, the one that was
 * shown after the next vertical blank.
 *
 * Return: 0.
 */
LONG session_flush(struct hvs_session *session)
{
	APTR VideoPlaneBase = session->base->VideoPlaneBase;
	VP_Hide(session->plane);
	session->end_pending = FALSE;
	return 0;
}

/**
 * session_set_attrs() - Change a session's signal, or the part it shows and its place (VCB_SetAttrs()).
 * @session: the session
 * @changes: the parsed tags
 *
 * The picture on the display moves at a vertical blank, as a whole.
 *
 * Return: 0, or place_change()'s error; VCERR_UNSUPPORTED also for a place
 * the display refuses, which leaves the picture where it was.
 */
LONG session_set_attrs(struct hvs_session *session, const struct VCSessionParams *changes)
{
	APTR VideoPlaneBase = session->base->VideoPlaneBase;
	if (changes->SigTask != NULL || changes->SigMask != 0)
		VP_SetSignal(session->plane, changes->SigTask, changes->SigMask);
	if (changes->Changed == 0)
		return 0;
	struct VPConfig before = session->config;
	LONG error = place_change(session, changes);
	if (error == 0 && !VP_Configure(session->plane, &session->config))
	{
		session->config = before;
		error = VCERR_UNSUPPORTED;
	}
	return error;
}
