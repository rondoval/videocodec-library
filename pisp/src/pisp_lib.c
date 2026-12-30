/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_lib.c - resident, library init/open/close/expunge.
 *
 * The library is a videocodec backend: its function table is the backend
 * ABI (videocodec_backend.sfd).  The init only reads the device tree.  The
 * block is started briefly when the codec table is first read, to learn its
 * version.  Otherwise it runs from the first session until VCB_Idle(), so an
 * unused library has no clock switched on, no claim and no task.
 */
#include <exec/memory.h>
#include <exec/resident.h>

#include <devtree.h>
#include <minlist.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <pisp_private.h>

LONG __attribute__((used, section(".text.entry"))) doNotExecute(void);

/**
 * doNotExecute() - Return at once if the file is run as a program.
 *
 * Return: -1.
 */
LONG __attribute__((used, section(".text.entry"))) doNotExecute(void)
{
	return -1;
}

extern const UBYTE endOfCode;
static const char libraryName[] = LIBRARY_NAME;
static const char libraryIdString[] = LIBRARY_IDSTRING;
static const APTR initTable[4];

const struct Resident pispResident __attribute__((used, section(".text.modhdr"))) = {
    RTC_MATCHWORD,
    (struct Resident *)&pispResident,
    (APTR)&endOfCode,
    RTF_AUTOINIT,
    LIBRARY_VERSION,
    NT_LIBRARY,
    LIBRARY_PRIORITY,
    (APTR)&libraryName,
    (APTR)&libraryIdString,
    (APTR)initTable,
};

/**
 * base_free() - Free the memory of the library base.
 * @base: the library base, not in Exec's library list
 */
static void base_free(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	ULONG size = (ULONG)base->lib.lib_NegSize + base->lib.lib_PosSize;
	FreeMem((APTR)((ULONG)base - base->lib.lib_NegSize), size);
}

/**
 * LibExpunge() - Remove the library from memory if nothing uses it.
 * @base: the library base (A6)
 *
 * The expunge is delayed while the library is open, a session exists or the
 * engine is running.  VCB_Idle() stops the engine.  That can mean waiting for
 * the engine's task, which an expunge must not do.
 *
 * Return: the segment list to unload, or 0 if the expunge is delayed.
 */
static ULONG LibExpunge(struct PispBase *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ULONG segList = base->segList;
	if (base->lib.lib_OpenCnt > 0 || base->session_count > 0 || base->engine_running || base->block_up)
	{
		base->lib.lib_Flags |= LIBF_DELEXP;
		return 0;
	}
	Forbid();
	Remove((struct Node *)base);
	Permit();
	base_free(base);
	return segList;
}

/**
 * LibInit() - Initialise the library base.
 * @lib:     the library base (D0), cleared by MakeLibrary()
 * @seglist: the segment list (A0)
 * @SysBase: exec (A6)
 *
 * The library can also be opened on a machine without the block; its codec table
 * is then empty.  Without a clock for delays and time limits it cannot work, so
 * the init fails.
 *
 * Return: the library base, or NULL.
 */
static struct Library *LibInit(struct Library *lib asm("d0"), ULONG seglist asm("a0"), struct ExecBase *SysBase asm("a6"))
{
	struct PispBase *base = (struct PispBase *)lib;
	base->segList = seglist;
	base->SysBase = SysBase;
	base->lib.lib_Revision = (UWORD)LIBRARY_REVISION;
	base->DeviceTreeBase = OpenResource((CONST_STRPTR) "devicetree.resource");
	if (base->DeviceTreeBase == NULL || !CDT_GetClock(base->DeviceTreeBase, &base->clock))
	{
		Kprintf("[pisp] no clock in the device tree\n");
		base_free(base);
		return NULL;
	}
	dma_mem_init(&base->ram, SysBase);
	base->block_found = pisp_locate(SysBase, base->DeviceTreeBase, &base->ram, &base->block);
	InitSemaphore(&base->lifecycle_lock);
	InitSemaphore(&base->lock);
	_NewMinList(&base->sessions);
	return lib;
}

/**
 * LibOpen() - Open the library, and cancel a delayed expunge.
 * @version: the requested version (D0); not used, as the frontend checks the ABI version
 * @base:    the library base (A6)
 *
 * Return: the library base.
 */
static struct PispBase *LibOpen(ULONG version asm("d0"), struct PispBase *base asm("a6"))
{
	(void)version;
	base->lib.lib_OpenCnt++;
	base->lib.lib_Flags &= (UBYTE)~LIBF_DELEXP;
	return base;
}

/**
 * LibClose() - Close the library, and run a delayed expunge after the last close.
 * @base: the library base (A6)
 *
 * Return: the segment list if the library was removed, otherwise 0.
 */
static ULONG LibClose(struct PispBase *base asm("a6"))
{
	base->lib.lib_OpenCnt--;
	if (base->lib.lib_OpenCnt == 0 && (base->lib.lib_Flags & LIBF_DELEXP))
		return LibExpunge(base);
	return 0;
}

/**
 * LibNull() - The reserved library vector.
 *
 * Return: 0.
 */
static ULONG LibNull(void)
{
	return 0;
}

static const APTR funcTable[] = {
    (APTR)LibOpen,
    (APTR)LibClose,
    (APTR)LibExpunge,
    (APTR)LibNull,
    (APTR)VCB_GetInfo,
    (APTR)VCB_QueryCodec,
    (APTR)VCB_OpenSession,
    (APTR)VCB_CloseSession,
    (APTR)VCB_ImportPacket,
    (APTR)VCB_ImportFrame,
    (APTR)VCB_SendPacket,
    (APTR)VCB_SendFrame,
    (APTR)VCB_Poll,
    (APTR)VCB_ReleaseFrame,
    (APTR)VCB_ReleasePacket,
    (APTR)VCB_Flush,
    (APTR)VCB_SetAttrs,
    (APTR)VCB_Image,
    (APTR)VCB_Idle,
    (APTR)VCB_OutputFrame,
    (APTR)-1,
};

static const APTR initTable[4] = {
    (APTR)sizeof(struct PispBase),
    (APTR)funcTable,
    NULL,
    (APTR)LibInit,
};
