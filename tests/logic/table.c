/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * table.c - the logic tier's program for videocore.codec's table
 * (videocore_codecs.c): empty on a machine whose device tree has no link to
 * the VPU, or whose Emu68 has no cache range opcodes.
 *
 *     LogicTable tree=<file> rows
 *
 * Each step, then the state after it as step.N.*:
 *
 *     tree=<file>  the blob to serve, and the VPU looked for as LibInit() does
 *     rows         codec_count(), and the rows codec_query() answers
 */
#include "videocore/src/videocore_codecs.c"

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#define ROWS_MAX 64u /* a table that answers more than this never ends */

/**
 * image_codec_encoding() - Stand-in for session_formats.c's: the table's functions called here do not ask it.
 * @codec: VCC_*
 *
 * Return: 0.
 */
ULONG image_codec_encoding(ULONG codec)
{
	(void)codec;
	return 0;
}

/**
 * step_tree() - Serve a blob and look for the VPU in it.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the file
 *
 * Return: FALSE for a file that is no tree.
 */
static BOOL step_tree(void *context, const char *prefix, const char *operands)
{
	struct VideoCoreBase *base = context;
	(void)prefix;
	APTR tree = operands != NULL ? logic_devicetree_file(operands) : NULL;
	if (tree == NULL)
		return FALSE;
	base->vpu_usable = vpu_usable(base->SysBase, tree);
	return TRUE;
}

/**
 * step_rows() - Count the rows, as the table says and as it answers.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE for operands.
 */
static BOOL step_rows(void *context, const char *prefix, const char *operands)
{
	struct VCCodecInfo row = {.Size = sizeof(row)};
	ULONG answered = 0;
	while (answered < ROWS_MAX && codec_query(context, answered, &row) == 0)
		answered++;
	logic_print_number(prefix, ".rows", codec_count(context));
	logic_print_number(prefix, ".answered", answered);
	return operands == NULL;
}

/**
 * print_state() - After each step: nothing but the balance of Forbid().
 * @context: the library base
 * @prefix:  the step's prefix
 */
static void print_state(const void *context, const char *prefix)
{
	char key[LOGIC_KEY_TEXT];
	(void)context;
	logic_key(key, prefix, ".forbids");
	kv_num(key, logic_forbids());
}

static const struct LogicStep steps[] = {{"tree", step_tree}, {"rows", step_rows}};

static const struct LogicProgram program = {"table", steps, LOGIC_COUNT_OF(steps), print_state};

/**
 * main() - Make each step.
 * @argc: the argument count
 * @argv: the steps
 *
 * Return: logic_main()'s.
 */
int main(int argc, char **argv)
{
	static struct VideoCoreBase base;
	base.SysBase = logic_exec();
	return logic_main(&program, &base, argc, argv);
}
