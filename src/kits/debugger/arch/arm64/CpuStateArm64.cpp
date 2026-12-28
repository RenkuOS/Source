/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "CpuStateArm64.h"

#include <new>

#include <string.h>

#include "Register.h"


CpuStateArm64::CpuStateArm64()
	:
	fSetRegisters()
{
	memset(fRegisters, 0, sizeof(fRegisters));
}


CpuStateArm64::CpuStateArm64(const arm64_debug_cpu_state& state)
	:
	fSetRegisters()
{
	for (int32 i = 0; i < 30; i++)
		SetRegister(ARM64_REGISTER_X0 + i, state.x[i]);
	SetRegister(ARM64_REGISTER_LR, state.lr);
	SetRegister(ARM64_REGISTER_SP, state.sp);
	SetRegister(ARM64_REGISTER_PC, state.elr);
	SetRegister(ARM64_REGISTER_SPSR, state.spsr);
}


CpuStateArm64::~CpuStateArm64()
{
}


status_t
CpuStateArm64::Clone(CpuState*& _clone) const
{
	CpuStateArm64* newState = new(std::nothrow) CpuStateArm64();
	if (newState == NULL)
		return B_NO_MEMORY;

	memcpy(newState->fRegisters, fRegisters, sizeof(fRegisters));
	newState->fSetRegisters = fSetRegisters;

	_clone = newState;
	return B_OK;
}


status_t
CpuStateArm64::UpdateDebugState(void* state, size_t size) const
{
	if (size != sizeof(arm64_debug_cpu_state))
		return B_BAD_VALUE;

	arm64_debug_cpu_state* arm64State = (arm64_debug_cpu_state*)state;

	for (int32 i = 0; i < 30; i++)
		arm64State->x[i] = RegisterValue(ARM64_REGISTER_X0 + i);
	arm64State->lr = RegisterValue(ARM64_REGISTER_LR);
	arm64State->sp = RegisterValue(ARM64_REGISTER_SP);
	arm64State->elr = InstructionPointer();
	arm64State->spsr = RegisterValue(ARM64_REGISTER_SPSR);

	return B_OK;
}


/*!	The unwound state of a caller has no pc of its own: the callee returns to
	the address in its link register.
*/
target_addr_t
CpuStateArm64::InstructionPointer() const
{
	return IsRegisterSet(ARM64_REGISTER_PC)
		? RegisterValue(ARM64_REGISTER_PC) : RegisterValue(ARM64_REGISTER_LR);
}


void
CpuStateArm64::SetInstructionPointer(target_addr_t address)
{
	SetRegister(ARM64_REGISTER_PC, address);
}


target_addr_t
CpuStateArm64::StackFramePointer() const
{
	return RegisterValue(ARM64_REGISTER_FP);
}


target_addr_t
CpuStateArm64::StackPointer() const
{
	return RegisterValue(ARM64_REGISTER_SP);
}


bool
CpuStateArm64::GetRegisterValue(const Register* reg, BVariant& _value) const
{
	int32 index = reg->Index();
	if (!IsRegisterSet(index))
		return false;

	if (reg->BitSize() == 32)
		_value.SetTo((uint32)fRegisters[index]);
	else
		_value.SetTo(fRegisters[index]);
	return true;
}


bool
CpuStateArm64::SetRegisterValue(const Register* reg, const BVariant& value)
{
	int32 index = reg->Index();
	if (index < 0 || index >= ARM64_REGISTER_COUNT)
		return false;

	SetRegister(index, value.ToUInt64());
	return true;
}


bool
CpuStateArm64::IsRegisterSet(int32 index) const
{
	return index >= 0 && index < ARM64_REGISTER_COUNT && fSetRegisters[index];
}


uint64
CpuStateArm64::RegisterValue(int32 index) const
{
	return IsRegisterSet(index) ? fRegisters[index] : 0;
}


void
CpuStateArm64::SetRegister(int32 index, uint64 value)
{
	if (index < 0 || index >= ARM64_REGISTER_COUNT)
		return;

	fRegisters[index] = value;
	fSetRegisters[index] = 1;
}
