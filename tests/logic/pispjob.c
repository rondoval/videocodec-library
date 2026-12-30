/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pispjob.c - the logic tier's program for pisp.codec's job builder
 * (pisp/src/job_*.c): the registers and the tiles of a conversion, printed.
 *
 *     LogicPispJob formats=<version> job=<version>,<in>,<stride>,<stride2>,<x>,<y>,<width>,<height>,
 *                                        <out>,<width>,<height>,<stride>,<colour>,<downscaler>
 *
 * Each step, then its facts as step.N.*:
 *
 *     formats=...  what a block of this version reads and writes: known, reads, writes (VCF_MASK() bits)
 *     job=...      pisp_job_build() of a struct pisp_request, its members in order (formats as VCF_*, the
 *                  colour as VCCS_*): error, branch, regs and reg.<offset>, tiles and tile.<n> (the record
 *                  as hex digits)
 */
#include <exec/types.h>

#include <emu68test/kv.h>
#include <emu68test/logic.h>
#include <pisp_job.h>

#define JOB_NUMBERS 14u
#define HEX_DIGITS "0123456789abcdef"

/**
 * step_formats() - What a block of a version can do.
 * @context:  not used
 * @prefix:   the step's prefix
 * @operands: the version register's value
 *
 * Return: FALSE without the number.
 */
static BOOL step_formats(void *context, const char *prefix, const char *operands)
{
	ULONG version;
	(void)context;
	if (!logic_numbers(operands, &version, 1))
		return FALSE;
	logic_print_flag(prefix, ".known", pisp_version_known(version));
	logic_print_number(prefix, ".reads", pisp_formats_read());
	logic_print_number(prefix, ".writes", pisp_formats_written(version));
	return TRUE;
}

/**
 * print_job() - Print a job's registers and tiles.
 * @prefix: the step's prefix
 * @job:    the job
 * @tiles:  its tile records
 */
static void print_job(const char *prefix, const struct pisp_job *job, const struct pisp_tile *tiles)
{
	char key[LOGIC_KEY_TEXT];
	static char text[2 * PISP_TILE_BYTES + 1];
	logic_print_number(prefix, ".branch", job->branch);
	logic_print_number(prefix, ".regs", job->reg_count);
	for (u32 i = 0; i < job->reg_count; i++)
	{
		logic_key(key, prefix, ".reg.%04x", (unsigned)job->regs[i].offset);
		kv_hex(key, job->regs[i].value);
	}
	logic_print_number(prefix, ".tiles", job->tile_count);
	for (u32 i = 0; i < job->tile_count; i++)
	{
		const u8 *record = (const u8 *)&tiles[i];
		for (u32 byte = 0; byte < PISP_TILE_BYTES; byte++)
		{
			text[2 * byte] = HEX_DIGITS[record[byte] >> 4];
			text[2 * byte + 1] = HEX_DIGITS[record[byte] & 15];
		}
		logic_key(key, prefix, ".tile.%u", (unsigned)i);
		kv_str(key, text);
	}
}

/**
 * step_job() - Build a job and print it.
 * @context:  not used
 * @prefix:   the step's prefix
 * @operands: the request's members
 *
 * Return: FALSE without all the numbers.
 */
static BOOL step_job(void *context, const char *prefix, const char *operands)
{
	static struct pisp_job job;
	static struct pisp_tile tiles[PISP_TILES_MAX];
	char key[LOGIC_KEY_TEXT];
	ULONG n[JOB_NUMBERS];
	(void)context;
	if (!logic_numbers(operands, n, JOB_NUMBERS))
		return FALSE;
	struct pisp_request request = {
	    .version = n[0],
	    .in_format = n[1],
	    .in_stride = n[2],
	    .in_stride2 = n[3],
	    .source = {(LONG)n[4], (LONG)n[5], (LONG)n[6], (LONG)n[7]},
	    .out_format = n[8],
	    .out_width = n[9],
	    .out_height = n[10],
	    .out_stride = n[11],
	    .colour = n[12],
	    .downscaler = n[13] != 0,
	};
	LONG error = pisp_job_build(&request, &job, tiles);
	logic_key(key, prefix, ".error");
	kv_num(key, error);
	if (error == 0)
		print_job(prefix, &job, tiles);
	return TRUE;
}

/**
 * print_state() - After each step: nothing, as the builder keeps no state.
 * @context: not used
 * @prefix:  the step's prefix
 */
static void print_state(const void *context, const char *prefix)
{
	(void)context;
	(void)prefix;
}

static const struct LogicStep steps[] = {{"formats", step_formats}, {"job", step_job}};

static const struct LogicProgram program = {"pispjob", steps, LOGIC_COUNT_OF(steps), print_state};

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
