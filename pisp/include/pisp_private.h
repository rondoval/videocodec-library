/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_private.h - what the source files of pisp.codec share
 * (docs/architecture.md, "pisp.codec"; pisp_regs.h explains the terms):
 *
 *   pisp_lib.c      the library: init, open, close, expunge
 *   pisp_backend.c  the entry points of the backend ABI
 *   pisp_codecs.c   the codec table
 *   pisp_session.c  the sessions and their frames
 *   pisp_plan.c     a session's geometry, and the request for its job
 *   pisp_engine.c   runs the jobs of all sessions
 *   pisp_hw.c       finds, starts and stops the hardware block
 *   job_*.c         the job builder (pisp_job.h)
 */
#ifndef PISP_PRIVATE_H
#define PISP_PRIVATE_H

#include <exec/libraries.h>
#include <exec/lists.h>
#include <exec/semaphores.h>
#include <exec/tasks.h>

#include <bits.h>
#include <debug.h>
#include <devtree.h>
#include <dma_mem.h>
#include <drv_timer.h>
#include <hw_claim.h>
#include <intline.h>
#include <libraries/videocodec_backend.h>
#include <picture_layout.h>
#include <reset_guard.h>
#include <timing.h>
#include <types.h>

#include <pisp_job.h>
#include <pisp_regs.h>

#if defined(__INTELLISENSE__)
#define asm(x)
#define __attribute__(x)
#endif

/* These are overridden by cmake */
#ifndef LIBRARY_NAME
#define LIBRARY_NAME "pisp.codec"
#endif
/* The version comes from CMake (the component's one version, root CMakeLists.txt); an editor's parser gets placeholders. */
#if !defined(LIBRARY_VERSION) || !defined(LIBRARY_REVISION) || !defined(LIBRARY_IDSTRING)
#ifdef __INTELLISENSE__
#ifndef LIBRARY_VERSION
#define LIBRARY_VERSION 0
#endif
#ifndef LIBRARY_REVISION
#define LIBRARY_REVISION 0
#endif
#ifndef LIBRARY_IDSTRING
#define LIBRARY_IDSTRING "pisp.codec"
#endif
#else
#error "LIBRARY_VERSION, LIBRARY_REVISION and LIBRARY_IDSTRING are set by CMake"
#endif
#endif
#ifndef LIBRARY_PRIORITY
#define LIBRARY_PRIORITY 0
#endif

#define PISP_FRAMES_MAX 32u /* the most frames of one side of a session: videocodec.library imports up to 32 of a decoder's */
#define PISP_EVENTS_MAX 8u  /* events kept for the client's poll */

/*
 * The largest picture the codec table names, read or written.  The block
 * itself can do more.  This is the largest picture of the Pi 5's H.265
 * decoder, and what was tested.
 */
#define PISP_MAX_WIDTH 4096u
#define PISP_MAX_HEIGHT 2304u

/* The hardware block, as the device tree describes it (pisp_locate()) */
struct pisp_block
{
	APTR regs;                 /* its registers */
	BOOL has_iommu;            /* the block's memory accesses go through an IOMMU */
	APTR iommu;                /* the registers of that IOMMU */
	u32 clock_id;              /* the number the firmware uses for the block's clock */
	struct dt_interrupt interrupt;
	struct dt_dma_window window; /* the memory it can access, at the 68k's own addresses */
	char name[HW_CLAIM_NAME_MAX]; /* the name of its node, under which a driver claims it */
};

/* The state of a frame, which also says who may use it */
enum pisp_frame_state
{
	PISP_FRAME_UNUSED, /* the slot holds no frame */
	PISP_FRAME_CLIENT, /* the client has the frame */
	PISP_FRAME_FREE,   /* an output frame that can be filled */
	PISP_FRAME_QUEUED, /* an input frame that was sent and waits for its conversion */
	PISP_FRAME_BUSY,   /* the running job uses the frame */
	PISP_FRAME_READY,  /* a converted output frame, or an input frame no longer needed; the next poll returns it */
};

/* A frame.  The part that the client uses must come first. */
struct pisp_frame
{
	struct VCFrame frame;
	struct MinNode node; /* links the frame into the session's list for its state; not used while CLIENT or BUSY */
	struct pisp_session *session;
	UBYTE state;         /* enum pisp_frame_state */
	UBYTE side;          /* VCS_Input or VCS_Output */
	BOOL owned;          /* the backend allocated the memory */
	BOOL retired;        /* an output frame from before a geometry change: freed when the client releases it */
};

/* A session's geometry, worked out once from its parameters */
struct pisp_plan
{
	ULONG in_format;          /* VCF_* */
	struct vc_geometry input; /* the layout of an input frame */
	u32 in_align;             /* required alignment of an input frame's address, in bytes */
	struct VCRect source;     /* the part of the input to convert */
	ULONG out_format;         /* VCF_* */
	u32 out_height;           /* rows of an output frame */
	u32 out_pitch;            /* bytes per row of an output frame */
	u32 out_bytes;            /* bytes of an output frame */
	u32 out_pixel_bytes;      /* bytes per pixel of an output frame */
	struct VCRect dest;       /* where the picture goes in an output frame */
	u32 dest_offset;          /* bytes from the start of a frame to the picture's first pixel */
	u32 dest_bytes;           /* bytes from there to the end of the picture's last row */
};

/* A converter session */
struct pisp_session
{
	struct MinNode node; /* links the session into the library base's list */
	struct PispBase *base;
	struct VCSessionParams params;
	struct pisp_plan plan;
	struct pisp_job job;     /* the job for one picture of this geometry */
	struct pisp_tile *tiles; /* its tile records, in memory the block can access */
	struct pisp_frame inputs[PISP_FRAMES_MAX];
	BOOL inputs_imported;    /* the client imported input frames, so the backend makes none */
	struct pisp_frame outputs[PISP_FRAMES_MAX];
	BOOL outputs_imported;   /* the client imports the output frames, so the backend makes none */
	struct MinList queued;   /* input frames waiting for conversion, oldest first */
	struct MinList free;     /* output frames that can be filled */
	struct MinList ready;    /* converted output frames, oldest first */
	struct MinList returned; /* input frames no longer needed */
	struct VCEvent events[PISP_EVENTS_MAX]; /* a ring buffer; event_head is the oldest */
	u32 event_head, event_count;
	BOOL started; /* a frame was sent: no more input frames can be imported */
	BOOL polled;  /* the client has polled: the backend's own input frames exist, unless the client imported some */
	BOOL failed;  /* VCEV_Error was queued: the session can only be closed */
};

/* How a job ended */
enum pisp_job_result
{
	PISP_JOB_DONE,    /* the picture is in the output frame */
	PISP_JOB_DROPPED, /* the same, but a flush came in between: the client does not want the picture */
	PISP_JOB_FAILED,  /* the block did not finish the job */
};

/* The running job */
struct pisp_running
{
	struct pisp_session *session; /* NULL if no job is running */
	struct pisp_frame *input, *output;
	BOOL dropped;    /* a flush came after the start: the picture is not wanted */
	u32 done_before; /* the block's count of finished jobs before the start */
	u32 started_at;  /* get_time() at the start */
};

/*
 * The library base.
 *
 * There are two locks.  A task that needs both obtains lifecycle_lock first.
 *
 *   lifecycle_lock  held while the block and the engine are started or stopped
 *   lock            protects the block's registers and, unless a comment says
 *                   otherwise, all fields after the locks
 */
struct PispBase
{
	struct Library lib;
	ULONG segList;

	/* ---- set by LibInit(), constant afterwards ---- */

	struct ExecBase *SysBase;
	APTR DeviceTreeBase;
	struct clock clock;       /* the clock for all time stamps and delays */
	BOOL block_found;         /* the device tree describes the block completely, and this Emu68 can run the driver */
	struct pisp_block block;  /* that description */
	struct dma_mem_ctx ram;   /* the RAM that the block can access */

	/* ---- the locks ---- */

	struct SignalSemaphore lifecycle_lock;
	struct SignalSemaphore lock;

	/* ---- the hardware block (pisp_hw.c) ---- */

	BOOL probed;              /* the block was started once to read its version */
	u32 version;              /* its version register; 0 if not read yet, or if the block cannot be used */
	BOOL block_up;            /* the block is claimed and its clock is on */
	struct hw_claim claim;    /* keeps other drivers from using the block */
	APTR MailboxBase;         /* mailbox.resource, for the clock */
	u32 clock_rate_found;     /* the clock's rate before the start, restored at the stop */
	u32 clock_state_found;    /* the same for its state */

	/* ---- the engine (pisp_engine.c) ---- */

	BOOL engine_running;      /* everything in this section is set up, and the block is started */
	struct dma_pool *pool;    /* memory for frames and tile records, from ram */
	struct Task *task;        /* the engine's task (driver_task.h) */
	ULONG work_signal;        /* the signal that makes the task call engine_service() */
	struct int_service int_service;
	struct int_line int_line; /* the block's interrupt */
	struct Interrupt int_server;
	BOOL int_added;           /* int_server is installed */

	/* ---- the running job (pisp_engine.c) ---- */

	struct pisp_running running;
	struct pisp_session *programmed; /* the session whose job is in the block's registers */
	BOOL wedged;              /* the block did not stop a job: it may still write to memory, and is not used again */

	/* ---- a reset of the Amiga (pisp_engine.c) ---- */

	struct reset_guard reset_guard;
	BOOL reset_guarded;       /* reset_guard is installed */
	volatile BOOL stopped;    /* a reset has begun: the block stays stopped.  Set without the lock */

	/* ---- the sessions (pisp_session.c) ---- */

	struct MinList sessions;
	u32 session_count;        /* the expunge reads it without the lock */

	/* ---- counters for VCB_GetInfo() ---- */

	u32 jobs;                 /* jobs that have ended */
	u32 jobs_failed;          /* those that the block did not finish */
	u32 jobs_late;            /* those whose end was only noticed at the time limit */
	u32 interrupts;           /* counted by the interrupt server, without the lock */
	u32 last_us, longest_us;  /* the duration of the last job and of the longest one */
};

/* pisp_hw.c */
BOOL pisp_locate(struct ExecBase *SysBase, APTR DeviceTreeBase, struct dma_mem_ctx *ram, struct pisp_block *block);
LONG pisp_hw_up(struct PispBase *base);
void pisp_hw_down(struct PispBase *base);
BOOL pisp_hw_reaches(const struct pisp_block *block, CONST_APTR address, u32 bytes);
BOOL pisp_hw_busy(const struct PispBase *base);
BOOL pisp_hw_stop_job(struct PispBase *base);
void pisp_probe(struct PispBase *base);

/* pisp_engine.c */
LONG engine_up(struct PispBase *base);
void engine_down(struct PispBase *base);
void engine_service(struct PispBase *base);
void engine_settle(struct PispBase *base, struct pisp_session *session);
void engine_drop_picture(struct PispBase *base, const struct pisp_session *session);

/* pisp_codecs.c */
ULONG codec_count(struct PispBase *base);
LONG codec_query(struct PispBase *base, ULONG index, struct VCCodecInfo *info);

/* pisp_plan.c */
LONG plan_make(const struct VCSessionParams *params, u32 version, struct pisp_plan *plan, struct pisp_job *job,
               struct pisp_tile *tiles);

/* pisp_session.c */
struct pisp_session *session_open(struct PispBase *base, const struct VCSessionParams *params, LONG *error);
struct pisp_session *session_lookup(struct PispBase *base, APTR handle);
void session_close(struct pisp_session *session);
struct VCFrame *session_import_frame(struct pisp_session *session, ULONG side, APTR data);
LONG session_send_frame(struct pisp_session *session, struct VCFrame *frame);
BOOL session_take(struct pisp_session *session, struct pisp_frame **input, struct pisp_frame **output);
BOOL session_poll(struct pisp_session *session, struct VCItem *item);
void session_release_frame(struct pisp_session *session, struct VCFrame *frame);
LONG session_flush(struct pisp_session *session);
LONG session_set_attrs(struct pisp_session *session, const struct VCSessionParams *changes);
void session_job_done(struct pisp_session *session, struct pisp_frame *input, struct pisp_frame *output, enum pisp_job_result result);
void session_fail(struct pisp_session *session, LONG error);

/* pisp_backend.c: the backend ABI */
LONG VCB_GetInfo(struct VCInfo *info asm("a0"), struct PispBase *base asm("a6"));
LONG VCB_QueryCodec(ULONG index asm("d0"), struct VCCodecInfo *info asm("a0"), struct PispBase *base asm("a6"));
APTR VCB_OpenSession(struct VCSessionParams *params asm("a0"), LONG *error asm("a1"), struct PispBase *base asm("a6"));
VOID VCB_CloseSession(APTR handle asm("a0"), struct PispBase *base asm("a6"));
struct VCPacket *VCB_ImportPacket(APTR handle asm("a0"), ULONG side asm("d0"), APTR data asm("a1"), ULONG capacity asm("d1"),
                                  struct PispBase *base asm("a6"));
struct VCFrame *VCB_ImportFrame(APTR handle asm("a0"), ULONG side asm("d0"), APTR data asm("a1"), struct PispBase *base asm("a6"));
LONG VCB_SendPacket(APTR handle asm("a0"), struct VCPacket *packet asm("a1"), struct PispBase *base asm("a6"));
LONG VCB_SendFrame(APTR handle asm("a0"), struct VCFrame *frame asm("a1"), struct PispBase *base asm("a6"));
LONG VCB_Poll(APTR handle asm("a0"), struct VCItem *item asm("a1"), struct PispBase *base asm("a6"));
VOID VCB_ReleaseFrame(APTR handle asm("a0"), struct VCFrame *frame asm("a1"), struct PispBase *base asm("a6"));
VOID VCB_ReleasePacket(APTR handle asm("a0"), struct VCPacket *packet asm("a1"), struct PispBase *base asm("a6"));
LONG VCB_Flush(APTR handle asm("a0"), struct PispBase *base asm("a6"));
LONG VCB_SetAttrs(APTR handle asm("a0"), struct VCSessionParams *params asm("a1"), struct PispBase *base asm("a6"));
LONG VCB_Image(struct VCImageParams *params asm("a0"), struct PispBase *base asm("a6"));
VOID VCB_Idle(struct PispBase *base asm("a6"));
struct VCFrame *VCB_OutputFrame(APTR handle asm("a0"), ULONG index asm("d0"), struct PispBase *base asm("a6"));

#endif /* PISP_PRIVATE_H */
