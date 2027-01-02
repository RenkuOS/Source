/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "DisassemblerArm64.h"

#include <string.h>

#include <ByteOrder.h>
#include <OS.h>

#include "Arm64Decoder.h"
#include "CpuStateArm64.h"
#include "InstructionInfo.h"


static const size_t kInstructionSize = 4;


static bool
decode(target_addr_t address, const uint8* code, BString& _line,
	arm64_instruction& _instruction)
{
	uint32 instruction;
	memcpy(&instruction, code, kInstructionSize);
	instruction = B_LENDIAN_TO_HOST_INT32(instruction);
		// instructions are little endian, even if the data is big endian

	char text[128];
	arm64_decode(instruction, address, text, sizeof(text), _instruction);
	_line.SetToFormat("0x%016" B_PRIx64 ": %08" B_PRIx32 "  %s", address,
		instruction, text);
	return _line.Length() > 0;
}


DisassemblerArm64::DisassemblerArm64()
	:
	fAddress(0),
	fCode(NULL),
	fCodeSize(0)
{
}


DisassemblerArm64::~DisassemblerArm64()
{
}


status_t
DisassemblerArm64::Init(target_addr_t address, const void* code,
	size_t codeSize)
{
	fAddress = address;
	fCode = (const uint8*)code;
	fCodeSize = codeSize;
	return B_OK;
}


status_t
DisassemblerArm64::GetNextInstruction(BString& line, target_addr_t& _address,
	target_size_t& _size, bool& _breakpointAllowed)
{
	if (fCodeSize < kInstructionSize)
		return B_ENTRY_NOT_FOUND;

	arm64_instruction instruction;
	if (!decode(fAddress, fCode, line, instruction))
		return B_NO_MEMORY;

	_address = fAddress;
	_size = kInstructionSize;
	_breakpointAllowed = true;

	fAddress += kInstructionSize;
	fCode += kInstructionSize;
	fCodeSize -= kInstructionSize;
	return B_OK;
}


status_t
DisassemblerArm64::GetNextInstructionInfo(InstructionInfo& _info,
	CpuState* state)
{
	if (fCodeSize < kInstructionSize)
		return B_ENTRY_NOT_FOUND;

	BString line;
	arm64_instruction instruction;
	if (!decode(fAddress, fCode, line, instruction))
		return B_NO_MEMORY;

	target_addr_t targetAddress = instruction.target;
	if (instruction.targetRegister >= 0 && instruction.targetRegister < 31) {
		CpuStateArm64* arm64State = dynamic_cast<CpuStateArm64*>(state);
		if (arm64State != NULL) {
			targetAddress = arm64State->RegisterValue(
				ARM64_REGISTER_X0 + instruction.targetRegister);
		}
	}

	instruction_type type = INSTRUCTION_TYPE_OTHER;
	if (instruction.kind == ARM64_INSTRUCTION_CALL)
		type = INSTRUCTION_TYPE_SUBROUTINE_CALL;
	else if (instruction.kind == ARM64_INSTRUCTION_JUMP)
		type = INSTRUCTION_TYPE_JUMP;

	target_addr_t address = fAddress;
	fAddress += kInstructionSize;
	fCode += kInstructionSize;
	fCodeSize -= kInstructionSize;

	if (!_info.SetTo(address, targetAddress, kInstructionSize, type, true,
			line)) {
		return B_NO_MEMORY;
	}
	return B_OK;
}
