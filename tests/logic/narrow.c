/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * narrow.c - videocore.codec's 10-bit pass (videocore/src/narrow_picture.c
 * and narrow.S) as a program: a picture of known samples narrowed, and what
 * came out summed.
 *
 *   narrow=<10-bit columns>,<8-bit columns>,<lines>,<seed>
 *
 * The 10-bit picture's bytes are a counter's (next = next * 1103515245 +
 * 12345 from the seed, bits 16 to 23 of each); the 8-bit picture starts as
 * 0xAA bytes.  The step prints the FNV-1a sum of the 8-bit picture and of a
 * guard column past it, which nothing may write.
 */
#include <exec/types.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include "narrow.h"

#define COLUMN_BYTES 128u
#define WIDE_SAMPLES 96u
#define COLUMNS_MAX 16u
#define LINES_MAX 12u
#define UNWRITTEN 0xAAu
#define FNV_START 2166136261u
#define FNV_STEP 16777619u

static UBYTE wide[COLUMNS_MAX * LINES_MAX * COLUMN_BYTES];
static UBYTE narrow[(COLUMNS_MAX + 1u) * LINES_MAX * COLUMN_BYTES];

/**
 * sum() - The FNV-1a sum of some bytes.
 * @bytes: the bytes
 * @count: how many
 *
 * Return: the sum.
 */
static ULONG sum(const UBYTE *bytes, ULONG count)
{
	ULONG value = FNV_START;
	for (ULONG i = 0; i < count; i++)
		value = (value ^ bytes[i]) * FNV_STEP;
	return value;
}

/**
 * step_narrow() - narrow=...: one picture narrowed.
 * @context:  not used
 * @prefix:   the step's prefix
 * @operands: the numbers
 *
 * Return: TRUE; FALSE for operands that are no four numbers within the buffers.
 */
static BOOL step_narrow(void *context, const char *prefix, const char *operands)
{
	ULONG n[4];
	(void)context;
	if (!logic_numbers(operands, n, 4) || n[0] > COLUMNS_MAX || n[1] > COLUMNS_MAX || n[2] > LINES_MAX)
		return FALSE;
	ULONG column_bytes = n[2] * COLUMN_BYTES, next = n[3];
	for (ULONG i = 0; i < sizeof(wide); i++)
	{
		next = next * 1103515245u + 12345u;
		wide[i] = (UBYTE)(next >> 16);
	}
	for (ULONG i = 0; i < sizeof(narrow); i++)
		narrow[i] = UNWRITTEN;
	struct vc_geometry in = {.width = n[0] * WIDE_SAMPLES, .pitch = {column_bytes, column_bytes}};
	struct vc_geometry out = {.width = n[1] * COLUMN_BYTES, .pitch = {column_bytes, column_bytes}};
	narrow_picture(&in, &out, wide, narrow);
	logic_print_number(prefix, ".sum", sum(narrow, n[1] * column_bytes));
	logic_print_number(prefix, ".guard", sum(narrow + n[1] * column_bytes, column_bytes));
	return TRUE;
}

/**
 * print_state() - After each step: nothing, as the pass keeps no state.
 * @context: not used
 * @prefix:  the step's prefix
 */
static void print_state(const void *context, const char *prefix)
{
	(void)context;
	(void)prefix;
}

static const struct LogicStep steps[] = {{"narrow", step_narrow}};

static const struct LogicProgram program = {"narrow", steps, LOGIC_COUNT_OF(steps), print_state};

/**
 * main() - Make each step.
 * @argc: the argument count
 * @argv: the steps
 *
 * Return: logic_main()'s.
 */
int main(int argc, char **argv)
{
	return logic_main(&program, NULL, argc, argv);
}
