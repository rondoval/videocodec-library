/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * pisp_hw.c - finds the PiSP Back End in the device tree, and starts and
 * stops it.
 *
 * Everything that depends on the board comes from the block's node in the
 * device tree: the registers, the interrupt, the clock, the IOMMU and the
 * memory the block can access.  docs/firmware-facts.md shows the node of a
 * Pi 5.
 *
 * An access to a register while the block's clock is off can hang the 68k
 * for good.  The clock is therefore switched on, and its state checked,
 * before the first access.
 */
#include <exec/types.h>
#include <resources/mailbox.h>

#include <emu68_features.h>
#include <iomem.h>
#include <memory.h>
#include <strutil.h>

#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#include <clib/mailbox_protos.h>
#else
#include <proto/exec.h>
#include <proto/mailbox.h>
#endif

#include <pisp_private.h>

#define PISP_COMPATIBLE "raspberrypi,pispbe"
#define CLOCKS_COMPATIBLE "raspberrypi,firmware-clocks" /* clocks that the firmware controls, through the mailbox */
#define CLOCK_CELLS 1u /* the cells of a reference to such a clock: its number */

/*
 * The IOMMU translates the block's addresses if bit 0 of its first register
 * is set.  The Pi 5's firmware leaves the bit clear (docs/firmware-facts.md).
 * Other blocks use the same IOMMU, so this driver only reads the register.
 */
#define IOMMU_CONTROL 0x00u
#define IOMMU_CONTROL_TRANSLATES BIT(0)

/* The firmware's property messages, for the two clock rates mailbox.resource has calls for only from version 1.3 */
#define TAG_GET_CLOCK_RATE 0x00030002u     /* the rate a clock is set to, also while it is off */
#define TAG_GET_MAX_CLOCK_RATE 0x00030004u /* a clock's highest rate */
#define MAILBOX_REQUEST 0u                 /* a message's code as sent: a request */
#define MAILBOX_OK BIT(31)                 /* its code as answered: the request was understood */
#define TAG_RESPONSE BIT(31)               /* a tag's length word as answered: bit 31 set, the tag answered */
#define MAILBOX_END_TAG 0u                 /* the tag that ends a message */

/* The words of a message that asks for one rate of a clock: one tag, the clock in, the rate out */
enum rate_word : u8
{
	MSG_SIZE,    /* the message's bytes */
	MSG_CODE,    /* MAILBOX_REQUEST; MAILBOX_OK when answered */
	TAG_ID,      /* TAG_GET_CLOCK_RATE or TAG_GET_MAX_CLOCK_RATE */
	TAG_BUFFER,  /* the tag's value buffer in bytes: the clock and the rate */
	TAG_LENGTH,  /* the request's bytes, the clock; answered, TAG_RESPONSE with the answer's bytes */
	VALUE_CLOCK, /* the clock id */
	VALUE_RATE,  /* the rate, in Hz, answered */
	MSG_END,     /* MAILBOX_END_TAG */
	MSG_WORDS,   /* the message's length in words */
};

/* The state of a clock.  MB_FAILED has every bit set, CLOCK_STATE_MISSING too. */
#define CLOCK_STATE_ON BIT(0)
#define CLOCK_STATE_MISSING BIT(1) /* the firmware has no such clock */

#define STOP_POLL_US 20u      /* how often pisp_hw_stop_job() checks the block */
#define STOP_LIMIT_US 50000u  /* the longest it waits for the block to stop */

/* ---- the device tree ---------------------------------------------------------------- */

/**
 * pisp_locate() - Find the block in the device tree.
 * @SysBase:        exec
 * @DeviceTreeBase: devicetree.resource
 * @ram:            the Pi's RAM; blocks of it that the hardware block cannot access are removed
 * @block:          receives the description of the block
 *
 * The node must be enabled and have registers with a 68k address, an interrupt, a
 * clock that the firmware controls, and memory that the block can access.  If it
 * names an IOMMU, the registers of that are needed too.  An Emu68 without the
 * "guest-ranges" property gives no 68k address for the registers of a Pi 5.
 *
 * The driver gives the block 68k addresses.  The block must therefore see the RAM
 * at the same addresses as the 68k, as it does on a Pi 5.
 *
 * Emu68 must have the cache opcodes that cache_ops.h uses.  On an Emu68 without
 * them the first cache operation would crash the machine.
 *
 * Return: TRUE with @block filled in; FALSE if there is no block or something is
 * missing.
 */
BOOL pisp_locate(struct ExecBase *SysBase, APTR DeviceTreeBase, struct dma_mem_ctx *ram, struct pisp_block *block)
{
	memset(block, 0, sizeof(*block));
	APTR node = CDT_FindKeyByCompatible(DeviceTreeBase, NULL, (CONST_STRPTR)PISP_COMPATIBLE, DT_STATUS_OKAY);
	if (node == NULL)
		return FALSE;
	if (!emu68_has_dcache_range_ops(SysBase))
	{
		Kprintf("[pisp] this Emu68 has no cache range opcodes\n");
		return FALSE;
	}
	block->regs = CDT_GetRegAddress(DeviceTreeBase, node, 0);
	struct dt_reference clock;
	if (block->regs == NULL || !CDT_GetReference(DeviceTreeBase, node, "clocks", "#clock-cells", 0, &clock) ||
	    clock.cells < CLOCK_CELLS || !CDT_IsCompatible(DeviceTreeBase, clock.key, (CONST_STRPTR)CLOCKS_COMPATIBLE) ||
	    !CDT_GetInterrupt(DeviceTreeBase, node, 0, &block->interrupt))
		return FALSE;
	block->clock_id = be32(clock.args[0]);
	block->has_iommu = DT_FindProperty(node, (CONST_STRPTR) "iommus") != NULL;
	if (block->has_iommu)
	{
		struct dt_reference iommu;
		if (CDT_GetReference(DeviceTreeBase, node, "iommus", "#iommu-cells", 0, &iommu))
			block->iommu = CDT_GetRegAddress(DeviceTreeBase, iommu.key, 0);
		if (block->iommu == NULL)
			return FALSE; /* it cannot be checked whether the IOMMU translates */
	}
	strlcpy(block->name, (const char *)DT_GetKeyName(node), sizeof(block->name));
	return dma_mem_find_window(ram, DeviceTreeBase, node, DMA_BUS_32BIT, &block->window) && block->window.offset == 0 &&
	       dma_mem_limit(ram, &block->window, DMA_BUS_32BIT);
}

/**
 * pisp_hw_reaches() - Check whether the block can access a range of memory.
 * @block:   the block
 * @address: the start of the range, a 68k address
 * @bytes:   its length
 *
 * Return: TRUE if the whole range is in the block's DMA window.
 */
BOOL pisp_hw_reaches(const struct pisp_block *block, CONST_APTR address, u32 bytes)
{
	const struct dt_dma_window *window = &block->window;
	u32 start = (u32)address;
	return start >= window->start && start < window->end && bytes <= window->end - start;
}

/* ---- the clock ------------------------------------------------------------------------ */

/**
 * mailbox_open() - Find mailbox.resource.
 * @base: the library base; its MailboxBase is set on success
 *
 * Return: TRUE if the resource is there.
 */
static BOOL mailbox_open(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	base->MailboxBase = OpenResource((CONST_STRPTR)MAILBOXNAME);
	if (base->MailboxBase == NULL)
		Kprintf("[pisp] no mailbox.resource\n");
	return base->MailboxBase != NULL;
}

/**
 * clock_rate() - Ask the firmware for one rate of a clock.
 * @MailboxBase: mailbox.resource
 * @tag:         TAG_GET_CLOCK_RATE or TAG_GET_MAX_CLOCK_RATE
 * @clock:       the clock id
 *
 * The resource has calls for these only from version 1.3 (an Emu68 of 26.0
 * has 1.2), so the property message is built here: that works with every
 * version.
 *
 * Return: the rate in Hz; MB_FAILED if the firmware did not answer the message and its tag.
 */
static ULONG clock_rate(APTR MailboxBase, ULONG tag, ULONG clock)
{
	ULONG command[MSG_WORDS] = {
	    [MSG_SIZE] = sizeof(command),
	    [MSG_CODE] = MAILBOX_REQUEST,
	    [TAG_ID] = tag,
	    [TAG_BUFFER] = (VALUE_RATE - VALUE_CLOCK + 1) * sizeof(ULONG),
	    [TAG_LENGTH] = sizeof(command[VALUE_CLOCK]),
	    [VALUE_CLOCK] = clock,
	    [MSG_END] = MAILBOX_END_TAG,
	};
	MB_RawCommand(command);
	const BOOL answered = command[MSG_CODE] == MAILBOX_OK && (command[TAG_LENGTH] & TAG_RESPONSE) != 0;
	return answered ? command[VALUE_RATE] : MB_FAILED;
}

/**
 * clock_restore() - Restore the clock's rate and state from before clock_on().
 * @base: the library base
 */
static void clock_restore(struct PispBase *base)
{
	APTR MailboxBase = base->MailboxBase;
	if (base->clock_rate_found != 0)
		(void)MB_SetClockRate(base->block.clock_id, base->clock_rate_found);
	if ((base->clock_state_found & CLOCK_STATE_ON) == 0)
		(void)MB_SetClockState(base->block.clock_id, 0);
}

/**
 * clock_on() - Switch the block's clock on and check that it is running.
 * @base: the library base
 *
 * At its lowest rate, the Pi 5's firmware reports the clock as off even after it
 * was switched on.  The rate is therefore set first, to the highest value.  The
 * state is then read back, because only that shows whether the clock runs.
 *
 * Return: TRUE if the clock is running; FALSE with the clock restored if not.
 */
static BOOL clock_on(struct PispBase *base)
{
	const u32 clock = base->block.clock_id;
	if (!mailbox_open(base))
		return FALSE;
	APTR MailboxBase = base->MailboxBase;

	/* the rate that is set: MB_GetClockRate() measures, and reads 0 for a clock that is off */
	base->clock_rate_found = clock_rate(MailboxBase, TAG_GET_CLOCK_RATE, clock);
	if (base->clock_rate_found == MB_FAILED)
		return FALSE;
	base->clock_state_found = MB_GetClockState(clock);
	if ((base->clock_state_found & CLOCK_STATE_MISSING) != 0)
		return FALSE;

	const u32 highest = clock_rate(MailboxBase, TAG_GET_MAX_CLOCK_RATE, clock);
	if (highest == MB_FAILED || highest == 0)
		return FALSE;

	if (MB_SetClockRate(clock, highest) != MB_FAILED && MB_SetClockState(clock, CLOCK_STATE_ON) != MB_FAILED &&
	    (MB_GetClockState(clock) & (CLOCK_STATE_ON | CLOCK_STATE_MISSING)) == CLOCK_STATE_ON)
		return TRUE;
	clock_restore(base);
	return FALSE;
}

/* ---- the block -------------------------------------------------------------------------- */

/**
 * pisp_hw_busy() - Check whether the block has a job.
 * @base: the library base, the block's clock on
 *
 * Return: TRUE if a job is running or queued.
 */
BOOL pisp_hw_busy(const struct PispBase *base)
{
	return (mmio_read32((u8 *)base->block.regs + PISP_REG_STATUS) & PISP_STATUS_BUSY) != 0;
}

/**
 * pisp_hw_stop_job() - Stop the block's job and wait until the block is idle.
 * @base: the library base, the block's clock on
 *
 * Also switches the block's interrupts off.  This can be called from an
 * interrupt: it only accesses registers and waits in a short loop.
 *
 * Return: TRUE if the block is idle; FALSE if it is still busy after STOP_LIMIT_US.
 */
BOOL pisp_hw_stop_job(struct PispBase *base)
{
	u8 *regs = base->block.regs;
	mmio_write32(0, regs + PISP_REG_INTERRUPT_EN);
	if (pisp_hw_busy(base))
	{
		mmio_write32(PISP_CONTROL_ABORT, regs + PISP_REG_CONTROL);
		for (u32 waited = 0; waited < STOP_LIMIT_US && pisp_hw_busy(base); waited += STOP_POLL_US)
			delay_us(&base->clock, STOP_POLL_US);
	}
	mmio_write32(PISP_INTERRUPT_END | PISP_INTERRUPT_START, regs + PISP_REG_INTERRUPT_STATUS);
	return !pisp_hw_busy(base);
}

/**
 * iommu_translates() - Check whether the block's IOMMU translates addresses.
 * @block: the block
 *
 * Return: TRUE if it does; FALSE if it does not or if there is none.
 */
static BOOL iommu_translates(const struct pisp_block *block)
{
	return block->has_iommu && (mmio_read32((u8 *)block->iommu + IOMMU_CONTROL) & IOMMU_CONTROL_TRANSLATES) != 0;
}

/**
 * block_prepare() - Check the block's version and make the block ready for jobs.
 * @base: the library base, the block claimed and its clock on
 *
 * Stops a job that an earlier program may have left running.
 *
 * Return: 0 with base->version set; VCERR_UNSUPPORTED for an unknown version;
 * VCERR_TRANSPORT if the block does not become idle.
 */
static LONG block_prepare(struct PispBase *base)
{
	u8 *regs = base->block.regs;
	const u32 version = mmio_read32(regs + PISP_REG_VERSION);
	Kprintf("[pisp] version %08lx\n", version);

	if (!pisp_version_known(version))
		return VCERR_UNSUPPORTED;

	if (!pisp_hw_stop_job(base))
		return VCERR_TRANSPORT;

	mmio_write32(PISP_AXI_MINOR1, regs + PISP_REG_AXI);
	base->version = version;
	return 0;
}

/**
 * pisp_hw_up() - Claim the block and start it.
 * @base: the library base, its lock held
 *
 * The claim (hw_claim.h) prevents another driver from using the block at the
 * same time.  The block's interrupts stay off until the engine enables them.
 *
 * Return: 0 with the block started and base->version set; VCERR_UNSUPPORTED if
 * there is no block that this backend can use; VCERR_TRANSPORT if another
 * driver has claimed the block, its clock cannot be switched on, or it does
 * not become idle.
 */
LONG pisp_hw_up(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (base->block_up)
		return 0;
	if (!base->block_found || base->stopped)
		return VCERR_UNSUPPORTED;
	if (!hw_claim_take(SysBase, &base->claim, (CONST_STRPTR)base->block.name))
		return VCERR_TRANSPORT;
	LONG error;
	if (iommu_translates(&base->block))
	{
		Kprintf("[pisp] the IOMMU translates the block's addresses: not supported\n");
		error = VCERR_UNSUPPORTED;
	}
	else if (!clock_on(base))
		error = VCERR_TRANSPORT;
	else
	{
		error = block_prepare(base);
		if (error != 0)
			clock_restore(base);
	}
	if (error != 0)
	{
		hw_claim_release(SysBase, &base->claim);
		return error;
	}
	base->probed = TRUE;
	base->block_up = TRUE;
	return 0;
}

/**
 * pisp_hw_down() - Stop the block, restore its clock and release the claim.
 * @base: the library base, its lock held, no job running
 *
 * After a reset has begun this only marks the block as stopped.  The mailbox
 * must not be used then, and the machine restarts anyway.
 */
void pisp_hw_down(struct PispBase *base)
{
	struct ExecBase *SysBase = base->SysBase;
	if (!base->block_up)
		return;
	base->block_up = FALSE;
	if (base->stopped)
		return;
	(void)pisp_hw_stop_job(base);
	clock_restore(base);
	hw_claim_release(SysBase, &base->claim);
}

/**
 * pisp_probe() - Read the block's version, once.
 * @base: the library base, its lock held
 *
 * videocodec.library reads the codec table long before it opens a session, and
 * the table depends on the version.  The first call therefore starts the
 * block, reads the version and stops the block again.  If the block cannot be
 * started, the version stays 0 and the codec table is empty.
 */
void pisp_probe(struct PispBase *base)
{
	if (base->probed)
		return;
	base->probed = TRUE;
	if (pisp_hw_up(base) == 0 && base->session_count == 0)
		pisp_hw_down(base);
}
