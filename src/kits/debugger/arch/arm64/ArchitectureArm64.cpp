/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "ArchitectureArm64.h"

#include <algorithm>
#include <new>

#include <String.h>

#include <AutoDeleter.h>

#include "Arm64AssemblyLanguage.h"
#include "CfaContext.h"
#include "CpuStateArm64.h"
#include "DisassembledCode.h"
#include "FunctionDebugInfo.h"
#include "InstructionInfo.h"
#include "NoOpStackFrameDebugInfo.h"
#include "RegisterMap.h"
#include "StackFrame.h"
#include "Statement.h"
#include "TeamMemory.h"
#include "ValueLocation.h"

#include "disasm/DisassemblerArm64.h"


// The DWARF registers 0 to 30 are x0 to x30, 31 is sp, and 32 is pc.
static const int32 kDwarfStackPointer = 31;
static const int32 kDwarfProgramCounter = 32;
static const int32 kDwarfRegisterCount = 33;

static const target_size_t kInstructionSize = 4;
static const target_size_t kMaxPrologueSize = 128;
static const int32 kMaxEpilogueInstructions = 8;


static const char* const kRegisterNames[] = {
	"x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	"x12", "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21",
	"x22", "x23", "x24", "x25", "x26", "x27", "x28", "fp", "lr"
};


// #pragma mark - instructions of the function prologue and epilogue


static inline int64
sign_extend(uint32 value, int bits)
{
	int64 sign = (int64)1 << (bits - 1);
	return ((int64)value ^ sign) - sign;
}


/*!	Checks for "stp x29, x30, [sp, #offset]", also with pre-indexing. */
static bool
is_store_frame_record(uint32 code, int64& _offset, bool& _preIndex)
{
	if ((code & 0xfe407fff) != 0xa8007bfd)
		return false;
	uint32 mode = (code >> 23) & 3;
	_preIndex = mode == 3;
	_offset = sign_extend((code >> 15) & 0x7f, 7) * 8;
	return mode == 2 || mode == 3;
}


/*!	Checks for "ldp x29, x30, [sp...]" and "ldr x30, [sp...]" with any kind of
	indexing.
*/
static bool
is_load_link_register(uint32 code)
{
	return (code & 0xfe407fff) == 0xa8407bfd
		|| (code & 0xfee003ff) == 0xf84003fe
		|| (code & 0xffc003ff) == 0xf94003fe;
}


/*!	Checks for "mov x29, sp" and "add x29, sp, #offset". */
static bool
is_set_frame_pointer(uint32 code)
{
	return (code & 0xffc003ff) == 0x910003fd;
}


/*!	Checks for "ret" and its pointer authenticating variants. */
static bool
is_return(uint32 code)
{
	return (code & 0xfffffc1f) == 0xd65f0000 || (code & 0xfffffbff) == 0xd65f0bff;
}


/*!	Checks for branches and calls. */
static bool
is_branch(uint32 code)
{
	return (code & 0x7c000000) == 0x14000000	// b, bl
		|| (code & 0xfe000000) == 0x54000000	// b.cond
		|| (code & 0x7c000000) == 0x34000000	// cbz, cbnz, tbz, tbnz
		|| (code & 0xfe000000) == 0xd6000000;	// br, blr, ret
}


/*!	Checks for the instructions compilers use to change sp. */
static bool
is_change_stack_pointer(uint32 code)
{
	// add/sub sp, sp, #immediate
	if ((code & 0xbf8003ff) == 0x910003ff)
		return true;
	// stp/ldp and str/ldr with pre- or post-indexing on sp
	if ((code & 0x3a8003e0) == 0x288003e0)
		return true;
	return (code & 0x3b2007e0) == 0x380007e0;
}


// #pragma mark - ToDwarfRegisterMap


struct ArchitectureArm64::ToDwarfRegisterMap : RegisterMap {
	virtual int32 CountRegisters() const
	{
		return ARM64_REGISTER_COUNT;
	}

	virtual int32 MapRegisterIndex(int32 index) const
	{
		if (index == ARM64_REGISTER_PC)
			return kDwarfProgramCounter;
		if (index == ARM64_REGISTER_SP)
			return kDwarfStackPointer;
		if (index >= ARM64_REGISTER_X0 && index <= ARM64_REGISTER_LR)
			return index - ARM64_REGISTER_X0;
		return -1;
	}
};


// #pragma mark - FromDwarfRegisterMap


struct ArchitectureArm64::FromDwarfRegisterMap : RegisterMap {
	virtual int32 CountRegisters() const
	{
		return kDwarfRegisterCount;
	}

	virtual int32 MapRegisterIndex(int32 index) const
	{
		if (index == kDwarfProgramCounter)
			return ARM64_REGISTER_PC;
		if (index == kDwarfStackPointer)
			return ARM64_REGISTER_SP;
		if (index >= 0 && index < kDwarfStackPointer)
			return ARM64_REGISTER_X0 + index;
		return -1;
	}
};


// #pragma mark - ArchitectureArm64


ArchitectureArm64::ArchitectureArm64(TeamMemory* teamMemory)
	:
	Architecture(teamMemory, 8, sizeof(arm64_debug_cpu_state), false),
	fAssemblyLanguage(NULL),
	fToDwarfRegisterMap(NULL),
	fFromDwarfRegisterMap(NULL)
{
}


ArchitectureArm64::~ArchitectureArm64()
{
	if (fToDwarfRegisterMap != NULL)
		fToDwarfRegisterMap->ReleaseReference();
	if (fFromDwarfRegisterMap != NULL)
		fFromDwarfRegisterMap->ReleaseReference();
	if (fAssemblyLanguage != NULL)
		fAssemblyLanguage->ReleaseReference();
}


status_t
ArchitectureArm64::Init()
{
	fAssemblyLanguage = new(std::nothrow) Arm64AssemblyLanguage;
	if (fAssemblyLanguage == NULL)
		return B_NO_MEMORY;

	try {
		// in the order of their indices
		_AddRegister(ARM64_REGISTER_PC, "pc", B_UINT64_TYPE,
			REGISTER_TYPE_INSTRUCTION_POINTER, false);
		_AddRegister(ARM64_REGISTER_SP, "sp", B_UINT64_TYPE,
			REGISTER_TYPE_STACK_POINTER, true);
		for (int32 i = ARM64_REGISTER_X0; i <= ARM64_REGISTER_LR; i++) {
			// x18 is the platform register, x19 to x29 are callee saved
			_AddRegister(i, kRegisterNames[i - ARM64_REGISTER_X0],
				B_UINT64_TYPE, i == ARM64_REGISTER_LR
					? REGISTER_TYPE_RETURN_ADDRESS
					: REGISTER_TYPE_GENERAL_PURPOSE,
				i >= ARM64_REGISTER_X18 && i <= ARM64_REGISTER_FP);
		}
		_AddRegister(ARM64_REGISTER_SPSR, "spsr", B_UINT32_TYPE,
			REGISTER_TYPE_SPECIAL_PURPOSE, false);
	} catch (std::bad_alloc&) {
		return B_NO_MEMORY;
	}

	fToDwarfRegisterMap = new(std::nothrow) ToDwarfRegisterMap;
	fFromDwarfRegisterMap = new(std::nothrow) FromDwarfRegisterMap;

	if (fToDwarfRegisterMap == NULL || fFromDwarfRegisterMap == NULL)
		return B_NO_MEMORY;

	return B_OK;
}


int32
ArchitectureArm64::StackGrowthDirection() const
{
	return STACK_GROWTH_DIRECTION_NEGATIVE;
}


int32
ArchitectureArm64::CountRegisters() const
{
	return fRegisters.Count();
}


const Register*
ArchitectureArm64::Registers() const
{
	return fRegisters.Elements();
}


status_t
ArchitectureArm64::InitRegisterRules(CfaContext& context) const
{
	status_t error = Architecture::InitRegisterRules(context);
	if (error != B_OK)
		return error;

	// The return address is the unwound value of lr. Leave the pc undefined,
	// CpuStateArm64::InstructionPointer() returns lr then.
	context.RegisterRule(kDwarfProgramCounter)->SetToUndefined();

	return B_OK;
}


status_t
ArchitectureArm64::GetDwarfRegisterMaps(RegisterMap** _toDwarf,
	RegisterMap** _fromDwarf) const
{
	if (_toDwarf != NULL) {
		*_toDwarf = fToDwarfRegisterMap;
		fToDwarfRegisterMap->AcquireReference();
	}

	if (_fromDwarf != NULL) {
		*_fromDwarf = fFromDwarfRegisterMap;
		fFromDwarfRegisterMap->AcquireReference();
	}

	return B_OK;
}


status_t
ArchitectureArm64::GetCpuFeatures(uint32& flags)
{
	// TODO: implement if/when it winds up being needed.
	flags = 0;
	return B_OK;
}


status_t
ArchitectureArm64::CreateCpuState(CpuState*& _state)
{
	CpuStateArm64* state = new(std::nothrow) CpuStateArm64;
	if (state == NULL)
		return B_NO_MEMORY;

	_state = state;
	return B_OK;
}


status_t
ArchitectureArm64::CreateCpuState(const void* cpuStateData, size_t size,
	CpuState*& _state)
{
	if (size != sizeof(arm64_debug_cpu_state))
		return B_BAD_VALUE;

	CpuStateArm64* state = new(std::nothrow) CpuStateArm64(
		*(const arm64_debug_cpu_state*)cpuStateData);
	if (state == NULL)
		return B_NO_MEMORY;

	_state = state;
	return B_OK;
}


status_t
ArchitectureArm64::CreateStackFrame(Image* image, FunctionDebugInfo* function,
	CpuState* _cpuState, bool isTopFrame, StackFrame*& _frame,
	CpuState*& _previousCpuState)
{
	CpuStateArm64* cpuState = dynamic_cast<CpuStateArm64*>(_cpuState);
	target_addr_t pc = cpuState->InstructionPointer();

	// Usually x29 points to the frame record: the caller's x29 and the return
	// address. Only in the top frame it may not have been created yet or not
	// exist anymore. The return address is still in lr then, unless the record
	// has just been written, but x29 doesn't point to it yet.
	target_addr_t recordAddress = cpuState->StackFramePointer();
	bool stackPointerUnchanged = false;
	bool hasFrame = true;
	if (isTopFrame) {
		hasFrame = _FindFrameRecord(function, cpuState, recordAddress,
			stackPointerUnchanged);
	}

	target_addr_t previousFramePointer = 0;
	target_addr_t returnAddress = 0;
	if (hasFrame) {
		uint64 record[2];
		if (recordAddress != 0 && fTeamMemory->ReadMemory(recordAddress, record,
				sizeof(record)) == (ssize_t)sizeof(record)) {
			previousFramePointer = record[0];
			returnAddress = record[1];
		}
	} else {
		previousFramePointer = cpuState->StackFramePointer();
		returnAddress = cpuState->RegisterValue(ARM64_REGISTER_LR);
		recordAddress = 0;
	}

	// create the stack frame
	StackFrameDebugInfo* stackFrameDebugInfo
		= new(std::nothrow) NoOpStackFrameDebugInfo;
	if (stackFrameDebugInfo == NULL)
		return B_NO_MEMORY;
	BReference<StackFrameDebugInfo> stackFrameDebugInfoReference(
		stackFrameDebugInfo, true);

	StackFrame* frame = new(std::nothrow) StackFrame(hasFrame
			? STACK_FRAME_TYPE_STANDARD : STACK_FRAME_TYPE_FRAMELESS,
		cpuState, recordAddress, pc, stackFrameDebugInfo);
	if (frame == NULL)
		return B_NO_MEMORY;
	BReference<StackFrame> frameReference(frame, true);

	status_t error = frame->Init();
	if (error != B_OK)
		return error;

	// create the CPU state, if we have any info
	CpuStateArm64* previousCpuState = NULL;
	if (returnAddress != 0) {
		previousCpuState = new(std::nothrow) CpuStateArm64;
		if (previousCpuState == NULL)
			return B_NO_MEMORY;

		previousCpuState->SetRegister(ARM64_REGISTER_FP, previousFramePointer);
		previousCpuState->SetRegister(ARM64_REGISTER_PC, returnAddress);
		if (stackPointerUnchanged) {
			previousCpuState->SetRegister(ARM64_REGISTER_SP,
				cpuState->StackPointer());
		}
		frame->SetPreviousCpuState(previousCpuState);
	}

	frame->SetReturnAddress(returnAddress);

	_frame = frameReference.Detach();
	_previousCpuState = previousCpuState;
	return B_OK;
}


void
ArchitectureArm64::UpdateStackFrameCpuState(const StackFrame* frame,
	Image* previousImage, FunctionDebugInfo* previousFunction,
	CpuState* previousCpuState)
{
	// This is not a top frame, so we want to offset pc to the previous
	// (calling) instruction.
	target_addr_t pc = previousCpuState->InstructionPointer();
	if (previousFunction != NULL && pc > previousFunction->Address())
		pc -= kInstructionSize;
	previousCpuState->SetInstructionPointer(pc);
}


status_t
ArchitectureArm64::ReadValueFromMemory(target_addr_t address, uint32 valueType,
	BVariant& _value) const
{
	uint8 buffer[64];
	size_t size = BVariant::SizeOfType(valueType);
	if (size == 0 || size > sizeof(buffer))
		return B_BAD_VALUE;

	ssize_t bytesRead = fTeamMemory->ReadMemory(address, buffer, size);
	if (bytesRead < 0)
		return bytesRead;
	if ((size_t)bytesRead != size)
		return B_ERROR;

	// TODO: We need to swap endianess, if the host is big endian!

	switch (valueType) {
		case B_INT8_TYPE:
			_value.SetTo(*(int8*)buffer);
			return B_OK;
		case B_UINT8_TYPE:
			_value.SetTo(*(uint8*)buffer);
			return B_OK;
		case B_INT16_TYPE:
			_value.SetTo(*(int16*)buffer);
			return B_OK;
		case B_UINT16_TYPE:
			_value.SetTo(*(uint16*)buffer);
			return B_OK;
		case B_INT32_TYPE:
			_value.SetTo(*(int32*)buffer);
			return B_OK;
		case B_UINT32_TYPE:
			_value.SetTo(*(uint32*)buffer);
			return B_OK;
		case B_INT64_TYPE:
			_value.SetTo(*(int64*)buffer);
			return B_OK;
		case B_UINT64_TYPE:
			_value.SetTo(*(uint64*)buffer);
			return B_OK;
		case B_FLOAT_TYPE:
			_value.SetTo(*(float*)buffer);
				// TODO: float on the host might work differently!
			return B_OK;
		case B_DOUBLE_TYPE:
			_value.SetTo(*(double*)buffer);
				// TODO: double on the host might work differently!
			return B_OK;
		default:
			return B_BAD_VALUE;
	}
}


status_t
ArchitectureArm64::ReadValueFromMemory(target_addr_t addressSpace,
	target_addr_t address, uint32 valueType, BVariant& _value) const
{
	// n/a on this architecture
	return B_BAD_VALUE;
}


status_t
ArchitectureArm64::DisassembleCode(FunctionDebugInfo* function,
	const void* buffer, size_t bufferSize, DisassembledCode*& _sourceCode)
{
	DisassembledCode* source = new(std::nothrow) DisassembledCode(
		fAssemblyLanguage);
	if (source == NULL)
		return B_NO_MEMORY;
	BReference<DisassembledCode> sourceReference(source, true);

	// init disassembler
	DisassemblerArm64 disassembler;
	status_t error = disassembler.Init(function->Address(), buffer, bufferSize);
	if (error != B_OK)
		return error;

	// add a function name line
	BString functionName(function->PrettyName());
	if (!source->AddCommentLine((functionName << ':').String()))
		return B_NO_MEMORY;

	// disassemble the instructions
	BString line;
	target_addr_t instructionAddress;
	target_size_t instructionSize;
	bool breakpointAllowed;
	while (disassembler.GetNextInstruction(line, instructionAddress,
				instructionSize, breakpointAllowed) == B_OK) {
// TODO: Respect breakpointAllowed!
		if (!source->AddInstructionLine(line, instructionAddress,
				instructionSize)) {
			return B_NO_MEMORY;
		}
	}

	_sourceCode = sourceReference.Detach();
	return B_OK;
}


status_t
ArchitectureArm64::GetStatement(FunctionDebugInfo* function,
	target_addr_t address, Statement*& _statement)
{
// TODO: This is not architecture dependent anymore!
	// get the instruction info
	InstructionInfo info;
	status_t error = GetInstructionInfo(address, info, NULL);
	if (error != B_OK)
		return error;

	// create a statement
	ContiguousStatement* statement = new(std::nothrow) ContiguousStatement(
		SourceLocation(-1), TargetAddressRange(info.Address(), info.Size()));
	if (statement == NULL)
		return B_NO_MEMORY;

	_statement = statement;
	return B_OK;
}


status_t
ArchitectureArm64::GetInstructionInfo(target_addr_t address,
	InstructionInfo& _info, CpuState* state)
{
	uint8 buffer[kInstructionSize];
	ssize_t bytesRead = fTeamMemory->ReadMemory(address, buffer,
		sizeof(buffer));
	if (bytesRead < 0)
		return bytesRead;

	DisassemblerArm64 disassembler;
	status_t error = disassembler.Init(address, buffer, bytesRead);
	if (error != B_OK)
		return error;

	return disassembler.GetNextInstructionInfo(_info, state);
}


bool
ArchitectureArm64::IsBehindSyscall(target_addr_t address)
{
	uint32 code;
	if (address < kInstructionSize || fTeamMemory->ReadMemory(
			address - kInstructionSize, &code, sizeof(code))
				!= (ssize_t)sizeof(code)) {
		return false;
	}

	return (code & 0xffe0001f) == 0xd4000001;
		// svc #number
}


status_t
ArchitectureArm64::ResolvePICFunctionAddress(target_addr_t instructionAddress,
	CpuState* state, target_addr_t& _targetAddress)
{
	// The PLT entry of the function is
	//		adrp x16, page
	//		ldr x17, [x16, #offset]
	//		add x16, x16, #offset
	//		br x17
	// optionally preceded by "bti c".
	uint32 code[3];
	if (fTeamMemory->ReadMemory(instructionAddress, code, sizeof(code))
			!= (ssize_t)sizeof(code)) {
		return B_BAD_VALUE;
	}

	int32 index = 0;
	if (code[0] == 0xd503245f) {
		index++;
		instructionAddress += kInstructionSize;
	}

	uint32 adrp = code[index];
	uint32 load = code[index + 1];
	if ((adrp & 0x9f00001f) != 0x90000010 || (load & 0xffc003ff) != 0xf9400211)
		return B_BAD_VALUE;

	int64 page = sign_extend(((adrp >> 3) & 0x1ffffc) | ((adrp >> 29) & 3), 21);
	target_addr_t slot = (instructionAddress & ~(target_addr_t)0xfff)
		+ page * 0x1000 + ((load >> 10) & 0xfff) * 8;

	uint64 subroutineAddress;
	if (fTeamMemory->ReadMemory(slot, &subroutineAddress,
			sizeof(subroutineAddress))
				!= (ssize_t)sizeof(subroutineAddress)) {
		return B_BAD_VALUE;
	}

	_targetAddress = subroutineAddress;
	return B_OK;
}


status_t
ArchitectureArm64::GetWatchpointDebugCapabilities(int32& _maxRegisterCount,
	int32& _maxBytesPerRegister, uint8& _watchpointCapabilityFlags)
{
	// the kernel doesn't support watchpoints on this architecture yet
	_maxRegisterCount = 0;
	_maxBytesPerRegister = 0;
	_watchpointCapabilityFlags = 0;

	return B_OK;
}


status_t
ArchitectureArm64::GetReturnAddressLocation(StackFrame* frame,
	target_size_t valueSize, ValueLocation*& _location)
{
	// Values of up to 16 bytes are returned in x0 and x1. The caller passes
	// the address for larger ones in x8, but the callee needn't preserve it,
	// so we don't know where they are.
	// TODO: Floating point values are returned in v0, which isn't part of the
	// debug_cpu_state yet.
	if (valueSize > 16)
		return B_UNSUPPORTED;

	ValueLocation* location = new(std::nothrow) ValueLocation(IsBigEndian());
	if (location == NULL)
		return B_NO_MEMORY;
	BReference<ValueLocation> locationReference(location, true);

	for (int32 i = 0; valueSize > 0; i++) {
		ValuePieceLocation piece;
		target_size_t size = valueSize < 8 ? valueSize : 8;
		piece.SetSize(size);
		piece.SetToRegister(ARM64_REGISTER_X0 + i);
		if (!location->AddPiece(piece))
			return B_NO_MEMORY;
		valueSize -= size;
	}

	_location = locationReference.Detach();
	return B_OK;
}


void
ArchitectureArm64::_AddRegister(int32 index, const char* name,
	uint32 valueType, register_type type, bool calleePreserved)
{
	if (!fRegisters.Add(Register(index, name,
			8 * BVariant::SizeOfType(valueType), valueType, type,
			calleePreserved))) {
		throw std::bad_alloc();
	}
}


/*!	Finds the frame record of the function the thread is executing.

	\param _address The address of the frame record. Must be initialized to the
		value of the frame pointer.
	\param _stackPointerUnchanged Set to \c true, if the stack pointer still has
		the value it had when the function was called.
	\return \c false, if there's no frame record (anymore), i.e. the return
		address is still in lr.
*/
bool
ArchitectureArm64::_FindFrameRecord(FunctionDebugInfo* function,
	const CpuStateArm64* cpuState, target_addr_t& _address,
	bool& _stackPointerUnchanged) const
{
	target_addr_t pc = cpuState->InstructionPointer();
	_stackPointerUnchanged = false;

	uint32 code;
	if (fTeamMemory->ReadMemory(pc, &code, sizeof(code))
			!= (ssize_t)sizeof(code)) {
		// Most likely a call of a bogus function pointer: nothing has been
		// executed yet.
		_stackPointerUnchanged = true;
		return false;
	}

	// If the function returns soon without loading lr first, we're in a function
	// without a frame record, like a syscall stub, or at the end of an epilogue.
	bool stackPointerUnchanged = true;
	for (int32 i = 0; i < kMaxEpilogueInstructions; i++) {
		if (fTeamMemory->ReadMemory(pc + i * kInstructionSize, &code,
				sizeof(code)) != (ssize_t)sizeof(code)
			|| is_load_link_register(code)) {
			break;
		}
		if (is_return(code)) {
			_stackPointerUnchanged = stackPointerUnchanged;
			return false;
		}
		if (is_branch(code))
			break;
		if (is_change_stack_pointer(code))
			stackPointerUnchanged = false;
	}

	if (function == NULL || pc < function->Address())
		return true;

	// look at the instructions executed so far
	uint32 buffer[kMaxPrologueSize / kInstructionSize];
	target_size_t size = std::min(function->Size(), kMaxPrologueSize);
	ssize_t bytesRead = fTeamMemory->ReadMemory(function->Address(), buffer,
		size);
	if (bytesRead < (ssize_t)kInstructionSize)
		return true;
	int32 count = bytesRead / kInstructionSize;
	int32 executed = (pc - function->Address()) / kInstructionSize;

	bool recordWritten = false;
	int32 i = 0;
	_stackPointerUnchanged = true;
	int64 recordOffset = 0;
		// from the current sp
	for (; i < count && i < executed; i++) {
		bool preIndex;
		int64 offset;
		if (is_store_frame_record(buffer[i], offset, preIndex)) {
			recordWritten = true;
			recordOffset = preIndex ? 0 : offset;
		} else if (recordWritten && is_set_frame_pointer(buffer[i]))
			break;
		if (is_change_stack_pointer(buffer[i]))
			_stackPointerUnchanged = false;
	}

	if (i == executed) {
		// still in the prologue, or a function without a frame record
		if (recordWritten)
			_address = cpuState->StackPointer() + recordOffset;
		return recordWritten;
	}

	// Either the frame record has been written, or this is a large function that
	// doesn't start with writing it. We can't tell then, so rely on the frame
	// pointer.
	_stackPointerUnchanged = false;
	return true;
}
