/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * videocore_lib.c - the library: what its init makes, and when it may be expunged.
 *
 * The skeleton every backend shares (the resident structure, open, close,
 * expunge, the function table) is backend_lib.h, included at the end.
 *
 * The library is a videocodec backend: its function table is the backend
 * ABI (videocodec_backend.sfd).  Nothing touches the VPU here: vchiq.device
 * is opened with the first session or image call and closed at VCB_Idle(),
 * the frontend's last close (mmal_client.c, videocore_link.c), so a library
 * nobody has open holds no service and no task.  The DMA pool and the
 * scratch, made at the first service open, stay until the expunge.
 */
#include <devtree.h>
#include <minlist.h>

#include <videocore_private.h>
#include <videocore_session.h>

/* The perf slots' names, as enum videocore_perf_slot orders them (profile tier) */
static const char *const perf_names[VCPERF_SLOT_COUNT] = {"rx_parked", "rx_payload", "out_vpu",    "out_client", "in_vpu",
                                                           "poll",      "img_call",   "img_open",   "img_wait",   "img_close",
                                                           "mmal_open", "mmal_close", "component",  "destroy",    "import",
                                                           "release"};

#define BACKEND_BASE struct VideoCoreBase

/**
 * backend_init() - The backend's part of the library's init: clock, VPU looked for, locks, timings, the MMAL client's
 * state, no sessions.
 * @base: the library base, cleared, its lib, segList and SysBase set
 *
 * Without a clock no wait would end, so the library does not open.
 *
 * Return: TRUE, FALSE without a clock in the device tree.
 */
static BOOL backend_init(struct VideoCoreBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	APTR DeviceTreeBase = OpenResource((CONST_STRPTR) "devicetree.resource");
	if (DeviceTreeBase == NULL || !CDT_GetClock(DeviceTreeBase, &base->clock))
	{
		Kprintf("[videocore] no clock in the device tree\n");
		return FALSE;
	}
	base->vpu_usable = vpu_usable(SysBase, DeviceTreeBase);
	InitSemaphore(&base->mmal_lock);
	InitSemaphore(&base->session_lock);
	InitSemaphore(&base->image_lock);
	drv_waitq_init(&base->waitq);
	base->perf = (struct perf){&base->clock, "videocore", perf_names, base->perf_slots, VCPERF_SLOT_COUNT};
	mmal_init(base);
	sessions_init(base);
	return TRUE;
}

/**
 * backend_in_use() - Whether an expunge has to wait, though nobody has the library open.
 * @base: the library base
 *
 * mmal_idle() (VCB_Idle(), the frontend's last close) closed the link;
 * while it is open the expunge waits.
 *
 * Return: TRUE while a session or component is left, a close left the
 * receive task waiting for requests the device still holds
 * (mmal_expunge()), or a later patch of ColdReboot() keeps the reset guard
 * in place.
 */
static BOOL backend_in_use(struct VideoCoreBase *base)
{
	return base->session_count > 0 || !mmal_expunge(base) || (base->reset_guarded && !reset_guard_remove(&base->reset_guard));
}

/**
 * backend_cleanup() - Give back what the MMAL client and the wait queue hold, before the base goes.
 * @base: the library base
 */
static void backend_cleanup(struct VideoCoreBase *base)
{
	mmal_shutdown(base);
	drv_waitq_cleanup(&base->waitq, base->SysBase);
}

#include <backend_lib.h>
