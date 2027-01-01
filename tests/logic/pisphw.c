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
 *     ram=<start>,<end>
 *                     the Fast RAM that Exec has; before tree=
 *     tree=<file>     serve the blob and look for the block as LibInit() does
 *     version=<n>     the block's version register
 *     iommu=<n>       the IOMMU's first register
 *     mailbox=<mode>,<rate>,<state>
 *                     the clock as found, and how the firmware behaves: 0 as a Pi 5's, 1 it answers nothing,
 *                     2 it keeps the rate it has, 3 it has no such clock, 4 there is no mailbox.resource,
 *                     5 it is mailbox.resource 1.2, without the calls of 1.3
 *     held=<0|1>      another driver holds the block's claim
 *     up, down        pisp_hw_up(), pisp_hw_down()
 *     rows            codec_count() and the row codec_query() answers
 */
#include "pisp/src/pisp_hw.c"

#include <emu68test/kv.h>
#include <emu68test/logic.h>

#include <stdio.h>

#define MODEL_REG_BYTES 0x4000u
#define MODEL_RAM_START 0x08000000u /* the Fast RAM of a Pi 5 with 2 GB, roughly */
#define MODEL_RAM_END 0x74000000u
#define MODEL_RATE_LOWEST 500000000u /* what a Pi 5's firmware leaves the clock at */
#define MODEL_RATE_HIGHEST 910000000u
#define MAILBOX_SLOTS 14u
/* The resource of an Emu68 after 26.0, and the one of 26.0, which ends before the last two calls */
#define MODEL_MAILBOX_VERSION 1u
#define MODEL_MAILBOX_REVISION 3u
#define MODEL_MAILBOX_OLD_REVISION 2u
/* mailbox.resource's calls about a clock (mailbox_lib.sfd) */
#define LVO_RAW_COMMAND (-6)
#define LVO_SET_CLOCK_RATE (-24)
#define LVO_GET_CLOCK_STATE (-30)
#define LVO_SET_CLOCK_STATE (-36)
#define CALL_MAILBOX LOGIC_CALL_PROGRAM

enum mailbox_mode
{
	MAILBOX_GOOD,
	MAILBOX_DEAF,
	MAILBOX_RATE_STUCK,
	MAILBOX_NO_CLOCK,
	MAILBOX_NONE,
	MAILBOX_OLD,
};

static struct
{
	u8 regs[MODEL_REG_BYTES];
	u32 iommu[4];
	ULONG mode;
	ULONG rate;
	ULONG on;
	ULONG clock_id; /* the clock the last call named */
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
 * model_call() - Note a call to the mailbox.
 * @name:     what the call does
 * @clock_id: the clock it names
 * @value:    the value it sets, 0 for a question
 *
 * Return: FALSE if the firmware does not answer.
 */
static BOOL model_call(const char *name, ULONG clock_id, ULONG value)
{
	logic_record(CALL_MAILBOX, (APTR)name, value);
	if (model.mode == MAILBOX_DEAF)
		return FALSE;
	model.clock_id = clock_id;
	return TRUE;
}

/**
 * model_state() - The clock's state as the firmware reports it.
 *
 * Return: the state's bits.
 */
static ULONG model_state(void)
{
	const ULONG missing = model.mode == MAILBOX_NO_CLOCK ? CLOCK_STATE_MISSING : 0;
	return ((model.on != 0 && model.rate != MODEL_RATE_LOWEST) ? CLOCK_STATE_ON : 0) | missing;
}

/**
 * stub_raw_command() - MB_RawCommand(): the property messages that ask for one rate of a clock.
 * @command: the message, answered in place
 *
 * A firmware that does not answer leaves the message as it was sent.
 */
static void stub_raw_command(ULONG *command asm("a0"))
{
	const BOOL highest = command[TAG_ID] == TAG_GET_MAX_CLOCK_RATE;
	if (!model_call(highest ? "get_max" : "get_rate", command[VALUE_CLOCK], 0))
		return;
	command[MSG_CODE] = MAILBOX_OK;
	command[TAG_LENGTH] = TAG_RESPONSE | (ULONG)((VALUE_RATE - VALUE_CLOCK + 1) * sizeof(ULONG));
	command[VALUE_RATE] = highest ? MODEL_RATE_HIGHEST : model.rate;
}

/**
 * stub_set_clock_rate() - MB_SetClockRate().
 * @clock_id: the clock
 * @rate:     the rate
 *
 * Return: the rate that is set now, or MB_FAILED.
 */
static ULONG stub_set_clock_rate(ULONG clock_id asm("d0"), ULONG rate asm("d1"))
{
	if (!model_call("set_rate", clock_id, rate))
		return MB_FAILED;
	if (model.mode != MAILBOX_RATE_STUCK)
		model.rate = rate;
	return model.rate;
}

/**
 * stub_get_clock_state() - MB_GetClockState().
 * @clock_id: the clock
 *
 * Return: the state, or MB_FAILED.
 */
static ULONG stub_get_clock_state(ULONG clock_id asm("d0"))
{
	return model_call("get_state", clock_id, 0) ? model_state() : MB_FAILED;
}

/**
 * stub_set_clock_state() - MB_SetClockState().
 * @clock_id: the clock
 * @state:    the state
 *
 * Return: the state now, or MB_FAILED.
 */
static ULONG stub_set_clock_state(ULONG clock_id asm("d0"), ULONG state asm("d1"))
{
	if (!model_call("set_state", clock_id, state))
		return MB_FAILED;
	model.on = state & CLOCK_STATE_ON;
	return model_state();
}

static const struct FakeFunction mailbox_functions[] = {
    {LVO_RAW_COMMAND, (APTR)stub_raw_command},
    {LVO_SET_CLOCK_RATE, (APTR)stub_set_clock_rate},
    {LVO_GET_CLOCK_STATE, (APTR)stub_get_clock_state},
    {LVO_SET_CLOCK_STATE, (APTR)stub_set_clock_state},
};

/**
 * step_ram() - Say which Fast RAM Exec has: one block.
 * @context:  the library base
 * @prefix:   the step's prefix
 * @operands: start, end
 *
 * Return: FALSE without two numbers.
 */
static BOOL step_ram(void *context, const char *prefix, const char *operands)
{
	struct PispBase *base = context;
	ULONG values[2];
	(void)prefix;
	if (operands == NULL || !logic_numbers(operands, values, LOGIC_COUNT_OF(values)))
		return FALSE;
	base->ram.regions[0].start = values[0];
	base->ram.regions[0].end = values[1];
	return TRUE;
}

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
	struct pisp_block *block = &base->block;
	char key[LOGIC_KEY_TEXT];
	base->DeviceTreeBase = operands != NULL ? logic_devicetree_file(operands) : NULL;
	if (base->DeviceTreeBase == NULL)
		return FALSE;
	base->block_found = pisp_locate(base->SysBase, base->DeviceTreeBase, &base->ram, block);
	/* the fake exec knows one resource: from here on the mailbox, the tree is used through its base */
	logic_resource("mailbox.resource", model.mode == MAILBOX_NONE ? NULL : model.mailbox);
	logic_print_flag(prefix, ".found", base->block_found);
	if (!base->block_found)
		return TRUE;
	logic_key(key, prefix, ".regs");
	kv_hex(key, (ULONG)block->regs);
	logic_key(key, prefix, ".iommu");
	kv_hex(key, (ULONG)block->iommu);
	logic_print_flag(prefix, ".translated", block->has_iommu);
	logic_print_number(prefix, ".clock", block->clock_id);
	logic_print_number(prefix, ".interrupt_cells", block->interrupt.cells);
	logic_print_number(prefix, ".interrupt", block->interrupt.cells > 1 ? be32(block->interrupt.specifier[1]) : 0);
	logic_print_number(prefix, ".ram_blocks", base->ram.count);
	logic_key(key, prefix, ".window_start");
	kv_hex(key, block->window.start);
	logic_key(key, prefix, ".window_end");
	kv_hex(key, block->window.end);
	logic_print_text(prefix, ".name", block->name);
	logic_print_flag(prefix, ".reaches_ram", pisp_hw_reaches(block, (APTR)(block->window.start + 4096u), 4096u));
	logic_print_flag(prefix, ".reaches_registers", pisp_hw_reaches(block, block->regs, 4u));
	logic_print_flag(prefix, ".reaches_past_end", pisp_hw_reaches(block, (APTR)(block->window.end - 4096u), 8192u));
	block->regs = model.regs;
	if (block->iommu != NULL)
		block->iommu = model.iommu;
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
	model.mailbox->lib_Revision = model.mode == MAILBOX_OLD ? MODEL_MAILBOX_OLD_REVISION : MODEL_MAILBOX_REVISION;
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
		logic_print_flag(prefix, ".taken", hw_claim_take(base->SysBase, &model.other, (CONST_STRPTR)base->block.name));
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
 * call_name() - Name a call to the model's mailbox, and its value as a number.
 * @call:  the call
 * @value: gets the value as text
 *
 * Return: the name, or NULL for another kind.
 */
static const char *call_name(const struct LogicCall *call, char *value)
{
	if (call->kind != CALL_MAILBOX)
		return NULL;
	snprintf(value, LOGIC_VALUE_TEXT, "%lu", call->value);
	return call->target;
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
	logic_print_flag(prefix, ".up", base->block_up);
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

static const struct LogicStep steps[] = {{"ram", step_ram},         {"tree", step_tree}, {"version", step_version},
                                         {"iommu", step_iommu},     {"mailbox", step_mailbox}, {"held", step_held},
                                         {"up", step_up},           {"down", step_down}, {"rows", step_rows}};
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
	base.ram.sysBase = base.SysBase;
	base.ram.count = 1;
	base.ram.regions[0] = (struct dma_mem_region){MODEL_RAM_START, MODEL_RAM_END, NULL};
	model.mailbox = fake_library_create("mailbox.resource", MAILBOX_SLOTS, sizeof(struct Library), NULL, mailbox_functions,
	                                    LOGIC_COUNT_OF(mailbox_functions));
	model.mailbox->lib_Version = MODEL_MAILBOX_VERSION;
	model.mailbox->lib_Revision = MODEL_MAILBOX_REVISION;
	logic_resource("mailbox.resource", model.mailbox);
	model.rate = MODEL_RATE_LOWEST;
	mmio_write32(0x02252701u, model.regs + PISP_REG_VERSION);
	return logic_main(&program, &base, argc, argv);
}
