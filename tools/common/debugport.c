/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * debugport.c - lines to Emu68's debug log: every byte written to Emu68's
 * debug port comes out on the serial log.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <exec/types.h>

#include <devtree.h>

#include "debugport.h"

/**
 * putch() - RawDoFmt()'s character sink: one byte to the debug port.
 * @c:    the character
 * @port: the debug port
 */
static void putch(char c asm("d0"), APTR port asm("a3"))
{
	*(volatile UBYTE *)port = (UBYTE)c;
}

/**
 * debugport_vprintf() - A formatted line to the debug log.
 * @fmt: RawDoFmt() format (%ld, %lu, %lx, %s)
 * @ap:  its arguments
 */
void debugport_vprintf(const char *fmt, va_list ap)
{
	RawDoFmt((CONST_STRPTR)fmt, (APTR)ap, (void (*)())putch, CDT_GetDebugPort(OpenResource((CONST_STRPTR) "devicetree.resource")));
}

/**
 * debugport_printf() - A formatted line to the debug log.
 * @fmt: RawDoFmt() format
 */
void debugport_printf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	debugport_vprintf(fmt, ap);
	va_end(ap);
}
