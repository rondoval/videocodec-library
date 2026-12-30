/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pispsession.c - the logic tier's program for pisp.codec's sessions
 * (pisp_session.c, pisp_plan.c) and the engine that runs their jobs
 * (pisp_engine.c): frames in and out, their order, and what the block is
 * told for each picture.
 *
 *     LogicPispSession [chip=<version>] open=... in=<n> out=<n> send=... done service poll release=<n> ...
 *
 * The block is RAM here and does nothing by itself: "done" is the test
 * saying that the job it was given is over.  There is no engine task and no
 * interrupt; "service" is what the task does when it is woken.
 *
 *     chip=<version>   the block's version register (before the first open)
 *     source=<x>,<y>,<w>,<h>
 *                      the part of the input that the next open converts (VCA_SourceRect)
 *     open=<in format>,<width>,<height>,<out format>,<out width>,<out height>,<out pitch>,<keep aspect>,
 *          <have dest>,<x>,<y>,<w>,<h>,<output count>,<colour>
 *                      open a session and make it the current one
 *     use=<n>          make session n the current one
 *     in=<offset>      import an input frame: a buffer on 128 bytes, plus the offset; in=far for memory the block does not reach
 *     out=<offset>     import an output frame the same way
 *     send=<frame>,<pts>,<flags>
 *                      send input frame n
 *     done             the block finished its job
 *     hang=<0|1>       the job never ends; 0: an abort stops it, 1: nothing does
 *     time=<us>        that much time passes
 *     service          engine_service()
 *     poll             every item the current session has
 *     release=<frame>  give output frame n back
 *     flush            VCB_Flush()
 *     attrs=<out format>,<out width>,<out height>,<out pitch>,<keep aspect>,<have dest>,<x>,<y>,<w>,<h>,<output count>
 *                      VCB_SetAttrs() with a new output geometry
 *     close            close the current session
 */
#include <exec/execbase.h>
#include <exec/memory.h>

#include <iomem.h>
#include <minlist.h>
#include <strutil.h>

#include <proto/exec.h>

#include <pisp_private.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include <stdio.h>

#define MODEL_REG_BYTES 0x4000u
#define RAM_BYTES (3u << 20)
#define SESSIONS_MAX 4u
#define OPEN_NUMBERS 15u
#define ATTRS_NUMBERS 11u
#define SOURCE_NUMBERS 4u
#define TEST_SIGNAL 0x100u
#define FAR_ADDRESS ((APTR)0x00000400) /* on 128 bytes, and in no window */

static struct
{
	u8 regs[MODEL_REG_BYTES];
	__le32 counter;
	struct MemHeader ram;
	struct pisp_session *sessions[SESSIONS_MAX];
	ULONG current;
	ULONG done; /* the jobs the model finished */
	BOOL abortable;       /* an abort stops the job that hangs */
	ULONG have_source;    /* TRUE if source is for the next open */
	struct VCRect source;
} model;

/**
 * clock_scaled_time() - Not used: the model's clock counts microseconds.
 * @clock: the clock
 *
 * This and delay_us() take the place of emu68-common's, which would wait for
 * ever for a counter that only the test moves.
 *
 * Return: 0.
 */
u32 clock_scaled_time(const struct clock *clock)
{
	(void)clock;
	return 0;
}

/**
 * delay_us() - Let time pass, and let the block react to an abort.
 * @clock: the clock
 * @us:    the time
 */
void delay_us(const struct clock *clock, u32 us)
{
	(void)clock;
	model.counter = le32(le32(model.counter) + us);
	if (model.abortable && (mmio_read32(model.regs + PISP_REG_CONTROL) & PISP_CONTROL_ABORT) != 0)
		mmio_write32(0, model.regs + PISP_REG_STATUS);
}

/**
 * current() - The current session.
 *
 * Return: it, NULL after its close or before an open.
 */
static struct pisp_session *current(void)
{
	return model.sessions[model.current];
}

/**
 * output_params() - Fill the output side of a session's parameters from a step's numbers.
 * @params: the parameters
 * @n:      format, width, height, pitch, keep aspect, have dest, x, y, w, h, output count
 */
static void output_params(struct VCSessionParams *params, const ULONG *n)
{
	params->OutputFormat = n[0];
	params->OutputWidth = n[1];
	params->OutputHeight = n[2];
	params->OutputPitch = n[3];
	params->KeepAspect = n[4];
	params->HaveDestRect = n[5];
	params->DestRect = (struct VCRect){(LONG)n[6], (LONG)n[7], (LONG)n[8], (LONG)n[9]};
	params->OutputCount = n[10];
}

/**
 * step_chip() - Set the block's version register.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the value
 *
 * Return: FALSE without a number.
 */
static BOOL step_chip(void *context, const char *prefix, const char *operands)
{
	struct PispBase *base = context;
	(void)prefix;
	return operands != NULL && logic_numbers(operands, (ULONG *)&base->version, 1);
}

/**
 * step_source() - Set the part of the input that the next open converts.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: x, y, width, height
 *
 * Return: FALSE without four numbers.
 */
static BOOL step_source(void *context, const char *prefix, const char *operands)
{
	ULONG n[SOURCE_NUMBERS];
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, n, SOURCE_NUMBERS))
		return FALSE;
	model.source = (struct VCRect){(LONG)n[0], (LONG)n[1], (LONG)n[2], (LONG)n[3]};
	model.have_source = TRUE;
	return TRUE;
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
	struct PispBase *base = context;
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
	params.Kind = VCK_Converter;
	params.InputFormat = n[0];
	params.Width = n[1];
	params.Height = n[2];
	output_params(&params, &n[3]);
	params.ColorSpace = n[14];
	params.HaveSourceRect = model.have_source;
	params.SourceRect = model.source;
	model.have_source = FALSE;
	params.SigTask = FindTask(NULL);
	params.SigMask = TEST_SIGNAL << place;
	model.sessions[place] = session_open(base, &params, &error);
	model.current = place;
	logic_key(key, prefix, ".error");
	kv_num(key, error);
	return TRUE;
}

/**
 * step_use() - Make a session the current one.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: its place
 *
 * Return: FALSE without a place there is.
 */
static BOOL step_use(void *context, const char *prefix, const char *operands)
{
	(void)context;
	(void)prefix;
	return operands != NULL && logic_numbers(operands, &model.current, 1) && model.current < SESSIONS_MAX;
}

/**
 * import() - Import a buffer into the current session.
 * @base:     the library base
 * @prefix:   the step's prefix
 * @operands: bytes past a 128-byte boundary, or "far"
 * @side:     VCS_Input or VCS_Output
 *
 * Return: FALSE without a session or a number.
 */
static BOOL import(struct PispBase *base, const char *prefix, const char *operands, ULONG side)
{
	struct pisp_session *session = current();
	ULONG offset = 0;
	char key[LOGIC_KEY_TEXT];
	if (session == NULL || operands == NULL || (strcmp(operands, "far") != 0 && !logic_numbers(operands, &offset, 1)))
		return FALSE;
	u32 bytes = side == VCS_Input ? session->plan.input.size : session->plan.out_bytes;
	u8 *buffer = strcmp(operands, "far") == 0 ? FAR_ADDRESS : (u8 *)dma_alloc(base->pool, 128, bytes + 128u) + offset;
	struct VCFrame *frame = session_import_frame(session, side, buffer);
	struct pisp_frame *slots = side == VCS_Input ? session->inputs : session->outputs;
	logic_key(key, prefix, ".frame");
	kv_num(key, frame != NULL ? (LONG)((struct pisp_frame *)(void *)frame - slots) : -1);
	if (frame != NULL)
	{
		logic_print_number(prefix, ".width", frame->Width);
		logic_print_number(prefix, ".height", frame->Height);
		logic_print_number(prefix, ".planes", frame->Planes);
		logic_print_number(prefix, ".pitch", frame->Pitch[0]);
		logic_print_number(prefix, ".offset1", frame->Offset[1]);
		logic_print_number(prefix, ".crop_x", (ULONG)frame->Crop.X);
		logic_print_number(prefix, ".crop_y", (ULONG)frame->Crop.Y);
		logic_print_number(prefix, ".crop_w", (ULONG)frame->Crop.Width);
		logic_print_number(prefix, ".crop_h", (ULONG)frame->Crop.Height);
	}
	return TRUE;
}

/**
 * step_in() - Import an input frame.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: see import()
 *
 * Return: import()'s.
 */
static BOOL step_in(void *context, const char *prefix, const char *operands)
{
	return import(context, prefix, operands, VCS_Input);
}

/**
 * step_out() - Import an output frame.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: see import()
 *
 * Return: import()'s.
 */
static BOOL step_out(void *context, const char *prefix, const char *operands)
{
	return import(context, prefix, operands, VCS_Output);
}

/**
 * step_send() - Send an input frame.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the frame's slot, its time stamp, its flags
 *
 * Return: FALSE without a session or three numbers.
 */
static BOOL step_send(void *context, const char *prefix, const char *operands)
{
	struct pisp_session *session = current();
	ULONG n[3];
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (session == NULL || operands == NULL || !logic_numbers(operands, n, 3) || n[0] >= PISP_FRAMES_MAX)
		return FALSE;
	struct VCFrame *frame = &session->inputs[n[0]].frame;
	frame->Pts = (VCTime)n[1];
	frame->Flags = n[2];
	logic_key(key, prefix, ".error");
	kv_num(key, session_send_frame(session, frame));
	return TRUE;
}

/**
 * step_done() - The block finished its job: its count goes up, and its control register is read as taken.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE for operands.
 */
static BOOL step_done(void *context, const char *prefix, const char *operands)
{
	(void)context;
	(void)prefix;
	model.done++;
	mmio_write32(model.done & PISP_BATCH_DONE_MASK, model.regs + PISP_REG_BATCH_STATUS);
	mmio_write32(0, model.regs + PISP_REG_CONTROL);
	return operands == NULL;
}

/**
 * step_hang() - The block's job never ends: its status register says that it runs.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: 0 if an abort stops the job, 1 if nothing does
 *
 * Return: FALSE without a number.
 */
static BOOL step_hang(void *context, const char *prefix, const char *operands)
{
	ULONG stuck;
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, &stuck, 1))
		return FALSE;
	model.abortable = stuck == 0;
	mmio_write32(PISP_STATUS_ACTIVE, model.regs + PISP_REG_STATUS);
	return TRUE;
}

/**
 * step_time() - Let time pass.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: us
 *
 * Return: FALSE without a number.
 */
static BOOL step_time(void *context, const char *prefix, const char *operands)
{
	ULONG us;
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, &us, 1))
		return FALSE;
	model.counter = le32(le32(model.counter) + us);
	return TRUE;
}

/**
 * step_service() - engine_service(), as the engine's task calls it.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE for operands.
 */
static BOOL step_service(void *context, const char *prefix, const char *operands)
{
	(void)prefix;
	engine_service(context);
	return operands == NULL;
}

/**
 * step_poll() - Poll the current session until it has nothing more.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Each item is printed as "<type>:<slot or event>:<pts or status>:<flags>".
 *
 * Return: FALSE without a session.
 */
static BOOL step_poll(void *context, const char *prefix, const char *operands)
{
	struct pisp_session *session = current();
	struct VCItem item;
	char key[LOGIC_KEY_TEXT], text[64];
	ULONG count = 0;
	(void)context;
	if (session == NULL || operands != NULL)
		return FALSE;
	while (count < 4u * PISP_FRAMES_MAX && session_poll(session, &item))
	{
		if (item.Type == VCIT_Event)
			snprintf(text, sizeof(text), "event:%lu:%ld:0", item.u.Event.Event, item.u.Event.Status);
		else
		{
			BOOL picture = item.Type == VCIT_Frame;
			struct pisp_frame *frame = (struct pisp_frame *)(void *)item.u.Frame;
			snprintf(text, sizeof(text), "%s:%ld:%ld:%lu", picture ? "picture" : "input", (LONG)(frame - (picture ? session->outputs : session->inputs)),
			         (LONG)item.u.Frame->Pts, item.u.Frame->Flags);
		}
		logic_key(key, prefix, ".item.%lu", count++);
		kv_str(key, text);
	}
	logic_print_number(prefix, ".items", count);
	return TRUE;
}

/**
 * step_release() - Give an output frame back.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: its slot
 *
 * Return: FALSE without a session or a slot.
 */
static BOOL step_release(void *context, const char *prefix, const char *operands)
{
	struct pisp_session *session = current();
	ULONG slot;
	(void)context;
	(void)prefix;
	if (session == NULL || operands == NULL || !logic_numbers(operands, &slot, 1) || slot >= PISP_FRAMES_MAX)
		return FALSE;
	session_release_frame(session, &session->outputs[slot].frame);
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
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (current() == NULL || operands != NULL)
		return FALSE;
	logic_key(key, prefix, ".error");
	kv_num(key, session_flush(current()));
	return TRUE;
}

/**
 * step_attrs() - Give the current session a new output geometry.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: ATTRS_NUMBERS numbers
 *
 * Return: FALSE without a session or the numbers.
 */
static BOOL step_attrs(void *context, const char *prefix, const char *operands)
{
	ULONG n[ATTRS_NUMBERS];
	char key[LOGIC_KEY_TEXT];
	(void)context;
	if (current() == NULL || operands == NULL || !logic_numbers(operands, n, ATTRS_NUMBERS))
		return FALSE;
	struct VCSessionParams changes;
	memset(&changes, 0, sizeof(changes));
	changes.Size = sizeof(changes);
	changes.Changed = VCSPF_OutputGeometry;
	output_params(&changes, n);
	logic_key(key, prefix, ".error");
	kv_num(key, session_set_attrs(current(), &changes));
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

/**
 * print_frames() - Count a side's frames by where they are.
 * @prefix: the step's prefix
 * @name:   the fact's name
 * @slots:  the side's slots
 *
 * Printed as "client/free/queued/busy/ready".
 */
static void print_frames(const char *prefix, const char *name, const struct pisp_frame *slots)
{
	ULONG counts[PISP_FRAME_READY + 1] = {0};
	char text[48];
	for (u32 i = 0; i < PISP_FRAMES_MAX; i++)
		counts[slots[i].state]++;
	snprintf(text, sizeof(text), "%lu/%lu/%lu/%lu/%lu", counts[PISP_FRAME_CLIENT], counts[PISP_FRAME_FREE], counts[PISP_FRAME_QUEUED],
	         counts[PISP_FRAME_BUSY], counts[PISP_FRAME_READY]);
	logic_print_text(prefix, name, text);
}

/**
 * print_job() - What the block was told last: whose job, how many tiles, and where its addresses point.
 * @base:   the library base
 * @prefix: the step's prefix
 *
 * The input's address is given as the frame's slot and the bytes past its
 * start (-1: not a frame's), the output's as bytes past its frame's start.
 */
static void print_job(const struct PispBase *base, const char *prefix)
{
	const struct pisp_running *running = &base->running;
	char key[LOGIC_KEY_TEXT];
	LONG owner = -1;
	for (ULONG i = 0; i < SESSIONS_MAX; i++)
		if (running->session != NULL && model.sessions[i] == running->session)
			owner = (LONG)i;
	logic_key(key, prefix, ".running");
	kv_num(key, owner);
	logic_key(key, prefix, ".control");
	kv_hex(key, mmio_read32(model.regs + PISP_REG_CONTROL));
	if (running->session == NULL)
		return;
	const struct pisp_session *session = running->session;
	u32 in0 = mmio_read32(model.regs + PISP_REG_INPUT_ADDR), in1 = mmio_read32(model.regs + PISP_REG_INPUT_ADDR + PISP_ADDR_PLANE_STEP);
	u32 out = mmio_read32(model.regs + PISP_REG_OUTPUT_ADDR(session->job.branch));
	logic_print_number(prefix, ".job_input", (ULONG)(running->input - session->inputs));
	logic_print_number(prefix, ".job_output", (ULONG)(running->output - session->outputs));
	logic_print_number(prefix, ".input_at", in0 - (u32)running->input->frame.Data);
	logic_print_number(prefix, ".chroma_at", in1 - (u32)running->input->frame.Data);
	logic_print_number(prefix, ".output_at", out - (u32)running->output->frame.Data);
	logic_print_flag(prefix, ".tiles_given", mmio_read32(model.regs + PISP_REG_TILE_ADDR_LO) == (u32)session->tiles);
	logic_print_number(prefix, ".output_size", mmio_read32(model.regs + PISP_REG_OUTPUT(session->job.branch) + PISP_OUTPUT_SIZE));
}

/**
 * print_state() - After each step: the job, the current session's frames, the signals sent, the balance of everything.
 * @context: the library base
 * @prefix:  the step's prefix
 */
static void print_state(const void *context, const char *prefix)
{
	const struct PispBase *base = context;
	const struct pisp_session *session = current();
	const struct LogicCall *calls;
	char key[LOGIC_KEY_TEXT];
	ULONG signals = 0, count = logic_calls(&calls);
	for (ULONG i = 0; i < count; i++)
		if (calls[i].kind == LOGIC_SIGNAL)
			signals |= calls[i].value;
	logic_calls_clear();
	print_job(base, prefix);
	logic_key(key, prefix, ".signals");
	kv_hex(key, signals);
	if (session != NULL)
	{
		print_frames(prefix, ".inputs", session->inputs);
		print_frames(prefix, ".outputs", session->outputs);
		logic_print_flag(prefix, ".failed", session->failed);
	}
	logic_print_number(prefix, ".sessions", base->session_count);
	logic_print_number(prefix, ".jobs", base->jobs);
	logic_print_number(prefix, ".jobs_failed", base->jobs_failed);
	logic_print_number(prefix, ".jobs_late", base->jobs_late);
	logic_print_flag(prefix, ".wedged", base->wedged);
	logic_print_number(prefix, ".interrupts_on", mmio_read32(model.regs + PISP_REG_INTERRUPT_EN));
	logic_print_number(prefix, ".held", logic_dma_held());
	logic_print_number(prefix, ".cache_strays", logic_cache_strays());
	logic_key(key, prefix, ".forbids");
	kv_num(key, logic_forbids());
}

/**
 * reaches() - The model's block reaches the test's RAM, as the base's window says.
 * @start: the memory's start
 * @bytes: its length
 *
 * Return: TRUE inside the RAM block.
 */
static BOOL reaches(ULONG start, ULONG bytes)
{
	return start >= (ULONG)model.ram.mh_Lower && start + bytes <= (ULONG)model.ram.mh_Upper;
}

static const struct LogicStep steps[] = {{"chip", step_chip},       {"open", step_open},   {"use", step_use},         {"in", step_in},
                                         {"out", step_out},         {"send", step_send},   {"done", step_done},       {"time", step_time},
                                         {"service", step_service}, {"poll", step_poll},   {"release", step_release}, {"flush", step_flush},
                                         {"attrs", step_attrs},     {"close", step_close}, {"source", step_source},   {"hang", step_hang}};
static const struct LogicProgram program = {"pispsession", steps, LOGIC_COUNT_OF(steps), print_state};

/**
 * main() - Set the base up as engine_up() leaves it, without task and interrupt, and make each step.
 * @argc: the argument count
 * @argv: the steps
 *
 * The pool is one block of RAM, which is also the one window the block
 * reaches.
 *
 * Return: logic_main()'s.
 */
int main(int argc, char **argv)
{
	static struct PispBase base;
	struct ExecBase *SysBase = logic_exec();
	base.SysBase = SysBase;
	base.clock.count = &model.counter;
	InitSemaphore(&base.lifecycle_lock);
	InitSemaphore(&base.lock);
	_NewMinList(&base.sessions);
	logic_ram_block(&model.ram, RAM_BYTES);
	logic_dma_exec(&(struct LogicDevice){NULL, reaches});
	base.ram.sysBase = SysBase;
	base.ram.count = 1;
	base.ram.regions[0] = (struct dma_mem_region){(ULONG)model.ram.mh_Lower, (ULONG)model.ram.mh_Upper, &model.ram};
	base.pool = dma_pool_create(&base.ram);
	base.block.regs = model.regs;
	base.block.window = (struct dt_dma_window){(u32)model.ram.mh_Lower, (u32)model.ram.mh_Upper, 0};
	base.version = 0x02252701u;
	base.block_found = base.probed = base.block_up = base.engine_running = TRUE;
	return logic_main(&program, &base, argc, argv);
}
