/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_session.c - the converter sessions and their frames.
 *
 * An input frame belongs to the client until it is sent.  It then waits in
 * the session's queue, one job reads it, and the client's next poll returns
 * it.  An output frame waits until a job writes a picture into it.  The client
 * gets it from a poll and releases it when it is done with the picture.
 *
 * The caller of every function here must hold the library's lock.
 */
#include <exec/types.h>
#include <exec/memory.h>

#include <cache_ops.h>
#include <memory.h>
#include <minlist.h>
#include <picture_place.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <pisp_private.h>

#define FRAME_OF(minnode) CONTAINER_OF(minnode, struct pisp_frame, node)
#define FRAME_ALIGN 128u          /* alignment of the backend's own frames: enough for every input and output format */
#define TILES_ALIGN 64u           /* alignment of the tile records */
#define INPUT_FRAMES_DEFAULT 2u   /* how many frames of its own the backend makes if the client does not say */
#define OUTPUT_FRAMES_DEFAULT 3u

/* ---- events and memory ----------------------------------------------------------------- */

/**
 * session_signal() - Signal the client that a poll has something to return.
 * @session: the session
 */
static void session_signal(struct pisp_session *session)
{
	struct ExecBase *SysBase = session->base->SysBase;
	if (session->params.SigTask != NULL && session->params.SigMask != 0)
		Signal(session->params.SigTask, session->params.SigMask);
}

/**
 * session_event() - Queue an event for the client's poll.
 * @session: the session
 * @event:   VCEV_*
 * @status:  VCERR_* for VCEV_Error, otherwise 0
 *
 * At most PISP_EVENTS_MAX events are kept.  If the client does not poll them,
 * further events are lost.
 */
static void session_event(struct pisp_session *session, ULONG event, LONG status)
{
	if (session->event_count < PISP_EVENTS_MAX)
	{
		struct VCEvent *slot = &session->events[(session->event_head + session->event_count) % PISP_EVENTS_MAX];
		memset(slot, 0, sizeof(*slot));
		slot->Event = event;
		slot->Status = status;
		session->event_count++;
	}
	session_signal(session);
}

/**
 * session_fail() - End a session's work because of an error.
 * @session: the session
 * @error:   VCERR_*, passed to the client with VCEV_Error
 *
 * After this the client can only close the session.  Further errors are ignored.
 */
void session_fail(struct pisp_session *session, LONG error)
{
	if (session->failed)
		return;
	session->failed = TRUE;
	session_event(session, VCEV_Error, error);
}

/**
 * session_memory_free() - Free memory that the block could access.
 * @session: the session
 * @memory:  the memory, from the library's pool; may be NULL
 *
 * If the block is wedged it may still write to any memory it was given, so
 * nothing is freed until the next reset.
 */
static void session_memory_free(struct pisp_session *session, APTR memory)
{
	if (!session->base->wedged)
		dma_free(session->base->pool, memory);
}

/* ---- frames ------------------------------------------------------------------------------ */

/**
 * frame_move() - Set a frame's state and add it to the end of the list for that state.
 * @session: the session
 * @frame:   the frame, in no list
 * @list:    the list
 * @state:   enum pisp_frame_state
 */
static void frame_move(struct pisp_session *session, struct pisp_frame *frame, struct MinList *list, UBYTE state)
{
	struct ExecBase *SysBase = session->base->SysBase;
	frame->state = state;
	AddTail((struct List *)list, (struct Node *)&frame->node);
}

/**
 * frame_take_first() - Remove the first frame from a list.
 * @session: the session
 * @list:    the list
 *
 * Return: the frame, or NULL if the list is empty.
 */
static struct pisp_frame *frame_take_first(struct pisp_session *session, struct MinList *list)
{
	struct ExecBase *SysBase = session->base->SysBase;
	struct Node *node = RemHead((struct List *)list);
	return node != NULL ? FRAME_OF(node) : NULL;
}

/**
 * frame_find() - Find the frame a client's pointer belongs to.
 * @session: the session
 * @frame:   the pointer the client passed
 * @side:    VCS_Input or VCS_Output
 *
 * Return: the frame, or NULL if the pointer is not a frame in use on that side.
 */
static struct pisp_frame *frame_find(struct pisp_session *session, const struct VCFrame *frame, ULONG side)
{
	struct pisp_frame *slots = side == VCS_Input ? session->inputs : session->outputs;
	for (u32 i = 0; i < PISP_FRAMES_MAX; i++)
	{
		if (&slots[i].frame == frame)
			return slots[i].state != PISP_FRAME_UNUSED ? &slots[i] : NULL;
	}
	return NULL;
}

/**
 * frame_slot_unused() - Find an unused slot for a frame.
 * @slots: the frames of one side
 *
 * Return: the slot, or NULL if all PISP_FRAMES_MAX are in use.
 */
static struct pisp_frame *frame_slot_unused(struct pisp_frame *slots)
{
	for (u32 i = 0; i < PISP_FRAMES_MAX; i++)
	{
		if (slots[i].state == PISP_FRAME_UNUSED)
			return &slots[i];
	}
	return NULL;
}

/**
 * frame_free() - Free a frame's memory, if the backend allocated it, and clear its slot.
 * @session: the session
 * @frame:   the frame, in no list, or an unused slot
 */
static void frame_free(struct pisp_session *session, struct pisp_frame *frame)
{
	if (frame->owned)
		session_memory_free(session, frame->frame.Data);
	memset(frame, 0, sizeof(*frame));
}

/**
 * frame_init() - Fill in a slot for a frame of the session's geometry.
 * @session: the session
 * @frame:   the slot
 * @side:    VCS_Input or VCS_Output
 * @data:    the frame's memory
 * @owned:   TRUE if the backend allocated the memory
 *
 * Crop is the part of an input frame that is converted, and the place of the
 * picture in an output frame (libraries/videocodec.h).
 */
static void frame_init(struct pisp_session *session, struct pisp_frame *frame, ULONG side, APTR data, BOOL owned)
{
	const struct pisp_plan *plan = &session->plan;
	struct VCFrame *client = &frame->frame;
	memset(frame, 0, sizeof(*frame));
	frame->session = session;
	frame->side = (UBYTE)side;
	frame->owned = owned;
	client->Size = sizeof(*client);
	client->Data = data;
	client->Pts = VC_TIME_UNKNOWN;
	if (side == VCS_Input)
	{
		client->Format = plan->in_format;
		client->Crop = plan->source;
		frame_set_layout(client, &plan->input);
		return;
	}
	client->Format = plan->out_format;
	client->Width = plan->out_pitch / plan->out_pixel_bytes;
	client->Height = plan->out_height;
	client->Crop = plan->dest;
	client->Planes = 1;
	client->Pitch[0] = plan->out_pitch;
}

/**
 * frames_make() - Allocate frames of the backend's own for one side.
 * @session: the session
 * @side:    VCS_Input or VCS_Output
 * @count:   how many
 *
 * The memory is cleared, so that the borders around a picture that keeps its
 * aspect are black.  The client's next poll returns the input frames for it to
 * fill.  The output frames are ready to be written.
 *
 * Return: 0, or VCERR_NOMEM.  Frames allocated before the error are kept.
 */
static LONG frames_make(struct pisp_session *session, ULONG side, u32 count)
{
	BOOL input = side == VCS_Input;
	u32 bytes = input ? session->plan.input.size : session->plan.out_bytes;
	for (u32 i = 0; i < umin(count, PISP_FRAMES_MAX); i++)
	{
		struct pisp_frame *frame = frame_slot_unused(input ? session->inputs : session->outputs);
		APTR data = frame != NULL ? dma_zalloc(session->base->pool, FRAME_ALIGN, bytes) : NULL;
		if (data == NULL)
			return VCERR_NOMEM;
		frame_init(session, frame, side, data, TRUE);
		frame_move(session, frame, input ? &session->returned : &session->free, input ? PISP_FRAME_READY : PISP_FRAME_FREE);
	}
	return 0;
}

/**
 * outputs_retire() - Give up the output frames because the output geometry has changed.
 * @session: the session, no job of it running
 *
 * Pictures that the client has not polled are lost.  A frame that the client has
 * is freed when the client releases it.
 */
static void outputs_retire(struct pisp_session *session)
{
	_NewMinList(&session->free);
	_NewMinList(&session->ready);
	for (u32 i = 0; i < PISP_FRAMES_MAX; i++)
	{
		struct pisp_frame *frame = &session->outputs[i];
		if (frame->state == PISP_FRAME_CLIENT)
			frame->retired = TRUE;
		else if (frame->state != PISP_FRAME_UNUSED)
			frame_free(session, frame);
	}
}

/**
 * outputs_exist() - Check whether the session has output frames of its current geometry.
 * @session: the session
 *
 * Return: TRUE if it has at least one that is not retired.
 */
static BOOL outputs_exist(const struct pisp_session *session)
{
	for (u32 i = 0; i < PISP_FRAMES_MAX; i++)
	{
		if (session->outputs[i].state != PISP_FRAME_UNUSED && !session->outputs[i].retired)
			return TRUE;
	}
	return FALSE;
}

/**
 * outputs_ensure() - Make sure that a session has output frames.
 * @session: the session
 *
 * Allocates VCA_OutputCount frames, or OUTPUT_FRAMES_DEFAULT, unless there are
 * some or the client imports its own.  This is called when a picture is sent and
 * at each poll after the first picture.  A client that wants to import output
 * frames must therefore do so before that: after the open, or directly after it
 * changed the geometry.
 *
 * Return: 0, or VCERR_NOMEM with no output frames.
 */
static LONG outputs_ensure(struct pisp_session *session)
{
	if (session->outputs_imported || outputs_exist(session))
		return 0;
	LONG error = frames_make(session, VCS_Output, session->params.OutputCount != 0 ? session->params.OutputCount : OUTPUT_FRAMES_DEFAULT);
	if (error != 0)
		outputs_retire(session);
	return error;
}

/**
 * plan_set() - Work out the session's geometry and job from its parameters.
 * @session: the session, no job of it running
 *
 * Return: 0, or plan_make()'s error; the plan and the job are then invalid.
 */
static LONG plan_set(struct pisp_session *session)
{
	struct PispBase *base = session->base;
	struct ExecBase *SysBase = base->SysBase;
	LONG error = plan_make(&session->params, base->version, &session->plan, &session->job, session->tiles);
	if (error == 0)
		cache_pre_dma(session->tiles, session->job.tile_count * sizeof(session->tiles[0]), DMA_ReadFromRAM);
	return error;
}

/* ---- open and close ------------------------------------------------------------------- */

/**
 * session_lookup() - Check a client's session handle.
 * @base:   the library base
 * @handle: what the client passed
 *
 * Return: the session, or NULL if the handle is not an open session.
 */
struct pisp_session *session_lookup(struct PispBase *base, APTR handle)
{
	for (struct MinNode *node = base->sessions.mlh_Head; node->mln_Succ != NULL; node = node->mln_Succ)
	{
		if ((APTR)node == handle)
			return (struct pisp_session *)node;
	}
	return NULL;
}

/**
 * session_open() - Open a converter session.
 * @base:   the library base, lifecycle_lock and lock held
 * @params: the parsed tags
 * @error:  receives 0 or a VCERR_*
 *
 * The first session starts the block and the engine.  They run until VCB_Idle().
 * The input side of the geometry cannot change later; the output side can
 * (VCB_SetAttrs()).
 *
 * Return: the session, or NULL.
 */
struct pisp_session *session_open(struct PispBase *base, const struct VCSessionParams *params, LONG *error)
{
	struct ExecBase *SysBase = base->SysBase;
	*error = VCERR_UNSUPPORTED;
	if (params->Kind != VCK_Converter || params->Codec != VCC_Raw)
		return NULL;
	*error = engine_up(base);
	if (*error != 0)
		return NULL;
	*error = VCERR_NOMEM;
	struct pisp_session *session = AllocMem(sizeof(*session), MEMF_PUBLIC | MEMF_CLEAR);
	if (session == NULL)
		return NULL;
	session->base = base;
	memcpy(&session->params, params, umin(params->Size, sizeof(session->params)));
	session->params.Size = sizeof(session->params);
	if (session->params.SigMask != 0 && session->params.SigTask == NULL)
		session->params.SigTask = FindTask(NULL);
	_NewMinList(&session->queued);
	_NewMinList(&session->free);
	_NewMinList(&session->ready);
	_NewMinList(&session->returned);
	session->tiles = dma_alloc(base->pool, TILES_ALIGN, PISP_TILES_MAX * sizeof(session->tiles[0]));
	if (session->tiles != NULL)
		*error = plan_set(session);
	if (*error != 0)
	{
		session_memory_free(session, session->tiles);
		FreeMem(session, sizeof(*session));
		return NULL;
	}
	AddTail((struct List *)&base->sessions, (struct Node *)&session->node);
	base->session_count++;
	return session;
}

/**
 * session_close() - Close a session and free everything it owns, including frames that the client has.
 * @session: the session
 *
 * Waits for a running job of the session.
 */
void session_close(struct pisp_session *session)
{
	struct PispBase *base = session->base;
	struct ExecBase *SysBase = base->SysBase;
	engine_settle(base, session);
	Remove((struct Node *)&session->node);
	base->session_count--;
	for (u32 i = 0; i < PISP_FRAMES_MAX; i++)
	{
		frame_free(session, &session->inputs[i]);
		frame_free(session, &session->outputs[i]);
	}
	session_memory_free(session, session->tiles);
	FreeMem(session, sizeof(*session));
}

/* ---- from the client to the engine ------------------------------------------------------ */

/**
 * import_input() - Import a client's buffer as an input frame.
 * @session: the session
 * @data:    the buffer, laid out as the session's parameters say
 *
 * This is possible only before the first picture is sent, and only if the backend
 * has not made input frames of its own.  The block reads the picture directly
 * from the buffer.  The buffer must therefore have the alignment the format needs
 * and be in memory that the block can access.
 *
 * Return: the frame, or NULL.
 */
static struct VCFrame *import_input(struct pisp_session *session, APTR data)
{
	const struct pisp_plan *plan = &session->plan;
	struct pisp_frame *frame = frame_slot_unused(session->inputs);
	if (session->started || (session->polled && !session->inputs_imported) || frame == NULL || (u32)data % plan->in_align != 0 ||
	    !pisp_hw_reaches(&session->base->block, data, plan->input.size))
		return NULL;
	frame_init(session, frame, VCS_Input, data, FALSE);
	frame->state = PISP_FRAME_CLIENT;
	session->inputs_imported = TRUE;
	return &frame->frame;
}

/**
 * import_output() - Import a client's buffer as an output frame.
 * @session: the session
 * @data:    the buffer, with the session's output size and pitch
 *
 * This is possible while the session has no output frames of the backend's own:
 * before the first picture, or directly after a change of the geometry.  The
 * block writes the picture directly to the buffer, which can be screen memory.
 * The buffer must be aligned to 16 bytes, and the rows that the picture covers
 * must be in memory that the block can access.  Nothing is written until the
 * client releases the frame (VCB_ReleaseFrame()).
 *
 * Return: the frame, or NULL.
 */
static struct VCFrame *import_output(struct pisp_session *session, APTR data)
{
	const struct pisp_plan *plan = &session->plan;
	struct pisp_frame *frame = frame_slot_unused(session->outputs);
	if ((!session->outputs_imported && outputs_exist(session)) || frame == NULL || (u32)data % PISP_OUTPUT_ALIGN_MIN != 0 ||
	    !pisp_hw_reaches(&session->base->block, (u8 *)data + plan->dest_offset, plan->dest_bytes))
		return NULL;
	frame_init(session, frame, VCS_Output, data, FALSE);
	frame->state = PISP_FRAME_CLIENT;
	session->outputs_imported = TRUE;
	return &frame->frame;
}

/**
 * session_import_frame() - Import a client's buffer as a frame (VCB_ImportFrame()).
 * @session: the session
 * @side:    VCS_Input or VCS_Output
 * @data:    the buffer
 *
 * Return: the frame, or NULL if the buffer cannot be used or this side does not
 * accept imports now.
 */
struct VCFrame *session_import_frame(struct pisp_session *session, ULONG side, APTR data)
{
	if (data == NULL || session->failed)
		return NULL;
	if (side == VCS_Input)
		return import_input(session, data);
	return side == VCS_Output ? import_output(session, data) : NULL;
}

/**
 * session_send_frame() - Send a picture to convert, or the end mark (VCB_SendFrame()).
 * @session: the session
 * @frame:   an input frame that the client has
 *
 * After the first call no more input frames can be imported.
 *
 * Return: 0; VCERR_BADSTATE for a failed session or a frame that the client does
 * not have; VCERR_NOMEM if the output frames cannot be allocated.
 */
LONG session_send_frame(struct pisp_session *session, struct VCFrame *frame)
{
	struct pisp_frame *input = frame_find(session, frame, VCS_Input);
	if (session->failed || input == NULL || input->state != PISP_FRAME_CLIENT)
		return VCERR_BADSTATE;
	LONG error = outputs_ensure(session);
	if (error != 0)
		return error;
	session->started = TRUE;
	frame_move(session, input, &session->queued, PISP_FRAME_QUEUED);
	engine_service(session->base);
	return 0;
}

/**
 * session_take() - Take the next picture to convert, with a frame to write it to.
 * @session: the session
 * @input:   receives the input frame
 * @output:  receives the output frame
 *
 * The engine calls this while no job is running.  All earlier pictures are
 * therefore finished, and an end mark without a picture at the head of the queue
 * is processed here.
 *
 * Return: TRUE with both frames in the state PISP_FRAME_BUSY; FALSE if there is
 * no picture to convert or no free output frame.
 */
BOOL session_take(struct pisp_session *session, struct pisp_frame **input, struct pisp_frame **output)
{
	struct ExecBase *SysBase = session->base->SysBase;
	while (!session->failed && !_IsMinListEmpty(&session->queued))
	{
		struct pisp_frame *head = FRAME_OF(session->queued.mlh_Head);
		if ((head->frame.Flags & VCFF_NoPicture) == 0)
		{
			if (_IsMinListEmpty(&session->free))
				return FALSE;
			*input = frame_take_first(session, &session->queued);
			*output = frame_take_first(session, &session->free);
			(*input)->state = (*output)->state = PISP_FRAME_BUSY;
			return TRUE;
		}
		Remove((struct Node *)&head->node);
		frame_move(session, head, &session->returned, PISP_FRAME_READY);
		if ((head->frame.Flags & VCFF_EndOfStream) != 0)
			session_event(session, VCEV_EndOfStream, 0);
		session_signal(session);
	}
	return FALSE;
}

/**
 * session_job_done() - Take back the frames of a finished job.
 * @session: the session
 * @input:   the frame that was read
 * @output:  the frame that was written
 * @result:  how the job ended
 *
 * The picture gets the time stamp and the picture flags of its input frame.  If
 * the client does not want the picture any more, the output frame is free again.
 * A failed job also fails the session.
 */
void session_job_done(struct pisp_session *session, struct pisp_frame *input, struct pisp_frame *output, enum pisp_job_result result)
{
	const BOOL keep = result == PISP_JOB_DONE;
	if (keep)
	{
		output->frame.Pts = input->frame.Pts;
		output->frame.Flags = input->frame.Flags & (VCFF_KeyFrame | VCFF_Interlaced | VCFF_TopFieldFirst);
	}
	frame_move(session, output, keep ? &session->ready : &session->free, keep ? PISP_FRAME_READY : PISP_FRAME_FREE);
	frame_move(session, input, &session->returned, PISP_FRAME_READY);
	if (result == PISP_JOB_FAILED)
		session_fail(session, VCERR_TRANSPORT);
	else if (keep && (input->frame.Flags & VCFF_EndOfStream) != 0)
		session_event(session, VCEV_EndOfStream, 0);
	session_signal(session);
}

/* ---- from the session to the client ----------------------------------------------------- */

/**
 * session_poll() - Return the next item for the client (VCB_Poll()).
 * @session: the session
 * @item:    receives it
 *
 * Pictures come first, then input frames to reuse, then events.  The client
 * therefore gets the end of the stream after the last picture.  At its first poll,
 * a client that has not imported input frames gets the backend's own to fill.
 *
 * Return: TRUE with @item filled in, FALSE if there is nothing to return.
 */
BOOL session_poll(struct pisp_session *session, struct VCItem *item)
{
	struct pisp_frame *frame;
	if (!session->polled)
	{
		session->polled = TRUE;
		u32 count = session->params.InputCount != 0 ? session->params.InputCount : INPUT_FRAMES_DEFAULT;
		if (!session->inputs_imported && frames_make(session, VCS_Input, count) != 0)
			session_fail(session, VCERR_NOMEM);
	}
	if (session->started && !session->failed && outputs_ensure(session) != 0)
		session_fail(session, VCERR_NOMEM);
	engine_service(session->base);
	if ((frame = frame_take_first(session, &session->ready)) != NULL || (frame = frame_take_first(session, &session->returned)) != NULL)
	{
		item->Type = frame->side == VCS_Output ? VCIT_Frame : VCIT_FrameReturned;
		item->u.Frame = &frame->frame;
		frame->state = PISP_FRAME_CLIENT;
		return TRUE;
	}
	if (session->event_count == 0)
		return FALSE;
	item->Type = VCIT_Event;
	item->u.Event = session->events[session->event_head];
	session->event_head = (session->event_head + 1u) % PISP_EVENTS_MAX;
	session->event_count--;
	return TRUE;
}

/**
 * session_release_frame() - Take back an output frame from the client (VCB_ReleaseFrame()).
 * @session: the session
 * @frame:   an output frame that the client has; anything else is ignored
 *
 * The frame can then be written again.  A retired frame is freed instead.
 */
void session_release_frame(struct pisp_session *session, struct VCFrame *frame)
{
	struct pisp_frame *output = frame_find(session, frame, VCS_Output);
	if (output == NULL || output->state != PISP_FRAME_CLIENT)
		return;
	if (output->retired)
	{
		frame_free(session, output);
		return;
	}
	frame_move(session, output, &session->free, PISP_FRAME_FREE);
	engine_service(session->base);
}

/**
 * session_flush() - Drop all pictures that the client has not received yet (VCB_Flush()).
 * @session: the session
 *
 * Queued input frames are returned to the client without being converted.
 * Converted pictures are dropped, and so is the picture of the running job when
 * it is finished.  End marks in the queue are lost.
 *
 * Return: 0, or VCERR_BADSTATE for a failed session.
 */
LONG session_flush(struct pisp_session *session)
{
	struct pisp_frame *frame;
	if (session->failed)
		return VCERR_BADSTATE;
	while ((frame = frame_take_first(session, &session->queued)) != NULL)
		frame_move(session, frame, &session->returned, PISP_FRAME_READY);
	while ((frame = frame_take_first(session, &session->ready)) != NULL)
		frame_move(session, frame, &session->free, PISP_FRAME_FREE);
	engine_drop_picture(session->base, session);
	session_signal(session);
	return 0;
}

/**
 * output_change() - Change the session's output geometry.
 * @session:  the session, its parameters already changed
 * @before:   the previous parameters, restored if the new ones cannot be used
 * @make_own: TRUE if the client asked for frames of the backend's own (VCA_OutputCount)
 *
 * Waits for the running job, then gives up the current output frames.  New frames
 * are allocated at the next picture or poll (outputs_ensure()).  If the client
 * imported its output frames before, it must import new ones, unless @make_own is
 * set.  Pictures sent before it has done so wait in the queue.
 *
 * Return: 0, or plan_make()'s error; the geometry is then unchanged.
 */
static LONG output_change(struct pisp_session *session, const struct VCSessionParams *before, BOOL make_own)
{
	engine_settle(session->base, session);
	LONG error = plan_set(session);
	if (error != 0)
	{
		session->params = *before;
		(void)plan_set(session); /* succeeds: these parameters worked before */
		return error;
	}
	outputs_retire(session);
	if (make_own)
		session->outputs_imported = FALSE;
	return 0;
}

/**
 * session_set_attrs() - Change the signal or the output geometry of a session (VCB_SetAttrs()).
 * @session: the session
 * @changes: the values the client set; Changed names the groups they belong to
 *
 * New output values are merged with the current ones (picture_output_merge()).
 * If the result is the same as before, nothing happens.
 *
 * Return: 0; VCERR_BADSTATE for a failed session; VCERR_UNSUPPORTED for a group
 * that a converter does not have; or output_change()'s error.
 */
LONG session_set_attrs(struct pisp_session *session, const struct VCSessionParams *changes)
{
	struct VCSessionParams *params = &session->params;
	if (session->failed)
		return VCERR_BADSTATE;
	if (changes->SigTask != NULL)
		params->SigTask = changes->SigTask;
	if (changes->SigMask != 0)
		params->SigMask = changes->SigMask;
	if ((changes->Changed & ~VCSPF_OutputGeometry) != 0)
		return VCERR_UNSUPPORTED;
	if ((changes->Changed & VCSPF_OutputGeometry) == 0)
		return 0;
	struct VCSessionParams before = *params;
	const BOOL make_own = changes->OutputCount != 0;
	picture_output_merge(params, changes);
	if (make_own)
		params->OutputCount = changes->OutputCount;
	if (picture_output_same(&before, params) && !(make_own && session->outputs_imported))
		return 0;
	return output_change(session, &before, make_own);
}
