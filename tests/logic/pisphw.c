/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisphw.c - the logic tier's program for pisp.codec's bring-up (pisp_hw.c)
 * and its codec table (pisp_codecs.c): the block found in a device tree,
 * started in the order its hardware needs, given back, and what the table
 * says of it.
 *
 *     LogicPispHw tree=<file> [version=<n>] [iommu=<n>] [mailbox=<mode>,<rate>,<state>] [held=<0|1>] up|down|rows ...
 *
 * The block's registers and its IOMMU's are RAM here, and mailbox.resource
 * a model of the firmware's clock: it reports the clock on only when it is
 * switched on and not at its lowest rate, as a Pi 5's does.
 *
 *     tree=<file>     serve the blob and look for the block as LibInit() does
 *     version=<n>     the block's version register
 *     iommu=<n>       the IOMMU's first register
 *     mailbox=<mode>,<rate>,<state>
 *                     the clock as found, and how the firmware behaves: 0 as a Pi 5's, 1 it answers nothing,
 *                     2 it keeps the rate it has, 3 it has no such clock, 4 there is no mailbox.resource
 *     held=<0|1>      another driver holds the block's claim
 *     up, down        pisp_hw_up(), pisp_hw_down()
 *     rows            codec_count() and the row codec_query() answers
 */
#include "pisp/src/pisp_hw.c"

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include <stdio.h>

#define MODEL_REG_BYTES 0x4000u
#define MODEL_RATE_LOWEST 500000000u /* what a Pi 5's firmware leaves the clock at */
#define MODEL_RATE_HIGHEST 910000000u
#define MAILBOX_SLOTS 16u
#define LVO_RAW_COMMAND (-6)
#define CALL_MAILBOX LOGIC_CALL_PROGRAM

enum mailbox_mode
{
	MAILBOX_GOOD,
	MAILBOX_DEAF,
	MAILBOX_RATE_STUCK,
	MAILBOX_NO_CLOCK,
	MAILBOX_NONE,
};

static struct
{
	u8 regs[MODEL_REG_BYTES];
	u32 iommu[4];
	ULONG mode;
	ULONG rate;
	ULONG on;
	ULONG clock_id; /* the clock the last message named */
	struct hw_claim other;
	struct Library *mailbox;
} model;

/**
 * model_reg() - Read a register of the model.
 * @offset: its offset
 *
 * Return: its value.
 */
static u32 model_reg(u32 offset)
{
	return mmio_read32(model.regs + offset);
}

/**
 * model_clock() - The firmware's answer to one tag.
 * @tag:   the tag
 * @value: its value
 *
 * Return: what the firmware gives back in the value's place.
 */
static ULONG model_clock(ULONG tag, ULONG value)
{
	ULONG missing = model.mode == MAILBOX_NO_CLOCK ? CLOCK_STATE_MISSING : 0;
	switch (tag)
	{
	case TAG_GET_CLOCK_RATE:
		return model.rate;
	case TAG_GET_MAX_CLOCK_RATE:
		return MODEL_RATE_HIGHEST;
	case TAG_SET_CLOCK_RATE:
		if (model.mode != MAILBOX_RATE_STUCK)
			model.rate = value;
		return model.rate;
	case TAG_SET_CLOCK_STATE:
		model.on = value & CLOCK_STATE_ON;
		/* fall through */
	default:
		return ((model.on != 0 && model.rate != MODEL_RATE_LOWEST) ? CLOCK_STATE_ON : 0) | missing;
	}
}

/**
 * stub_raw_command() - MB_RawCommand(): the model's firmware answers one tag about a clock.
 * @command: the message
 */
static void stub_raw_command(ULONG *command asm("a0"))
{
	logic_record(CALL_MAILBOX, (APTR)command[2], command[6]);
	if (model.mode == MAILBOX_DEAF)
	{
		command[0] = MAILBOX_FAILED;
		return;
	}
	model.clock_id = command[5];
	command[6] = model_clock(command[2], command[6]);
	command[1] = MAILBOX_ANSWERED;
	command[4] |= MAILBOX_ANSWERED;
}

static const struct FakeFunction mailbox_functions[] = {{LVO_RAW_COMMAND, (APTR)stub_raw_command}};

/**
 * step_tree() - Serve a blob and look for the block in it; the model takes the place of what was found.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the file
 *
 * Return: FALSE for a file that is no tree.
 */
static BOOL step_tree(void *context, const char *prefix, const char *operands)
{
	struct PispBase *base = context;
	struct pisp_where *where = &base->where;
	char key[LOGIC_KEY_TEXT];
	base->DeviceTreeBase = operands != NULL ? logic_devicetree_file(operands) : NULL;
	if (base->DeviceTreeBase == NULL)
		return FALSE;
	/* the fake exec knows one resource: from here on the mailbox, the tree is used through its base */
	logic_resource("mailbox.resource", model.mode == MAILBOX_NONE ? NULL : model.mailbox);
	base->found = pisp_locate(base->DeviceTreeBase, where);
	logic_print_flag(prefix, ".found", base->found);
	if (!base->found)
		return TRUE;
	logic_key(key, prefix, ".regs");
	kv_hex(key, (ULONG)where->regs);
	logic_key(key, prefix, ".iommu");
	kv_hex(key, (ULONG)where->iommu);
	logic_print_flag(prefix, ".translated", where->translated);
	logic_print_number(prefix, ".clock", where->clock_id);
	logic_print_number(prefix, ".interrupt_cells", where->interrupt.cells);
	logic_print_number(prefix, ".interrupt", where->interrupt.cells > 1 ? be32(where->interrupt.specifier[1]) : 0);
	logic_print_number(prefix, ".windows", where->window_count);
	logic_key(key, prefix, ".window_start");
	kv_hex(key, where->windows[0].start);
	logic_key(key, prefix, ".window_end");
	kv_hex(key, where->windows[0].end);
	logic_print_text(prefix, ".name", where->name);
	logic_print_flag(prefix, ".reaches_ram", pisp_hw_reaches(where, (APTR)(where->windows[0].start + 4096u), 4096u));
	logic_print_flag(prefix, ".reaches_registers", pisp_hw_reaches(where, where->regs, 4u));
	logic_print_flag(prefix, ".reaches_past_end", pisp_hw_reaches(where, (APTR)(where->windows[0].end - 4096u), 8192u));
	where->regs = model.regs;
	if (where->iommu != NULL)
		where->iommu = model.iommu;
	return TRUE;
}

/**
 * step_version() - Set the block's version register.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the value
 *
 * Return: FALSE without a number.
 */
static BOOL step_version(void *context, const char *prefix, const char *operands)
{
	ULONG value;
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, &value, 1))
		return FALSE;
	mmio_write32(value, model.regs + PISP_REG_VERSION);
	return TRUE;
}

/**
 * step_iommu() - Set the IOMMU's first register.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: the value
 *
 * Return: FALSE without a number.
 */
static BOOL step_iommu(void *context, const char *prefix, const char *operands)
{
	ULONG value;
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, &value, 1))
		return FALSE;
	mmio_write32(value, model.iommu);
	return TRUE;
}

/**
 * step_mailbox() - Say how the firmware behaves and how the clock is found.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: mode, rate, state
 *
 * Return: FALSE without three numbers.
 */
static BOOL step_mailbox(void *context, const char *prefix, const char *operands)
{
	ULONG values[3];
	(void)context;
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, values, 3))
		return FALSE;
	model.mode = values[0];
	model.rate = values[1];
	model.on = values[2];
	logic_resource("mailbox.resource", model.mode == MAILBOX_NONE ? NULL : model.mailbox);
	return TRUE;
}

/**
 * step_held() - Have another driver take or release the block's claim.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: 1 to take, 0 to release
 *
 * Return: FALSE without a number.
 */
static BOOL step_held(void *context, const char *prefix, const char *operands)
{
	struct PispBase *base = context;
	ULONG held;
	if (operands == NULL || !logic_numbers(operands, &held, 1))
		return FALSE;
	if (held != 0)
		logic_print_flag(prefix, ".taken", hw_claim_take(base->SysBase, &model.other, (CONST_STRPTR)base->where.name));
	else
		hw_claim_release(base->SysBase, &model.other);
	return TRUE;
}

/**
 * step_up() - pisp_hw_up().
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE for operands.
 */
static BOOL step_up(void *context, const char *prefix, const char *operands)
{
	char key[LOGIC_KEY_TEXT];
	logic_key(key, prefix, ".error");
	kv_num(key, pisp_hw_up(context));
	return operands == NULL;
}

/**
 * step_down() - pisp_hw_down().
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE for operands.
 */
static BOOL step_down(void *context, const char *prefix, const char *operands)
{
	(void)prefix;
	pisp_hw_down(context);
	return operands == NULL;
}

/**
 * step_rows() - The codec table: its count, and the first row as it answers.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: none
 *
 * Return: FALSE for operands.
 */
static BOOL step_rows(void *context, const char *prefix, const char *operands)
{
	struct VCCodecInfo row = {.Size = sizeof(row)};
	char key[LOGIC_KEY_TEXT];
	ULONG count = codec_count(context);
	logic_print_number(prefix, ".rows", count);
	logic_key(key, prefix, ".past_error");
	kv_num(key, codec_query(context, count, &row));
	if (count != 0 && codec_query(context, 0, &row) == 0)
	{
		logic_print_number(prefix, ".codec", row.Codec);
		logic_print_number(prefix, ".kind", row.Kind);
		logic_print_number(prefix, ".flags", row.Flags);
		logic_print_number(prefix, ".priority", (ULONG)row.Priority);
		logic_key(key, prefix, ".reads");
		kv_hex(key, row.InputFormats);
		logic_key(key, prefix, ".writes");
		kv_hex(key, row.OutputFormats);
		logic_print_number(prefix, ".max_width", row.MaxWidth);
		logic_print_number(prefix, ".max_height", row.MaxHeight);
		logic_print_text(prefix, ".backend", (const char *)row.Backend);
	}
	return operands == NULL;
}

/**
 * call_name() - Name a call to the model's firmware: the tag, and its value as a number.
 * @call:  the call
 * @value: gets the value as text
 *
 * Return: "tag_<hex>", or NULL for another kind.
 */
static const char *call_name(const struct LogicCall *call, char *value)
{
	static char name[24];
	if (call->kind != CALL_MAILBOX)
		return NULL;
	snprintf(name, sizeof(name), "tag_%08lx", (ULONG)call->target);
	snprintf(value, LOGIC_VALUE_TEXT, "%lu", call->value);
	return name;
}

/**
 * print_state() - After each step: the block's state in the base, the clock, the registers a start writes, the calls.
 * @context: the library base
 * @prefix:  the step's prefix
 */
static void print_state(const void *context, const char *prefix)
{
	const struct PispBase *base = context;
	char key[LOGIC_KEY_TEXT];
	logic_print_flag(prefix, ".up", base->up);
	logic_print_flag(prefix, ".claimed", base->claim.hc_Name[0] != 0);
	logic_key(key, prefix, ".known_version");
	kv_hex(key, base->version);
	logic_print_number(prefix, ".clock_rate", model.rate);
	logic_print_number(prefix, ".clock_on", model.on);
	logic_print_number(prefix, ".clock_asked", model.clock_id);
	logic_key(key, prefix, ".axi");
	kv_hex(key, model_reg(PISP_REG_AXI));
	logic_key(key, prefix, ".control");
	kv_hex(key, model_reg(PISP_REG_CONTROL));
	logic_key(key, prefix, ".iommu_now");
	kv_hex(key, mmio_read32(model.iommu));
	logic_print_calls(prefix, call_name);
	logic_calls_clear();
	logic_key(key, prefix, ".forbids");
	kv_num(key, logic_forbids());
	logic_key(key, prefix, ".semaphores");
	kv_num(key, logic_semaphores());
}

static const struct LogicStep steps[] = {{"tree", step_tree},       {"version", step_version}, {"iommu", step_iommu}, {"mailbox", step_mailbox},
                                         {"held", step_held},       {"up", step_up},           {"down", step_down},   {"rows", step_rows}};
static const struct LogicProgram program = {"pisphw", steps, LOGIC_COUNT_OF(steps), print_state};

/**
 * main() - Make each step.
 * @argc: the argument count
 * @argv: the steps
 *
 * The model starts as a Pi 5 after power-on: the D0's block, its clock
 * off at the lowest rate, the IOMMU not translating.
 *
 * Return: logic_main()'s.
 */
int main(int argc, char **argv)
{
	static struct PispBase base;
	static const __le32 counter;
	base.SysBase = logic_exec();
	base.clock.count = &counter;
	InitSemaphore(&base.lock);
	model.mailbox = fake_library_create("mailbox.resource", MAILBOX_SLOTS, sizeof(struct Library), NULL, mailbox_functions,
	                                    LOGIC_COUNT_OF(mailbox_functions));
	logic_resource("mailbox.resource", model.mailbox);
	model.rate = MODEL_RATE_LOWEST;
	mmio_write32(0x02252701u, model.regs + PISP_REG_VERSION);
	return logic_main(&program, &base, argc, argv);
}
