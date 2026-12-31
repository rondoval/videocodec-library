/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvssession.c - the logic tier's program for hvs.codec's sessions
 * (hvs_session.c, hvs_place.c): what a presenter tells videoplane.resource,
 * and when a frame comes back.
 *
 *     LogicHvsSession [limit=1] open=... in=<n> send=... blank poll ...
 *
 * The resource is a model here with the real one's rules for a picture: one
 * waits for the vertical blank at most, the blank shows it, the one it
 * replaced is read for one refresh more and then comes back.  "blank" is the
 * test saying that a refresh has passed.  Picasso96 is a model too: it says
 * whether the screen is one of its own.
 *
 *     limit=<0|1>      the display reads the lower half of the test's RAM only (before the first open)
 *     cached=<0|1>     the opens from here on say that the 68k writes the imported frames (VCA_InputCached)
 *     p96=<0|1>        the screen is Picasso96's
 *     refuse=<0|1>     the resource refuses every config from here on
 *     open=<format>,<width>,<height>,<layer>,<colour>,<own frames>,<have source>,<x>,<y>,<w>,<h>,<have dest>,<x>,<y>,<w>,<h>
 *                      open a session and make it the current one
 *     use=<n>          make session n the current one
 *     in=<n>,<offset>  import a frame: buffer n of the test's RAM (the upper half from MODEL_BUFFERS / 2 on), plus the offset
 *     send=<frame>,<flags>
 *                      send frame n
 *     blank            a vertical blank
 *     poll             every item the current session has
 *     flush            VCB_Flush()
 *     attrs=<have source>,<x>,<y>,<w>,<h>,<have dest>,<x>,<y>,<w>,<h>,<keep aspect>
 *                      VCB_SetAttrs() with another part or place
 *     signal=<mask>    VCB_SetAttrs() with another signal
 *     close            close the current session
 */
#include <exec/execbase.h>
#include <exec/memory.h>
#include <graphics/gfx.h>
#include <intuition/screens.h>
#include <libraries/Picasso96.h>

#include <minlist.h>
#include <strutil.h>

#include <proto/exec.h>

#include <hvs_private.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include <stdio.h>

#define MODEL_PLANES 2u
#define MODEL_BUFFERS 8u
#define MODEL_BUFFER_BYTES (64u << 10)
#define RAM_BYTES (MODEL_BUFFERS * MODEL_BUFFER_BYTES + (1u << 20))
#define MODEL_SCREEN_MEMORY ((APTR)0x32000000)
#define MODEL_SCREEN_WIDTH 1920
#define MODEL_SCREEN_HEIGHT 1080
#define MODEL_DONE_MAX 8u
#define SESSIONS_MAX 3u
#define OPEN_NUMBERS 16u
#define ATTRS_NUMBERS 11u
#define TEST_SIGNAL 0x100u
#define RESOURCE_SLOTS 8u
#define P96_SLOTS 40u
#define NO_FRAME (-1L)

/* The offsets of the calls the backend makes, as sfd/videoplane_lib.sfd and Picasso96's FD give them */
#define LVO_VP_QUERY (-6)
#define LVO_VP_ALLOC_PLANE (-12)
#define LVO_VP_FREE_PLANE (-18)
#define LVO_VP_CONFIGURE (-24)
#define LVO_VP_QUEUE_FRAME (-30)
#define LVO_VP_REAP_FRAME (-36)
#define LVO_VP_HIDE (-42)
#define LVO_VP_SET_SIGNAL (-48)
#define LVO_P96_GET_BITMAP_ATTR (-0x2a)

/* A picture the model's plane has */
struct model_picture
{
	BOOL valid;
	struct VPFrame frame;
};

/* A plane of the model */
struct model_plane
{
	BOOL in_use;
	LONG priority;
	struct Task *task;
	ULONG sigmask;
	struct VPConfig config;
	ULONG configs;                          /* VP_Configure() calls taken */
	struct model_picture waiting, shown, retiring;
	APTR done[MODEL_DONE_MAX];              /* the UserData of the pictures that are back */
	ULONG done_count;
};

static struct
{
	struct MemHeader ram;
	UBYTE *buffers;                         /* MODEL_BUFFERS buffers, each on a page */
	struct model_plane planes[MODEL_PLANES];
	struct hvs_session *sessions[SESSIONS_MAX];
	ULONG current;
	BOOL refuse;                            /* VP_Configure() fails */
	BOOL is_p96;
	ULONG limit;                            /* VPInfo.AddressLimit */
	BOOL cached;                            /* VCSessionParams.InputCached of the next opens */
	struct BitMap bitmap;
	struct Screen screen;
} model;

/**
 * current() - The current session.
 *
 * Return: it, NULL after its close or before an open.
 */
static struct hvs_session *current(void)
{
	return model.sessions[model.current];
}

/* ---- the model of videoplane.resource ---------------------------------------------------- */

/**
 * model_done() - A picture is the plane's no longer: it comes back with the next VP_ReapFrame().
 * @plane:   the plane
 * @picture: the picture, or one that is not valid
 */
static void model_done(struct model_plane *plane, struct model_picture *picture)
{
	if (picture->valid && plane->done_count < MODEL_DONE_MAX)
		plane->done[plane->done_count++] = picture->frame.UserData;
	picture->valid = FALSE;
}

/**
 * stub_query() - VP_Query().
 * @info: receives the model's display
 * @size: the room at @info
 *
 * Return: the bytes filled.
 */
static ULONG stub_query(struct VPInfo *info asm("a0"), ULONG size asm("d0"))
{
	struct VPInfo all = {sizeof(all), 0x3e, model.limit, MODEL_PLANES, MODEL_SCREEN_WIDTH, MODEL_SCREEN_HEIGHT, 4096, 4096};
	memcpy(info, &all, umin(size, sizeof(all)));
	return umin(size, sizeof(all));
}

/**
 * stub_alloc_plane() - VP_AllocPlane().
 * @priority: the plane's place among the planes
 * @sigmask:  the signal for the caller
 *
 * Return: the plane, or NULL when all are in use.
 */
static APTR stub_alloc_plane(LONG priority asm("d0"), ULONG sigmask asm("d1"))
{
	struct ExecBase *SysBase = logic_exec();
	for (ULONG i = 0; i < MODEL_PLANES; i++)
	{
		struct model_plane *plane = &model.planes[i];
		if (plane->in_use)
			continue;
		memset(plane, 0, sizeof(*plane));
		plane->in_use = TRUE;
		plane->priority = priority;
		plane->task = FindTask(NULL);
		plane->sigmask = sigmask;
		return plane;
	}
	return NULL;
}

/**
 * stub_hide() - VP_Hide().
 * @plane: the plane
 */
static void stub_hide(struct model_plane *plane asm("a0"))
{
	model_done(plane, &plane->waiting);
	model_done(plane, &plane->retiring);
	plane->retiring = plane->shown;
	plane->shown.valid = FALSE;
}

/**
 * stub_free_plane() - VP_FreePlane().
 * @plane: the plane
 */
static void stub_free_plane(struct model_plane *plane asm("a0"))
{
	stub_hide(plane);
	plane->in_use = FALSE;
}

/**
 * stub_configure() - VP_Configure().
 * @plane:  the plane
 * @config: the config
 *
 * Return: TRUE, FALSE while the test has the model refuse.
 */
static BOOL stub_configure(struct model_plane *plane asm("a0"), const struct VPConfig *config asm("a1"))
{
	if (model.refuse)
		return FALSE;
	plane->config = *config;
	plane->configs++;
	return TRUE;
}

/**
 * stub_queue_frame() - VP_QueueFrame().
 * @plane: the plane
 * @frame: the picture
 *
 * Return: TRUE; FALSE for a picture at or above the address limit.
 */
static BOOL stub_queue_frame(struct model_plane *plane asm("a0"), const struct VPFrame *frame asm("a1"))
{
	if (model.limit != 0 && (ULONG)frame->Plane[0] >= model.limit)
		return FALSE;
	model_done(plane, &plane->waiting);
	plane->waiting.frame = *frame;
	plane->waiting.valid = TRUE;
	return TRUE;
}

/**
 * stub_reap_frame() - VP_ReapFrame().
 * @plane:    the plane
 * @userdata: receives the UserData of a picture that is back
 *
 * Return: FALSE if none is.
 */
static BOOL stub_reap_frame(struct model_plane *plane asm("a0"), APTR *userdata asm("a1"))
{
	if (plane->done_count == 0)
		return FALSE;
	*userdata = plane->done[0];
	plane->done_count--;
	for (ULONG i = 0; i < plane->done_count; i++)
		plane->done[i] = plane->done[i + 1];
	return TRUE;
}

/**
 * stub_set_signal() - VP_SetSignal().
 * @plane:   the plane
 * @task:    the task to tell
 * @sigmask: with this signal
 */
static void stub_set_signal(struct model_plane *plane asm("a0"), struct Task *task asm("a1"), ULONG sigmask asm("d0"))
{
	struct ExecBase *SysBase = logic_exec();
	plane->task = task != NULL ? task : FindTask(NULL);
	plane->sigmask = sigmask;
}

/**
 * stub_get_bitmap_attr() - p96GetBitMapAttr().
 * @bitmap:    the screen's bitmap
 * @attribute: P96BMA_*
 *
 * Return: whether the bitmap is Picasso96's, or its memory.
 */
static ULONG stub_get_bitmap_attr(struct BitMap *bitmap asm("a0"), ULONG attribute asm("d0"))
{
	if (bitmap != &model.bitmap)
		return 0;
	return attribute == P96BMA_ISP96 ? (ULONG)model.is_p96 : attribute == P96BMA_MEMORY ? (ULONG)MODEL_SCREEN_MEMORY : 0;
}

static const struct FakeFunction resource_functions[] = {
    {LVO_VP_QUERY, (APTR)stub_query},           {LVO_VP_ALLOC_PLANE, (APTR)stub_alloc_plane}, {LVO_VP_FREE_PLANE, (APTR)stub_free_plane},
    {LVO_VP_CONFIGURE, (APTR)stub_configure},   {LVO_VP_QUEUE_FRAME, (APTR)stub_queue_frame}, {LVO_VP_REAP_FRAME, (APTR)stub_reap_frame},
    {LVO_VP_HIDE, (APTR)stub_hide},             {LVO_VP_SET_SIGNAL, (APTR)stub_set_signal},
};
static const struct FakeFunction p96_functions[] = {{LVO_P96_GET_BITMAP_ATTR, (APTR)stub_get_bitmap_attr}};

/* ---- the steps ---------------------------------------------------------------------------- */

/**
 * step_switch() - Set one of the model's switches.
 * @on:       the switch
 * @operands: 0 or 1
 *
 * Return: FALSE without the number.
 */
static BOOL step_switch(BOOL *on, const char *operands)
{
	ULONG value;
	if (operands == NULL || !logic_numbers(operands, &value, 1))
		return FALSE;
	*on = value != 0;
	return TRUE;
}

/**
 * step_limit() - The display reads the lower half of the test's buffers only, or everything.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: 0 or 1
 *
 * Return: FALSE without the number.
 */
static BOOL step_limit(void *context, const char *prefix, const char *operands)
{
	struct HvsBase *base = context;
	BOOL on;
	(void)prefix;
	if (!step_switch(&on, operands))
		return FALSE;
	model.limit = on ? (ULONG)model.buffers + MODEL_BUFFERS / 2u * MODEL_BUFFER_BYTES : 0;
	base->display.AddressLimit = model.limit;
	return TRUE;
}

/**
 * step_cached() - Say whether the opens from here on tell that the 68k writes the imported frames.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: 0 or 1
 *
 * Return: FALSE without the number.
 */
static BOOL step_cached(void *context, const char *prefix, const char *operands)
{
	(void)context;
	(void)prefix;
	return step_switch(&model.cached, operands);
}

/**
 * step_p96() - Say whether the screen is Picasso96's.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: 0 or 1
 *
 * Return: FALSE without the number.
 */
static BOOL step_p96(void *context, const char *prefix, const char *operands)
{
	(void)context;
	(void)prefix;
	return step_switch(&model.is_p96, operands);
}

/**
 * step_refuse() - Have the resource refuse every config, or take them again.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: 0 or 1
 *
 * Return: FALSE without the number.
 */
static BOOL step_refuse(void *context, const char *prefix, const char *operands)
{
	(void)context;
	(void)prefix;
	return step_switch(&model.refuse, operands);
}

/**
 * rect_params() - Fill the two rectangles of a session's parameters from a step's numbers.
 * @params: the parameters
 * @n:      have source, x, y, w, h, have dest, x, y, w, h
 */
static void rect_params(struct VCSessionParams *params, const ULONG *n)
{
	params->HaveSourceRect = n[0];
	params->SourceRect = (struct VCRect){(LONG)n[1], (LONG)n[2], (LONG)n[3], (LONG)n[4]};
	params->HaveDestRect = n[5];
	params->DestRect = (struct VCRect){(LONG)n[6], (LONG)n[7], (LONG)n[8], (LONG)n[9]};
}

/**
 * step_open() - Open a session in the next free place and make it the current one.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: OPEN_NUMBERS numbers
 *
 * Return: FALSE without them, or with every place taken.
 */
static BOOL step_open(void *context, const char *prefix, const char *operands)
{
	struct HvsBase *base = context;
	struct ExecBase *SysBase = base->SysBase;
	ULONG n[OPEN_NUMBERS], place = 0;
	char key[LOGIC_KEY_TEXT];
	LONG error = 0;
	while (place < SESSIONS_MAX && model.sessions[place] != NULL)
		place++;
	if (operands == NULL || !logic_numbers(operands, n, OPEN_NUMBERS) || place == SESSIONS_MAX)
		return FALSE;
	struct VCSessionParams params;
	memset(&params, 0, sizeof(params));
	params.Size = sizeof(params);
	params.Codec = VCC_Raw;
	params.Kind = VCK_Presenter;
	params.InputFormat = n[0];
	params.Width = n[1];
	params.Height = n[2];
	params.Layer = n[3];
	params.InputCached = model.cached ? 1u : 0u;
	params.ColorSpace = n[4];
	params.InputCount = n[5];
	rect_params(&params, &n[6]);
	params.Screen = &model.screen;
	params.SigTask = FindTask(NULL);
	params.SigMask = TEST_SIGNAL << place;
	model.sessions[place] = session_open(base, &params, &error);
	model.current = place;
	logic_key(key, prefix, ".error");
	kv_num(key, error);
	return TRUE;
}

/**
 * step_use() - Make another session the current one.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: its place
 *
 * Return: FALSE without a place there is.
 */
static BOOL step_use(void *context, const char *prefix, const char *operands)
{
	ULONG place;
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, &place, 1) || place >= SESSIONS_MAX)
		return FALSE;
	model.current = place;
	return TRUE;
}

/**
 * step_in() - Import one of the test's buffers as a frame.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the buffer, and the bytes into it
 *
 * Return: FALSE without a session or the numbers.
 */
static BOOL step_in(void *context, const char *prefix, const char *operands)
{
	struct hvs_session *session = current();
	ULONG n[2];
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (session == NULL || operands == NULL || !logic_numbers(operands, n, 2) || n[0] >= MODEL_BUFFERS)
		return FALSE;
	struct VCFrame *frame = session_import_frame(session, VCS_Input, model.buffers + n[0] * MODEL_BUFFER_BYTES + n[1]);
	logic_key(key, prefix, ".frame");
	kv_num(key, frame != NULL ? (LONG)((struct hvs_frame *)(void *)frame - session->frames) : NO_FRAME);
	if (frame != NULL)
	{
		logic_print_number(prefix, ".planes", frame->Planes);
		logic_print_number(prefix, ".chroma_at", frame->Offset[1]);
		logic_print_number(prefix, ".pitch", frame->Pitch[0]);
	}
	return TRUE;
}

/**
 * step_send() - Send a frame.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: its slot, the flags
 *
 * Return: FALSE without a session or the numbers.
 */
static BOOL step_send(void *context, const char *prefix, const char *operands)
{
	struct hvs_session *session = current();
	ULONG n[2];
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (session == NULL || operands == NULL || !logic_numbers(operands, n, 2) || n[0] >= HVS_FRAMES_MAX)
		return FALSE;
	session->frames[n[0]].frame.Flags = n[1];
	logic_key(key, prefix, ".error");
	kv_num(key, session_send_frame(session, &session->frames[n[0]].frame));
	return TRUE;
}

/**
 * step_blank() - A vertical blank: each plane shows the picture that waited and tells its task.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE with operands.
 */
static BOOL step_blank(void *context, const char *prefix, const char *operands)
{
	struct ExecBase *SysBase = logic_exec();
	(void)context;
	(void)prefix;
	if (operands != NULL)
		return FALSE;
	for (ULONG i = 0; i < MODEL_PLANES; i++)
	{
		struct model_plane *plane = &model.planes[i];
		BOOL moved = plane->retiring.valid || plane->waiting.valid;
		model_done(plane, &plane->retiring);
		if (plane->waiting.valid)
		{
			plane->retiring = plane->shown;
			plane->shown = plane->waiting;
			plane->waiting.valid = FALSE;
		}
		if (plane->in_use && moved && plane->sigmask != 0)
			Signal(plane->task, plane->sigmask);
	}
	return TRUE;
}

/**
 * step_poll() - Poll the current session until it has nothing more.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Each item is printed as "frame:<slot>" or "event:<event>".
 *
 * Return: FALSE without a session.
 */
static BOOL step_poll(void *context, const char *prefix, const char *operands)
{
	struct hvs_session *session = current();
	struct VCItem item;
	char key[LOGIC_KEY_TEXT], text[64];
	ULONG count = 0;
	(void)context;
	if (session == NULL || operands != NULL)
		return FALSE;
	while (count < 4u * HVS_FRAMES_MAX && session_poll(session, &item))
	{
		if (item.Type == VCIT_Event)
			snprintf(text, sizeof(text), "event:%lu", item.u.Event.Event);
		else
			snprintf(text, sizeof(text), "%s:%ld", item.Type == VCIT_FrameReturned ? "frame" : "other",
			         (LONG)((struct hvs_frame *)(void *)item.u.Frame - session->frames));
		logic_key(key, prefix, ".item.%lu", count++);
		kv_str(key, text);
	}
	logic_print_number(prefix, ".items", count);
	return TRUE;
}

/**
 * step_flush() - Flush the current session.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE without a session.
 */
static BOOL step_flush(void *context, const char *prefix, const char *operands)
{
	struct hvs_session *session = current();
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (session == NULL || operands != NULL)
		return FALSE;
	logic_key(key, prefix, ".error");
	kv_num(key, session_flush(session));
	return TRUE;
}

/**
 * step_attrs() - Change the part the current session shows, or its place.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: ATTRS_NUMBERS numbers
 *
 * A rectangle that is given is marked as changed, as videocodec.library does.
 *
 * Return: FALSE without a session or the numbers.
 */
static BOOL step_attrs(void *context, const char *prefix, const char *operands)
{
	struct hvs_session *session = current();
	ULONG n[ATTRS_NUMBERS];
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (session == NULL || operands == NULL || !logic_numbers(operands, n, ATTRS_NUMBERS))
		return FALSE;
	struct VCSessionParams params;
	memset(&params, 0, sizeof(params));
	params.Size = sizeof(params);
	rect_params(&params, n);
	params.KeepAspect = n[10];
	params.Changed = (n[0] ? VCSPF_SourceRect : 0u) | (n[5] || n[10] ? VCSPF_OutputGeometry : 0u);
	logic_key(key, prefix, ".error");
	kv_num(key, session_set_attrs(session, &params));
	return TRUE;
}

/**
 * step_signal() - Give the current session another signal.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the mask
 *
 * Return: FALSE without a session or the number.
 */
static BOOL step_signal(void *context, const char *prefix, const char *operands)
{
	struct hvs_session *session = current();
	struct ExecBase *SysBase = logic_exec();
	ULONG mask;
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (session == NULL || operands == NULL || !logic_numbers(operands, &mask, 1))
		return FALSE;
	struct VCSessionParams params;
	memset(&params, 0, sizeof(params));
	params.Size = sizeof(params);
	params.SigTask = FindTask(NULL);
	params.SigMask = mask;
	logic_key(key, prefix, ".error");
	kv_num(key, session_set_attrs(session, &params));
	return TRUE;
}

/**
 * step_close() - Close the current session.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE without a session.
 */
static BOOL step_close(void *context, const char *prefix, const char *operands)
{
	(void)context;
	(void)prefix;
	if (current() == NULL || operands != NULL)
		return FALSE;
	session_close(current());
	model.sessions[model.current] = NULL;
	return TRUE;
}

/* ---- the state after a step ---------------------------------------------------------------- */

/**
 * slot_of() - The slot of the frame a picture of the model is.
 * @session: the session
 * @picture: the model's picture
 *
 * Return: the slot, or NO_FRAME for no picture.
 */
static LONG slot_of(const struct hvs_session *session, const struct model_picture *picture)
{
	return picture->valid ? (LONG)((const struct hvs_frame *)picture->frame.UserData - session->frames) : NO_FRAME;
}

/**
 * print_plane() - What the resource was told for the current session's plane.
 * @session: the session
 * @prefix:  the step's prefix
 */
static void print_plane(const struct hvs_session *session, const char *prefix)
{
	const struct model_plane *plane = session->plane;
	const struct VPConfig *config = &plane->config;
	const struct model_picture *last = plane->waiting.valid ? &plane->waiting : &plane->shown;
	char key[LOGIC_KEY_TEXT], text[80];
	logic_print_number(prefix, ".configs", plane->configs);
	logic_key(key, prefix, ".priority");
	kv_num(key, plane->priority);
	logic_key(key, prefix, ".sigmask");
	kv_hex(key, plane->sigmask);
	logic_key(key, prefix, ".screen");
	kv_hex(key, (ULONG)config->Screen);
	snprintf(text, sizeof(text), "%lu/%lu/%lu/%lu", config->Format, config->ColorSpace, config->Pitch[0], (ULONG)config->Flags);
	logic_print_text(prefix, ".pictures", text);
	snprintf(text, sizeof(text), "%u,%u,%u,%u", config->SourceX, config->SourceY, config->SourceWidth, config->SourceHeight);
	logic_print_text(prefix, ".source", text);
	snprintf(text, sizeof(text), "%d,%d,%u,%u", config->Left, config->Top, config->Width, config->Height);
	logic_print_text(prefix, ".dest", text);
	logic_key(key, prefix, ".waiting");
	kv_num(key, slot_of(session, &plane->waiting));
	logic_key(key, prefix, ".shown");
	kv_num(key, slot_of(session, &plane->shown));
	if (last->valid)
	{
		const struct hvs_frame *frame = last->frame.UserData;
		logic_print_number(prefix, ".plane0_at", (ULONG)last->frame.Plane[0] - (ULONG)frame->frame.Data);
		logic_print_number(prefix, ".plane1_at", last->frame.Plane[1] != NULL ? (ULONG)last->frame.Plane[1] - (ULONG)frame->frame.Data : 0);
	}
}

/**
 * print_state() - After each step: the current session's plane, the signals sent, the balance of everything.
 * @context: the library base
 * @prefix:  the step's prefix
 */
static void print_state(const void *context, const char *prefix)
{
	const struct HvsBase *base = context;
	const struct hvs_session *session = current();
	const struct LogicCall *calls;
	char key[LOGIC_KEY_TEXT];
	ULONG signals = 0, in_use = 0, count = logic_calls(&calls);
	for (ULONG i = 0; i < count; i++)
		if (calls[i].kind == LOGIC_SIGNAL)
			signals |= calls[i].value;
	logic_calls_clear();
	for (ULONG i = 0; i < MODEL_PLANES; i++)
		in_use += model.planes[i].in_use ? 1u : 0u;
	logic_key(key, prefix, ".signals");
	kv_hex(key, signals);
	if (session != NULL)
		print_plane(session, prefix);
	logic_print_number(prefix, ".planes_in_use", in_use);
	logic_print_number(prefix, ".sessions", base->session_count);
	logic_print_number(prefix, ".shown_count", base->shown);
	logic_print_number(prefix, ".refused", base->refused);
	logic_print_number(prefix, ".held", logic_dma_held());
	logic_print_number(prefix, ".cache_strays", logic_cache_strays());
	logic_key(key, prefix, ".forbids");
	kv_num(key, logic_forbids());
}

/**
 * reaches() - The model's display reads the test's RAM.
 * @start: the memory's start
 * @bytes: its length
 *
 * Return: TRUE inside the RAM block.
 */
static BOOL reaches(ULONG start, ULONG bytes)
{
	return start >= (ULONG)model.ram.mh_Lower && start + bytes <= (ULONG)model.ram.mh_Upper;
}

static const struct LogicStep steps[] = {{"limit", step_limit}, {"cached", step_cached}, {"p96", step_p96},     {"refuse", step_refuse}, {"open", step_open},
                                         {"use", step_use},     {"in", step_in},       {"send", step_send},     {"blank", step_blank},
                                         {"poll", step_poll},   {"flush", step_flush}, {"attrs", step_attrs},   {"signal", step_signal},
                                         {"close", step_close}};
static const struct LogicProgram program = {"hvssession", steps, LOGIC_COUNT_OF(steps), print_state};

/**
 * main() - Set the base up as the library's init and the first session leave it, and make each step.
 * @argc: the argument count
 * @argv: the steps
 *
 * The pool is one block of RAM; the test's buffers for imports are taken from
 * it first, each on a page.
 *
 * Return: logic_main()'s.
 */
int main(int argc, char **argv)
{
	static struct HvsBase base;
	struct ExecBase *SysBase = logic_exec();
	base.SysBase = SysBase;
	InitSemaphore(&base.lock);
	_NewMinList(&base.sessions);
	logic_ram_block(&model.ram, RAM_BYTES);
	logic_dma_exec(&(struct LogicDevice){NULL, reaches});
	base.ram.sysBase = SysBase;
	base.ram.count = 1;
	base.ram.regions[0] = (struct dma_mem_region){(ULONG)model.ram.mh_Lower, (ULONG)model.ram.mh_Upper, &model.ram};
	base.pool = dma_pool_create(&base.ram);
	model.buffers = dma_alloc(base.pool, HVS_OWN_ALIGN, MODEL_BUFFERS * MODEL_BUFFER_BYTES);
	model.is_p96 = TRUE;
	model.screen.Width = MODEL_SCREEN_WIDTH;
	model.screen.Height = MODEL_SCREEN_HEIGHT;
	model.screen.RastPort.BitMap = &model.bitmap;
	base.VideoPlaneBase = fake_library_create(VIDEOPLANE_NAME, RESOURCE_SLOTS, sizeof(struct Library), NULL, resource_functions,
	                                          LOGIC_COUNT_OF(resource_functions));
	base.P96Base = fake_library_create("Picasso96API.library", P96_SLOTS, sizeof(struct Library), NULL, p96_functions,
	                                   LOGIC_COUNT_OF(p96_functions));
	stub_query(&base.display, sizeof(base.display));
	return logic_main(&program, &base, argc, argv);
}
