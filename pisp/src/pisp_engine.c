/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_engine.c - runs the jobs of all sessions, one at a time.
 *
 * engine_service() does the work: it checks whether the running job has
 * finished, returns its frames to the session, and starts the next job.  It
 * is called with the library's lock held, from two places:
 *
 * - from a client's task, when it sends a picture or releases a frame.  The
 *   job then starts without a task switch.
 * - from the engine's own task.  The block's interrupt wakes the task at the
 *   end of a job.  A timer also wakes it every WATCH_MS, to detect a job that
 *   never ends.
 */
#include <exec/types.h>
#include <exec/interrupts.h>
#include <dos/dos.h>

#include <cache_ops.h>
#include <driver_task.h>
#include <intserver.h>
#include <iomem.h>
#include <memory.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <pisp_private.h>

#define TASK_PRIORITY 20      /* above applications; the same as videocore.codec's */
#define TASK_STACK 8192u
#define JOB_LIMIT_US 500000u  /* the longest a job may take; the longest one measured took 18 ms */
#define WATCH_MS 250u         /* how often the engine's task checks a running job without an interrupt */
#define SETTLE_POLL_US 100u   /* how often engine_settle() checks the job it waits for */

/* ---- one job -------------------------------------------------------------------------- */

/**
 * jobs_done_count() - Return the block's count of finished jobs.
 * @base: the library base, the block started
 *
 * Return: the count, modulo 256.
 */
static u32 jobs_done_count(const struct PispBase *base)
{
	return mmio_read32((u8 *)base->block.regs + PISP_REG_BATCH_STATUS) & PISP_BATCH_DONE_MASK;
}

/**
 * address_write() - Write the address of one plane to the block's registers.
 * @at:      the register for the low word; the high word follows it
 * @address: the 68k address, which is also the block's; NULL for an unused plane
 */
static void address_write(u8 *at, CONST_APTR address)
{
	mmio_write32_relaxed((u32)address, at);
	mmio_write32_relaxed(0, at + PISP_ADDR_HIGH);
}

/**
 * job_program() - Write a session's job to the block's registers.
 * @base:    the library base, the block idle
 * @session: the session
 *
 * This is only necessary if the registers hold another session's job.  For
 * further pictures of the same session only the addresses change.
 */
static void job_program(struct PispBase *base, struct pisp_session *session)
{
	u8 *regs = base->block.regs;
	const struct pisp_job *job = &session->job;
	for (u32 i = 0; i < job->reg_count; i++)
		mmio_write32_relaxed(job->regs[i].value, regs + job->regs[i].offset);
	address_write(regs + PISP_REG_TILE_ADDR_LO, session->tiles);
	for (u32 plane = 1; plane < PICTURE_PLANES_MAX; plane++)
		address_write(regs + PISP_REG_OUTPUT_ADDR(job->branch) + plane * PISP_ADDR_PLANE_STEP, NULL);
	base->programmed = session;
}

/**
 * job_start() - Start the conversion of a picture.
 * @base:    the library base, the block idle
 * @session: the session
 * @input:   the frame to read
 * @output:  the frame to write to
 *
 * The block accesses memory without the 68k's caches.  The input must therefore
 * be written from the cache to memory first.  The output's cache lines must be
 * written back and invalidated.  Otherwise they could overwrite the picture
 * later, or be read instead of it.  This covers whole rows, so the 68k's own
 * pixels to the left and right of the picture are kept.
 */
static void job_start(struct PispBase *base, struct pisp_session *session, struct pisp_frame *input, struct pisp_frame *output)
{
	struct ExecBase *SysBase = base->SysBase;
	u8 *regs = base->block.regs;
	const struct pisp_plan *plan = &session->plan;
	u8 *source = input->frame.Data;
	u8 *dest = (u8 *)output->frame.Data + plan->dest_offset;
	cache_pre_dma(source, plan->input.size, DMA_ReadFromRAM);
	cache_pre_dma(dest, plan->dest_bytes, 0);
	if (base->programmed != session)
		job_program(base, session);
	for (u32 plane = 0; plane < PICTURE_PLANES_MAX; plane++)
		address_write(regs + PISP_REG_INPUT_ADDR + plane * PISP_ADDR_PLANE_STEP,
		              plane < plan->input.planes ? source + plan->input.offset[plane] : NULL);
	address_write(regs + PISP_REG_OUTPUT_ADDR(session->job.branch), dest);
	base->running = (struct pisp_running){
	    .session = session,
	    .input = input,
	    .output = output,
	    .dropped = FALSE,
	    .done_before = jobs_done_count(base),
	    .started_at = get_time(&base->clock),
	};
	mmio_write32((session->job.tile_count << PISP_CONTROL_TILES_SHIFT) | PISP_CONTROL_COPY | PISP_CONTROL_QUEUE, regs + PISP_REG_CONTROL);
}

/**
 * job_finish() - Return the frames of a job that has ended to their session.
 * @base:     the library base; base->running is the job
 * @finished: TRUE if the picture is in the output frame
 */
static void job_finish(struct PispBase *base, BOOL finished)
{
	struct ExecBase *SysBase = base->SysBase;
	struct pisp_running running = base->running;
	const struct pisp_plan *plan = &running.session->plan;
	u32 took = get_time(&base->clock) - running.started_at;
	base->running.session = NULL;
	base->jobs++;
	base->last_us = took;
	if (took > base->longest_us)
		base->longest_us = took;
	if (!finished)
		base->jobs_failed++;
	cache_post_dma((u8 *)running.output->frame.Data + plan->dest_offset, plan->dest_bytes, 0);
	enum pisp_job_result result = PISP_JOB_FAILED;
	if (finished)
		result = running.dropped ? PISP_JOB_DROPPED : PISP_JOB_DONE;
	session_job_done(running.session, running.input, running.output, result);
}

/**
 * block_wedged() - Give up the block, because it does not stop a job.
 * @base: the library base
 *
 * The block may still write to memory, so it gets no more jobs, and no memory
 * that it was given is freed (session_memory_free()).  All sessions fail and
 * no new one can be opened.  Only a reset ends this state.
 */
static void block_wedged(struct PispBase *base)
{
	Kprintf("[pisp] the block does not stop: not used until the next reset\n");
	base->wedged = TRUE;
	for (struct MinNode *node = base->sessions.mlh_Head; node->mln_Succ != NULL; node = node->mln_Succ)
		session_fail((struct pisp_session *)node, VCERR_TRANSPORT);
}

/**
 * job_abort() - Stop the running job because it takes too long.
 * @base: the library base, a job running
 */
static void job_abort(struct PispBase *base)
{
	Kprintf("[pisp] a job did not finish: stopping it\n");
	base->programmed = NULL;
	if (pisp_hw_stop_job(base))
		mmio_write32(PISP_INTERRUPT_END, (u8 *)base->block.regs + PISP_REG_INTERRUPT_EN);
	else
		block_wedged(base);
}

/**
 * job_check() - Check whether the running job has finished.
 * @base: the library base, a job running
 *
 * The job has finished when the block's count of finished jobs has changed.
 * If it has not changed after JOB_LIMIT_US, there are two cases.  If the block
 * is idle, the job has finished but was not counted: the picture is kept, and
 * the counter jobs_late records it.  Otherwise the job is stopped and its
 * session fails.
 */
static void job_check(struct PispBase *base)
{
	if (jobs_done_count(base) != base->running.done_before)
	{
		job_finish(base, TRUE);
		return;
	}
	if (!time_deadline_passed(get_time(&base->clock), base->running.started_at + JOB_LIMIT_US))
		return;
	const BOOL finished = !pisp_hw_busy(base);
	if (finished)
		base->jobs_late++;
	else
		job_abort(base);
	job_finish(base, finished);
}

/**
 * engine_service() - Check the running job, and start the next one if the block is idle.
 * @base: the library base, its lock held
 *
 * The sessions take turns: a session whose job is started moves to the end of
 * the list.  After a reset has begun, or if the block is wedged, nothing happens.
 */
void engine_service(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (!base->engine_running || base->stopped || base->wedged)
		return;
	if (base->running.session != NULL)
		job_check(base);
	if (base->running.session != NULL || base->wedged)
		return;
	for (struct MinNode *node = base->sessions.mlh_Head; node->mln_Succ != NULL; node = node->mln_Succ)
	{
		struct pisp_session *session = (struct pisp_session *)node;
		struct pisp_frame *input, *output;
		if (!session_take(session, &input, &output))
			continue;
		Remove((struct Node *)node);
		AddTail((struct List *)&base->sessions, (struct Node *)node);
		job_start(base, session, input, output);
		return;
	}
}

/**
 * engine_settle() - Wait until no job of a session is running.
 * @base:    the library base, its lock held
 * @session: the session
 *
 * Used before a session is closed or its geometry changes.  This is a busy wait:
 * a job takes less than 20 ms, and one that does not end is stopped after
 * JOB_LIMIT_US.  After a reset has begun, the job is only forgotten.
 */
void engine_settle(struct PispBase *base, struct pisp_session *session)
{
	while (base->running.session == session && !base->stopped)
	{
		engine_service(base);
		if (base->running.session == session)
			delay_us(&base->clock, SETTLE_POLL_US);
	}
	if (base->running.session == session)
		base->running.session = NULL;
	if (base->programmed == session)
		base->programmed = NULL;
}

/**
 * engine_drop_picture() - Drop the picture of the running job when it is finished.
 * @base:    the library base, its lock held
 * @session: the session that does not want the picture; nothing happens if the job is another session's
 */
void engine_drop_picture(struct PispBase *base, const struct pisp_session *session)
{
	if (base->running.session == session)
		base->running.dropped = TRUE;
}

/* ---- interrupt, task, reset -------------------------------------------------------------- */

static ULONG pisp_interrupt(struct PispBase *base asm("a1")) EMU68_INTSERVER(pisp_interrupt);

/**
 * pisp_interrupt() - Handle the block's interrupt: wake the engine's task.
 * @base: the library base (A1)
 *
 * The interrupt line is level triggered, so the interrupt must be cleared in the
 * block here.
 *
 * Return: 1 if the interrupt came from the block, 0 if not.
 */
static ULONG pisp_interrupt(struct PispBase *base asm("a1"))
{
	struct ExecBase *SysBase = base->SysBase;
	u8 *regs = base->block.regs;
	const u32 pending = mmio_read32(regs + PISP_REG_INTERRUPT_STATUS);
	if (pending == 0)
		return 0;
	mmio_write32(pending, regs + PISP_REG_INTERRUPT_STATUS);
	base->interrupts++;
	Signal(base->task, base->work_signal);
	return 1;
}

/**
 * engine_task() - The engine's task: call engine_service() after an interrupt and every WATCH_MS.
 * @base:   the library base
 * @parent: the task that waits until this one is ready (driver_task.h)
 */
static void engine_task(struct PispBase *base, struct Task *parent)
{
	struct ExecBase *SysBase = base->SysBase;
	struct drv_timer timer;
	BYTE bit = AllocSignal(-1);
	if (bit < 0 || !drv_timer_open(&timer, SysBase))
	{
		if (bit >= 0)
			FreeSignal(bit);
		drv_task_exit(SysBase, &base->task, parent, FALSE);
		return;
	}
	base->work_signal = 1UL << bit;
	base->task = FindTask(NULL);
	Signal(parent, SIGBREAKF_CTRL_F);
	ULONG timer_mask = drv_timer_sigmask(&timer);
	drv_timer_arm_ms(&timer, WATCH_MS);
	for (;;)
	{
		ULONG got = Wait(base->work_signal | timer_mask | SIGBREAKF_CTRL_C);
		if (got & SIGBREAKF_CTRL_C)
			break;
		if (got & timer_mask)
		{
			drv_timer_consume(&timer);
			drv_timer_arm_ms(&timer, WATCH_MS);
		}
		ObtainSemaphore(&base->lock);
		engine_service(base);
		ReleaseSemaphore(&base->lock);
	}
	drv_timer_cancel(&timer);
	drv_timer_close(&timer);
	FreeSignal(bit);
	/* The parent may have ended long ago, so this task signals itself.  drv_task_join() checks base->task. */
	drv_task_exit(SysBase, &base->task, FindTask(NULL), TRUE);
}

/**
 * engine_reset() - Stop the block because the Amiga is being reset.
 * @user: the library base
 *
 * The reset guard calls this from an interrupt or from the task that resets the
 * machine.  A job that kept running would write into memory that the restarted
 * system uses for something else.
 */
static void engine_reset(APTR user)
{
	struct PispBase *base = user;
	base->stopped = TRUE;
	(void)pisp_hw_stop_job(base);
}

/* ---- start and stop ----------------------------------------------------------------------- */

/**
 * engine_parts_down() - Undo what engine_up() has done so far.
 * @base: the library base, its lock held, the block's interrupts off
 *
 * The lock is released while the engine's task ends, because the task may be
 * waiting for it.
 */
static void engine_parts_down(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (base->int_added)
		int_line_rem_server(&base->int_service, &base->int_line, &base->int_server);
	base->int_added = FALSE;
	int_service_close(SysBase, &base->int_service);
	ReleaseSemaphore(&base->lock);
	drv_task_join(SysBase, &base->task);
	ObtainSemaphore(&base->lock);
	if (base->pool != NULL)
		dma_pool_delete(base->pool);
	base->pool = NULL;
	pisp_hw_down(base);
}

/**
 * interrupt_add() - Install the interrupt server for the block's interrupt.
 * @base: the library base, the engine's task running
 *
 * Return: TRUE with the server installed.
 */
static BOOL interrupt_add(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	base->int_server.is_Node.ln_Type = NT_INTERRUPT;
	base->int_server.is_Node.ln_Name = (char *)LIBRARY_NAME;
	base->int_server.is_Data = base;
	base->int_server.is_Code = (VOID (*)())pisp_interrupt;
	base->int_added = int_service_open(SysBase, &base->int_service) &&
	                  int_line_resolve(&base->int_service, base->DeviceTreeBase, &base->block.interrupt, &base->int_line) == INTERR_OK &&
	                  int_line_add_server(&base->int_service, &base->int_line, &base->int_server) == INTERR_OK;
	return base->int_added;
}

/**
 * engine_up() - Start the block and the engine, for the first session.
 * @base: the library base, lifecycle_lock and lock held
 *
 * Return: 0 if the engine is running; pisp_hw_up()'s error; VCERR_NOMEM
 * without the memory pool or the task; VCERR_TRANSPORT without the interrupt,
 * or if the block is wedged.
 */
LONG engine_up(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (base->wedged)
		return VCERR_TRANSPORT;
	if (base->engine_running)
		return 0;
	LONG error = pisp_hw_up(base);
	if (error != 0)
		return error;
	base->pool = dma_pool_create(&base->ram);
	if (base->pool == NULL || drv_task_spawn(SysBase, base, (APTR)engine_task, LIBRARY_NAME, TASK_STACK, TASK_PRIORITY) != 0)
	{
		engine_parts_down(base);
		return VCERR_NOMEM;
	}
	if (!interrupt_add(base))
	{
		Kprintf("[pisp] the interrupt cannot be used\n");
		engine_parts_down(base);
		return VCERR_TRANSPORT;
	}
	base->reset_guarded = reset_guard_install(&base->reset_guard, SysBase, engine_reset, base, (CONST_STRPTR)LIBRARY_NAME);
	base->running.session = NULL;
	base->programmed = NULL;
	base->engine_running = TRUE;
	mmio_write32(PISP_INTERRUPT_END, (u8 *)base->block.regs + PISP_REG_INTERRUPT_EN);
	return 0;
}

/**
 * engine_down() - Stop the engine and the block, when nobody uses them any more.
 * @base: the library base, lifecycle_lock and lock held, no session open
 *
 * Nothing is stopped in three cases.  After a reset has begun, the block is
 * stopped already.  If the block is wedged, it may still write to the pool's
 * memory.  If another program has patched ColdReboot() since, the reset guard
 * cannot be removed; it may still call engine_reset(), which needs the
 * block's clock to be on.
 */
void engine_down(struct PispBase *base)
{
	if (!base->engine_running || base->stopped || base->wedged)
		return;
	if (base->reset_guarded && !reset_guard_remove(&base->reset_guard))
		return;
	base->reset_guarded = FALSE;
	base->engine_running = FALSE;
	mmio_write32(0, (u8 *)base->block.regs + PISP_REG_INTERRUPT_EN);
	engine_parts_down(base);
}
