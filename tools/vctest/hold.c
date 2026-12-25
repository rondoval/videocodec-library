/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * hold.c - HOLD: the free RAM the VPU reaches taken, all but LEAVE MiB at the
 * end of the largest chunk, until Ctrl-C (tests/test_low_memory.py).  By
 * Allocate() on each memory header, as the DMA pool takes its arenas
 * (dma_mem.c): AllocMem() passes one of those headers over.
 */
#ifdef __INTELLISENSE__
#include <clib/exec_protos.h>
#else
#include <proto/exec.h>
#endif

#include <dos/dos.h>
#include <exec/execbase.h>
#include <exec/memory.h>

#include <args.h>
#include <emu68test/kv.h>

#include "commands.h"

const char hold_template[] = "LEAVE/N/A";

enum
{
	ARG_LEAVE
};

#define CHUNK_MIN (1024u * 1024u)
#define HELD_MAX 64u

struct held
{
	struct MemHeader *header;
	APTR at;
	ULONG size;
};

/**
 * in_reach() - Whether the VPU reaches a memory header's whole block.
 *
 * @header: the memory header
 * @vchiq:  what vchiq.device says of the reach
 *
 * Return: TRUE when it does.
 */
static BOOL in_reach(const struct MemHeader *header, const struct VchiqInfo *vchiq)
{
	return (ULONG)header->mh_Lower >= vchiq->vi_ReachStart && (ULONG)header->mh_Upper <= vchiq->vi_ReachEnd;
}

/**
 * chunk_largest() - A header's largest free chunk but @kept; NULL for none.
 *
 * @header: the memory header
 * @kept:   a chunk to skip
 *
 * Return: the chunk, NULL when there is none.
 */
static struct MemChunk *chunk_largest(const struct MemHeader *header, const struct MemChunk *kept)
{
	struct MemChunk *best = NULL;
	for (struct MemChunk *chunk = header->mh_First; chunk != NULL; chunk = chunk->mc_Next)
		if (chunk != kept && (best == NULL || chunk->mc_Bytes > best->mc_Bytes))
			best = chunk;
	return best;
}

/**
 * header_largest() - The memory header whose largest free chunk is the largest of all the VPU reaches.
 *
 * @vchiq: what vchiq.device says of the reach
 *
 * Under Forbid().
 *
 * Return: the header, NULL when the VPU reaches no free memory.
 */
static struct MemHeader *header_largest(const struct VchiqInfo *vchiq)
{
	struct MemHeader *largest = NULL;
	ULONG best = 0;
	for (struct Node *node = SysBase->MemList.lh_Head; node->ln_Succ != NULL; node = node->ln_Succ)
	{
		struct MemHeader *header = (struct MemHeader *)node;
		const struct MemChunk *chunk = in_reach(header, vchiq) ? chunk_largest(header, NULL) : NULL;
		if (chunk != NULL && chunk->mc_Bytes > best)
		{
			best = chunk->mc_Bytes;
			largest = header;
		}
	}
	return largest;
}

/**
 * do_hold() - HOLD: take the memory, wait for Ctrl-C, give it back.
 * @t:    the tool
 * @args: hold_template's
 *
 * Return: RETURN_OK; RETURN_ERROR when vchiq.device does not tell the reach.
 */
int do_hold(struct tool *t, LONG *args)
{
	(void)t;
	static struct held held[HELD_MAX];
	ULONG leave = arg_num(args, ARG_LEAVE, 0) << 20, count = 0, taken = 0;
	const struct MemChunk *kept = NULL;
	struct device_info device;
	LONG error;
	if (device_info_get(&device, &error) != 0 || device.info.vi_ReachEnd <= device.info.vi_ReachStart)
	{
		kv_str("fail", "vchiq.device does not tell what the VPU reaches");
		return RETURN_ERROR;
	}

	Forbid();
	const struct MemHeader *largest = header_largest(&device.info);
	for (struct Node *node = SysBase->MemList.lh_Head; node->ln_Succ != NULL; node = node->ln_Succ)
	{
		struct MemHeader *header = (struct MemHeader *)node;
		while (in_reach(header, &device.info) && count < HELD_MAX)
		{
			const struct MemChunk *chunk = chunk_largest(header, kept);
			if (chunk == NULL || chunk->mc_Bytes < CHUNK_MIN)
				break;
			BOOL leaving = header == largest && kept == NULL;
			ULONG size = leaving ? chunk->mc_Bytes - leave : chunk->mc_Bytes;
			APTR at = Allocate(header, size);
			if (at == NULL)
				break;
			held[count++] = (struct held){header, at, size};
			taken += size;
			if (leaving)
				kept = (const struct MemChunk *)((ULONG)at + size); /* what is left starts there */
		}
	}
	Permit();

	kv_unum("hold.chunks", count);
	kv_unum("hold.mib", taken >> 20);
	Wait(SIGBREAKF_CTRL_C);

	Forbid();
	for (ULONG i = 0; i < count; i++)
		Deallocate(held[i].header, held[i].at, held[i].size);
	Permit();
	return RETURN_OK;
}
