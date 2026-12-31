/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * backend_lib.h - the library skeleton every backend has: the resident
 * structure, open, close and expunge, and the function table of the backend
 * ABI (videocodec/sfd/videocodec_backend.sfd).
 *
 * This header holds code.  Each backend's <name>_lib.c includes it once, at
 * its end, after it has defined what differs:
 *
 *     #define BACKEND_BASE struct PispBase
 *         the library base.  It begins with: struct Library lib;
 *         ULONG segList; struct ExecBase *SysBase;
 *     static BOOL backend_init(BACKEND_BASE *base);
 *         the rest of the init, lib, segList and SysBase set.  FALSE: the
 *         library does not open, and its base is freed.
 *     static BOOL backend_in_use(BACKEND_BASE *base);
 *         asked at an expunge of a library nobody has open: TRUE delays it
 *         (a session is left, VCB_Idle() has not yet given everything back).
 *     static void backend_cleanup(BACKEND_BASE *base);
 *         the last call before the base goes: what the init made.
 *
 * and with the backend's private header included, for LIBRARY_NAME,
 * LIBRARY_IDSTRING, LIBRARY_VERSION, LIBRARY_REVISION, LIBRARY_PRIORITY and
 * the prototypes of its VCB_*() functions.
 */
#ifndef BACKEND_LIB_H
#define BACKEND_LIB_H

#include <exec/memory.h>
#include <exec/resident.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

LONG __attribute__((used, section(".text.entry"))) doNotExecute(void);

/**
 * doNotExecute() - The file's first code: run as a program, it returns at once.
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

const struct Resident backendResident __attribute__((used, section(".text.modhdr"))) = {
    RTC_MATCHWORD,
    (struct Resident *)&backendResident,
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
 * base_free() - Give the library base's memory back.
 * @base: the library base, off Exec's list or never on it
 */
static void base_free(BACKEND_BASE *base)
{
	struct ExecBase *SysBase = base->SysBase;
	ULONG size = (ULONG)base->lib.lib_NegSize + base->lib.lib_PosSize;
	FreeMem((APTR)((ULONG)base - base->lib.lib_NegSize), size);
}

/**
 * LibExpunge() - Remove the library from memory once nothing uses it.
 * @base: the library base (A6)
 *
 * Delayed while the library is open, and while the backend says it is in
 * use (backend_in_use()).
 *
 * Return: the segment list to unload, or 0 if the expunge is delayed.
 */
static ULONG LibExpunge(BACKEND_BASE *base asm("a6"))
{
	struct ExecBase *SysBase = base->SysBase;
	ULONG segList = base->segList;
	if (base->lib.lib_OpenCnt > 0 || backend_in_use(base))
	{
		base->lib.lib_Flags |= LIBF_DELEXP;
		return 0;
	}
	backend_cleanup(base);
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
 * Return: the library base; NULL when the backend's init failed (backend_init()), the base's memory given back.
 */
static struct Library *LibInit(struct Library *lib asm("d0"), ULONG seglist asm("a0"), struct ExecBase *SysBase asm("a6"))
{
	BACKEND_BASE *base = (BACKEND_BASE *)lib;
	base->segList = seglist;
	base->SysBase = SysBase;
	base->lib.lib_Revision = (UWORD)LIBRARY_REVISION;
	if (backend_init(base))
		return lib;
	base_free(base);
	return NULL;
}

/**
 * LibOpen() - Open the library, and cancel a delayed expunge.
 * @version: the requested version (D0); not used, as the frontend checks the ABI version
 * @base:    the library base (A6)
 *
 * Return: the library base.
 */
static BACKEND_BASE *LibOpen(ULONG version asm("d0"), BACKEND_BASE *base asm("a6"))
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
static ULONG LibClose(BACKEND_BASE *base asm("a6"))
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

/* The four vectors of every library, then the backend ABI in the order of videocodec_backend.sfd */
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
    (APTR)sizeof(BACKEND_BASE),
    (APTR)funcTable,
    NULL,
    (APTR)LibInit,
};

#endif /* BACKEND_LIB_H */
