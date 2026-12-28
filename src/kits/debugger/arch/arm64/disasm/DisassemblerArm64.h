/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef DISASSEMBLER_ARM64_H
#define DISASSEMBLER_ARM64_H


#include <String.h>

#include "Types.h"


class CpuState;
class InstructionInfo;


class DisassemblerArm64 {
public:
								DisassemblerArm64();
								~DisassemblerArm64();

			status_t			Init(target_addr_t address, const void* code,
									size_t codeSize);

			status_t			GetNextInstruction(BString& line,
									target_addr_t& _address,
									target_size_t& _size,
									bool& _breakpointAllowed);
			status_t			GetNextInstructionInfo(
									InstructionInfo& _info, CpuState* state);

private:
			target_addr_t		fAddress;
			const uint8*		fCode;
			size_t				fCodeSize;
};


#endif	// DISASSEMBLER_ARM64_H
