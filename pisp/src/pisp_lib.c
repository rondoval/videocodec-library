/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_lib.c - the library: what its init makes, and when it may be expunged.
 *
 * The skeleton every backend shares (the resident structure, open, close,
 * expunge, the function table) is backend_lib.h, included at the end.
 *
 * The library is a videocodec backend: its function table is the backend
 * ABI (videocodec_backend.sfd).  The init only reads the device tree.  The
 * block is started briefly when the codec table is first read, to learn its
 * version.  Otherwise it runs from the first session until VCB_Idle(), so an
 * unused library has no clock switched on, no claim and no task.
 */
#include <devtree.h>
#include <minlist.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <pisp_private.h>

#define BACKEND_BASE struct PispBase

/**
 * backend_init() - The backend's part of the library's init: the clock, and where the block is.
 * @base: the library base, cleared, its lib, segList and SysBase set
 *
 * The library can also be opened on a machine without the block; its codec table
 * is then empty.  Without a clock for delays and time limits it cannot work, so
 * the init fails.
 *
 * Return: TRUE, FALSE without a clock in the device tree.
 */
static BOOL backend_init(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	base->DeviceTreeBase = OpenResource((CONST_STRPTR) "devicetree.resource");
	if (base->DeviceTreeBase == NULL || !CDT_GetClock(base->DeviceTreeBase, &base->clock))
	{
		Kprintf("[pisp] no clock in the device tree\n");
		return FALSE;
	}
	dma_mem_init(&base->ram, SysBase);
	base->block_found = pisp_locate(SysBase, base->DeviceTreeBase, &base->ram, &base->block);
	InitSemaphore(&base->lifecycle_lock);
	InitSemaphore(&base->lock);
	_NewMinList(&base->sessions);
	return TRUE;
}

/**
 * backend_in_use() - Whether an expunge has to wait, though nobody has the library open.
 * @base: the library base
 *
 * VCB_Idle() stops the engine.  That can mean waiting for the engine's
 * task, which an expunge must not do.
 *
 * Return: TRUE while a session exists or the engine is running.
 */
static BOOL backend_in_use(struct PispBase *base)
{
	return base->session_count > 0 || base->engine_running || base->block_up;
}

/**
 * backend_cleanup() - Nothing: the init made nothing that has to be given back.
 * @base: the library base
 */
static void backend_cleanup(struct PispBase *base)
{
	(void)base;
}

#include <backend_lib.h>
