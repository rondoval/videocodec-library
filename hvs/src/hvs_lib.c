/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hvs_lib.c - the library: what its init makes, and when it may be expunged.
 *
 * The skeleton every backend shares (the resident structure, open, close,
 * expunge, the function table) is backend_lib.h, included at the end.
 *
 * The library is a videocodec backend: its function table is the backend
 * ABI (videocodec_backend.sfd).  The init looks for videoplane.resource,
 * which VideoCore.card adds where it can lend planes of the display; without
 * it the codec table is empty.
 */
#include <minlist.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#include <proto/videoplane.h>
#endif

#include <hvs_private.h>

#define BACKEND_BASE struct HvsBase

/**
 * backend_init() - The backend's part of the library's init: look for the display's planes.
 * @base: the library base, cleared, its lib, segList and SysBase set
 *
 * The library can also be opened on a machine without videoplane.resource
 * (another graphics card, an older VideoCore.card, a board whose display the
 * card cannot program this way); its codec table is then empty.
 *
 * Return: TRUE.
 */
static BOOL backend_init(struct HvsBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	base->VideoPlaneBase = OpenResource((CONST_STRPTR)VIDEOPLANE_NAME);
	if (base->VideoPlaneBase != NULL)
	{
		APTR VideoPlaneBase = base->VideoPlaneBase;
		VP_Query(&base->display, sizeof(base->display));
	}
	InitSemaphore(&base->lock);
	_NewMinList(&base->sessions);
	return TRUE;
}

/**
 * backend_in_use() - Whether an expunge has to wait, though nobody has the library open.
 * @base: the library base
 *
 * Return: TRUE while a session exists, or VCB_Idle() has not yet given back what the sessions used.
 */
static BOOL backend_in_use(struct HvsBase *base)
{
	return base->session_count > 0 || base->P96Base != NULL || base->pool != NULL;
}

/**
 * backend_cleanup() - Nothing: the init made nothing that has to be given back.
 * @base: the library base
 */
static void backend_cleanup(struct HvsBase *base)
{
	(void)base;
}

#include <backend_lib.h>
