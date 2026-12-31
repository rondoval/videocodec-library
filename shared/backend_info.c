/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * backend_info.c - the common part of a backend's VCB_GetInfo()
 * (backend_info.h).
 */
#include <exec/types.h>

#include <bits.h>
#include <memory.h>
#include <strutil.h>

#include <backend_info.h>

/**
 * backend_info_begin() - Start an answer to VCB_GetInfo().
 * @all:     the backend's own whole structure, filled here with what every backend says: the size to give back, the
 *           caller's room for counters, the ABI version and the backend's name
 * @caller:  the caller's structure, its Size set; may be NULL
 * @backend: the backend's name
 *
 * Return: TRUE; FALSE without a structure, or for one too short for the ABI version.
 */
BOOL backend_info_begin(struct VCInfo *all, const struct VCInfo *caller, const char *backend)
{
	if (caller == NULL || !VC_HAS_FIELD(caller->Size, struct VCInfo, ABIVersion))
		return FALSE;
	memset(all, 0, sizeof(*all));
	all->Size = umin(caller->Size, sizeof(*all));
	if (VC_HAS_FIELD(all->Size, struct VCInfo, MaxCounters) && caller->Counters != NULL)
	{
		all->Counters = caller->Counters;
		all->MaxCounters = caller->MaxCounters;
	}
	all->ABIVersion = VCB_ABI_VERSION;
	strlcpy((char *)all->Backend, backend, sizeof(all->Backend));
	return TRUE;
}

/**
 * backend_info_counter() - Add a counter to an answer.
 * @all:   the answer, begun; NumCounters goes up even when the caller's list has no room for the counter, so the
 *         caller learns how many there are
 * @name:  the counter's name
 * @value: its value
 */
void backend_info_counter(struct VCInfo *all, const char *name, ULONG value)
{
	if (all->NumCounters < all->MaxCounters)
	{
		struct VCCounter *counter = &all->Counters[all->NumCounters];
		strlcpy((char *)counter->Name, name, sizeof(counter->Name));
		counter->Value = value;
	}
	all->NumCounters++;
}

/**
 * backend_info_end() - Give the answer to the caller, as much of it as the caller's structure holds.
 * @caller: the caller's structure
 * @all:    the answer
 */
void backend_info_end(struct VCInfo *caller, const struct VCInfo *all)
{
	memcpy(caller, all, all->Size);
}
