/*
 * Copyright 2012-2026, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ithamar R. Adema <ithamar@upgrade-android.com>
 */


#include <debug_support.h>

#include "arch_debug_support.h"


/*!	Code built without frame pointers leaves no chain of frames to follow, so
	the stack is scanned instead: a frame is reported for every word on it
	that points just behind a call instruction (BL or BLX). That may also
	report stale return addresses, but it does not depend on how the code
	was compiled.
*/


static const int32 kMaxScanWords = 2048;
static const int32 kChunkWords = 64;
static const int32 kMaxCodeAreas = 128;


struct code_areas {
	int32	count;
	addr_t	start[kMaxCodeAreas];
	addr_t	end[kMaxCodeAreas];

	void Init(team_id team)
	{
		count = 0;
		area_info info;
		ssize_t cookie = 0;
		while (count < kMaxCodeAreas
			&& get_next_area_info(team, &cookie, &info) == B_OK) {
			if ((info.protection & B_EXECUTE_AREA) == 0)
				continue;
			start[count] = (addr_t)info.address;
			end[count] = (addr_t)info.address + info.size;
			count++;
		}
	}

	bool Contains(addr_t address) const
	{
		for (int32 i = 0; i < count; i++) {
			if (address >= start[i] && address < end[i])
				return true;
		}
		return false;
	}
};


static bool
is_call_instruction(uint32 instruction)
{
	// BL <label> (any condition but "never")
	if ((instruction & 0x0f000000) == 0x0b000000
		&& (instruction & 0xf0000000) != 0xf0000000) {
		return true;
	}
	// BLX <label>
	if ((instruction & 0xfe000000) == 0xfa000000)
		return true;
	// BLX <register>
	if ((instruction & 0x0ffffff0) == 0x012fff30)
		return true;

	return false;
}


static bool
is_return_address(debug_context *context, const code_areas& areas,
	uint32 address)
{
	if ((address & 3) != 0 || !areas.Contains(address - 4))
		return false;

	uint32 instruction;
	if (debug_read_memory(context, (const void*)(address - 4), &instruction,
			sizeof(instruction)) != sizeof(instruction)) {
		return false;
	}

	return is_call_instruction(instruction);
}


status_t
arch_debug_get_instruction_pointer(debug_context *context, thread_id thread,
	void **ip, void **stackFrameAddress)
{
	debug_cpu_state cpuState;
	status_t error = debug_get_cpu_state(context, thread, NULL, &cpuState);
	if (error != B_OK)
		return error;

	*ip = (void*)cpuState.r15;
	*stackFrameAddress = (void*)cpuState.r13;
		// arch_debug_get_stack_frame() scans the stack from here

	return B_OK;
}


status_t
arch_debug_get_stack_frame(debug_context *context, void *stackFrameAddress,
	debug_stack_frame_info *stackFrameInfo)
{
	uint32* address = (uint32*)stackFrameAddress;
	if (address == NULL || ((addr_t)address & 3) != 0)
		return B_BAD_VALUE;

	// only look at what could point into code
	code_areas areas;
	areas.Init(context->team);

	for (int32 scanned = 0; scanned < kMaxScanWords;
			scanned += kChunkWords) {
		uint32 words[kChunkWords];
		ssize_t bytesRead = debug_read_memory(context, address + scanned,
			words, sizeof(words));
		if (bytesRead < (ssize_t)sizeof(uint32))
			return bytesRead < 0 ? bytesRead : B_ERROR;

		int32 count = bytesRead / sizeof(uint32);
		for (int32 i = 0; i < count; i++) {
			if (!is_return_address(context, areas, words[i]))
				continue;

			stackFrameInfo->frame = address + scanned + i;
			stackFrameInfo->parent_frame = address + scanned + i + 1;
			stackFrameInfo->return_address = (void*)words[i];
			return B_OK;
		}

		if (count < kChunkWords)
			break;
	}

	return B_ENTRY_NOT_FOUND;
}
