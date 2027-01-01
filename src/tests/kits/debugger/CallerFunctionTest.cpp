/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Creates stack traces of a made-up program and checks the function of each
	frame. A caller is known by its return address, the address after the call.
	If the call is the last instruction of a function, as that of abort() often
	is, the return address belongs to whatever comes next: another function,
	nothing, or not even the image.

	Run without arguments. Exit status 0, if all tests passed.
*/


#include <stdio.h>
#include <string.h>

#include <AutoLocker.h>

#include "Architecture.h"
#include "BasicFunctionDebugInfo.h"
#include "CpuState.h"
#include "DebuggerInterface.h"
#include "FunctionInstance.h"
#include "Image.h"
#include "ImageDebugInfo.h"
#include "ImageDebugInfoProvider.h"
#include "ImageInfo.h"
#include "NoOpStackFrameDebugInfo.h"
#include "SpecificImageDebugInfo.h"
#include "StackFrame.h"
#include "StackTrace.h"
#include "SymbolInfo.h"
#include "Team.h"
#include "TeamDebugInfo.h"


static const target_addr_t kTextBase = 0x10000;
static const target_size_t kTextSize = 0x1000;
static const target_size_t kCallSize = 4;

// first() and second() touch, after second() there is a gap, and last() ends
// with the image
static const struct {
	const char*		name;
	target_addr_t	address;
	target_size_t	size;
} kFunctions[] = {
	{ "first", kTextBase + 0x100, 0x100 },
	{ "second", kTextBase + 0x200, 0x100 },
	{ "last", kTextBase + 0xf00, 0x100 },
	{ "commpage_signal_handler", kTextBase + 0x800, 0x100 }
};


// The program counters of all frames, from the top. Ends with 0.
static const target_addr_t* sStack;


class TestCpuState : public CpuState {
public:
	TestCpuState(int32 index)
		:
		fIndex(index),
		fInstructionPointer(sStack[index])
	{
	}

	int32 Index() const { return fIndex; }

	virtual status_t Clone(CpuState*& _clone) const { return B_UNSUPPORTED; }
	virtual status_t UpdateDebugState(void* state, size_t size) const
		{ return B_UNSUPPORTED; }
	virtual target_addr_t InstructionPointer() const
		{ return fInstructionPointer; }
	virtual void SetInstructionPointer(target_addr_t address)
		{ fInstructionPointer = address; }
	virtual target_addr_t StackFramePointer() const
		{ return 0x1000 + fIndex * 0x10; }
	virtual target_addr_t StackPointer() const { return StackFramePointer(); }
	virtual bool GetRegisterValue(const Register* reg, BVariant& _value) const
		{ return false; }
	virtual bool SetRegisterValue(const Register* reg, const BVariant& value)
		{ return false; }

private:
	int32			fIndex;
	target_addr_t	fInstructionPointer;
};


class TestArchitecture : public Architecture {
public:
	TestArchitecture(TeamMemory* memory)
		:
		Architecture(memory, 8, 0, false)
	{
	}

	virtual status_t CreateStackFrame(Image* image, FunctionDebugInfo* function,
		CpuState* cpuState, bool isTopFrame, StackFrame*& _frame,
		CpuState*& _previousCpuState)
	{
		const int32 index = static_cast<TestCpuState*>(cpuState)->Index();
		BReference<StackFrameDebugInfo> info(new NoOpStackFrameDebugInfo, true);
		StackFrame* frame = new StackFrame(STACK_FRAME_TYPE_STANDARD, cpuState,
			cpuState->StackFramePointer(), cpuState->InstructionPointer(),
			info);
		if (frame->Init() != B_OK) {
			delete frame;
			return B_ERROR;
		}

		_previousCpuState = NULL;
		if (sStack[index + 1] != 0) {
			_previousCpuState = new TestCpuState(index + 1);
			frame->SetReturnAddress(sStack[index + 1]);
		}
		_frame = frame;
		return B_OK;
	}

	// as the real ones do, which need the function for it
	virtual void UpdateStackFrameCpuState(const StackFrame* frame,
		Image* previousImage, FunctionDebugInfo* previousFunction,
		CpuState* previousCpuState)
	{
		target_addr_t address = previousCpuState->InstructionPointer();
		if (previousFunction != NULL && address > previousFunction->Address())
			previousCpuState->SetInstructionPointer(address - kCallSize);
	}

	// not needed here
	virtual int32 StackGrowthDirection() const
		{ return STACK_GROWTH_DIRECTION_NEGATIVE; }
	virtual int32 CountRegisters() const { return 0; }
	virtual const Register* Registers() const { return NULL; }
	virtual status_t GetDwarfRegisterMaps(RegisterMap** _toDwarf,
		RegisterMap** _fromDwarf) const
		{ return B_UNSUPPORTED; }
	virtual status_t GetCpuFeatures(uint32& flags) { return B_UNSUPPORTED; }
	virtual status_t CreateCpuState(CpuState*& _state)
		{ return B_UNSUPPORTED; }
	virtual status_t CreateCpuState(const void* data, size_t size,
		CpuState*& _state)
		{ return B_UNSUPPORTED; }
	virtual status_t ReadValueFromMemory(target_addr_t address,
		uint32 valueType, BVariant& _value) const
		{ return B_UNSUPPORTED; }
	virtual status_t ReadValueFromMemory(target_addr_t addressSpace,
		target_addr_t address, uint32 valueType, BVariant& _value) const
		{ return B_UNSUPPORTED; }
	virtual status_t DisassembleCode(FunctionDebugInfo* function,
		const void* buffer, size_t bufferSize, DisassembledCode*& _sourceCode)
		{ return B_UNSUPPORTED; }
	virtual status_t GetStatement(FunctionDebugInfo* function,
		target_addr_t address, Statement*& _statement)
		{ return B_UNSUPPORTED; }
	virtual status_t GetInstructionInfo(target_addr_t address,
		InstructionInfo& _info, CpuState* state)
		{ return B_UNSUPPORTED; }
	virtual status_t ResolvePICFunctionAddress(target_addr_t address,
		CpuState* state, target_addr_t& _targetAddress)
		{ return B_UNSUPPORTED; }
	virtual status_t GetWatchpointDebugCapabilities(int32& _maxRegisterCount,
		int32& _maxBytesPerRegister, uint8& _watchpointCapabilityFlags)
		{ return B_UNSUPPORTED; }
	virtual status_t GetReturnAddressLocation(StackFrame* frame,
		target_size_t valueSize, ValueLocation*& _location)
		{ return B_UNSUPPORTED; }
};


class TestImageDebugInfo : public SpecificImageDebugInfo {
public:
	virtual status_t GetFunctions(const BObjectList<SymbolInfo, true>& symbols,
		BObjectList<FunctionDebugInfo>& functions)
	{
		for (size_t i = 0; i < B_COUNT_OF(kFunctions); i++) {
			functions.AddItem(new BasicFunctionDebugInfo(this,
				kFunctions[i].address, kFunctions[i].size, kFunctions[i].name,
				kFunctions[i].name));
		}
		return B_OK;
	}

	// makes the architecture create the frames
	virtual status_t CreateFrame(Image* image, FunctionInstance* function,
		CpuState* cpuState, bool getFullFrameInfo,
		ReturnValueInfoList* returnValueInfos, StackFrame*& _frame,
		CpuState*& _previousCpuState)
		{ return B_UNSUPPORTED; }

	// not needed here
	virtual status_t GetType(GlobalTypeCache* cache, const BString& name,
		const TypeLookupConstraints& constraints, Type*& _type)
		{ return B_UNSUPPORTED; }
	virtual bool HasType(const BString& name,
		const TypeLookupConstraints& constraints) const
		{ return false; }
	virtual AddressSectionType GetAddressSectionType(target_addr_t address)
		{ return ADDRESS_SECTION_TYPE_UNKNOWN; }
	virtual status_t GetStatement(FunctionDebugInfo* function,
		target_addr_t address, Statement*& _statement)
		{ return B_UNSUPPORTED; }
	virtual status_t GetStatementAtSourceLocation(FunctionDebugInfo* function,
		const SourceLocation& sourceLocation, Statement*& _statement)
		{ return B_UNSUPPORTED; }
	virtual status_t GetSourceLanguage(FunctionDebugInfo* function,
		SourceLanguage*& _language)
		{ return B_UNSUPPORTED; }
	virtual ssize_t ReadCode(target_addr_t address, void* buffer, size_t size)
		{ return B_UNSUPPORTED; }
	virtual status_t AddSourceCodeInfo(LocatableFile* file,
		FileSourceCode* sourceCode)
		{ return B_UNSUPPORTED; }
};


// Is only asked for symbols, and has none.
class TestInterface : public DebuggerInterface {
public:
	virtual status_t GetSymbolInfos(team_id team, image_id image,
		BObjectList<SymbolInfo, true>& infos)
		{ return B_OK; }

	// not needed here
	virtual status_t Init() { return B_OK; }
	virtual void Close(bool killTeam) {}
	virtual bool Connected() const { return false; }
	virtual team_id TeamID() const { return 1; }
	virtual Architecture* GetArchitecture() const { return NULL; }
	virtual status_t GetNextDebugEvent(DebugEvent*& _event)
		{ return B_UNSUPPORTED; }
	virtual status_t SetTeamDebuggingFlags(uint32 flags)
		{ return B_UNSUPPORTED; }
	virtual status_t ContinueThread(thread_id thread) { return B_UNSUPPORTED; }
	virtual status_t StopThread(thread_id thread) { return B_UNSUPPORTED; }
	virtual status_t SingleStepThread(thread_id thread)
		{ return B_UNSUPPORTED; }
	virtual status_t InstallBreakpoint(target_addr_t address)
		{ return B_UNSUPPORTED; }
	virtual status_t UninstallBreakpoint(target_addr_t address)
		{ return B_UNSUPPORTED; }
	virtual status_t InstallWatchpoint(target_addr_t address, uint32 type,
		int32 length)
		{ return B_UNSUPPORTED; }
	virtual status_t UninstallWatchpoint(target_addr_t address)
		{ return B_UNSUPPORTED; }
	virtual status_t GetSystemInfo(SystemInfo& info) { return B_UNSUPPORTED; }
	virtual status_t GetTeamInfo(TeamInfo& info) { return B_UNSUPPORTED; }
	virtual status_t GetThreadInfos(BObjectList<ThreadInfo, true>& infos)
		{ return B_UNSUPPORTED; }
	virtual status_t GetImageInfos(BObjectList<ImageInfo, true>& infos)
		{ return B_UNSUPPORTED; }
	virtual status_t GetAreaInfos(BObjectList<AreaInfo, true>& infos)
		{ return B_UNSUPPORTED; }
	virtual status_t GetSemaphoreInfos(BObjectList<SemaphoreInfo, true>& infos)
		{ return B_UNSUPPORTED; }
	virtual status_t GetSymbolInfo(team_id team, image_id image,
		const char* name, int32 symbolType, SymbolInfo& info)
		{ return B_UNSUPPORTED; }
	virtual status_t GetThreadInfo(thread_id thread, ThreadInfo& info)
		{ return B_UNSUPPORTED; }
	virtual status_t GetCpuState(thread_id thread, CpuState*& _state)
		{ return B_UNSUPPORTED; }
	virtual status_t SetCpuState(thread_id thread, const CpuState* state)
		{ return B_UNSUPPORTED; }
	virtual status_t GetCpuFeatures(uint32& flags) { return B_UNSUPPORTED; }
	virtual status_t WriteCoreFile(const char* path) { return B_UNSUPPORTED; }
	virtual status_t GetMemoryProperties(target_addr_t address,
		uint32& protection, uint32& locking)
		{ return B_UNSUPPORTED; }
	virtual ssize_t ReadMemory(target_addr_t address, void* buffer, size_t size)
		{ return B_UNSUPPORTED; }
	virtual ssize_t WriteMemory(target_addr_t address, void* buffer,
		size_t size)
		{ return B_UNSUPPORTED; }
};


class TestProvider : public ImageDebugInfoProvider {
public:
	TestProvider(ImageDebugInfo* info)
		:
		fInfo(info)
	{
	}

	virtual status_t GetImageDebugInfo(Image* image, ImageDebugInfo*& _info)
	{
		_info = fInfo;
		_info->AcquireReference();
		return B_OK;
	}

private:
	ImageDebugInfo*	fInfo;
};


struct Expected {
	const char*		function;
	target_addr_t	address;
};


static bool
test(const char* name, Team& team, Architecture& architecture,
	ImageDebugInfoProvider& provider, const target_addr_t* stack,
	const Expected* expected)
{
	sStack = stack;
	BReference<CpuState> state(new TestCpuState(0), true);
	StackTrace* trace = NULL;
	status_t status = architecture.CreateStackTrace(&team, &provider, state,
		trace, NULL);
	if (status != B_OK) {
		printf("FAIL  %s: %s\n", name, strerror(status));
		return false;
	}

	bool ok = true;
	for (int32 i = 0; stack[i] != 0; i++) {
		StackFrame* frame = trace->FrameAt(i);
		const char* function = "missing";
		target_addr_t address = 0;
		if (frame != NULL) {
			function = frame->Function() != NULL
				? frame->Function()->Name().String() : "none";
			address = frame->InstructionPointer();
		}
		if (strcmp(function, expected[i].function) != 0
			|| address != expected[i].address) {
			printf("FAIL  %s: frame %" B_PRId32 " is %s at %#" B_PRIx64
				", not %s at %#" B_PRIx64 "\n", name, i, function, address,
				expected[i].function, expected[i].address);
			ok = false;
		}
	}
	if (ok)
		printf("ok    %s\n", name);

	delete trace;
	return ok;
}


int
main()
{
	BReference<DebuggerInterface> interface(new TestInterface, true);
	BReference<Architecture> architecture(new TestArchitecture(interface),
		true);
	BReference<TeamDebugInfo> teamInfo(new TeamDebugInfo(interface,
		architecture, NULL), true);

	const ImageInfo imageInfo(1, 1, "test", B_APP_IMAGE, kTextBase, kTextSize,
		0, 0);
	BReference<ImageDebugInfo> info(new ImageDebugInfo(imageInfo), true);
	info->AddSpecificInfo(new TestImageDebugInfo);

	Team team(1, interface, architecture, teamInfo, teamInfo);
	if (team.Init() != B_OK || info->FinishInit(interface) != B_OK
		|| team.AddImage(imageInfo, NULL) != B_OK) {
		printf("could not set up the test\n");
		return 2;
	}
	TestProvider provider(info);

	const target_addr_t first = kFunctions[0].address;
	const target_addr_t second = kFunctions[1].address;
	const target_addr_t secondEnd = second + kFunctions[1].size;
	const target_addr_t last = kFunctions[2].address;
	const target_addr_t lastEnd = last + kFunctions[2].size;
	const target_addr_t signalHandler = kFunctions[3].address;
	int failures = 0;

	{
		const target_addr_t stack[] = { second + 0x10, first + 0x20, 0 };
		const Expected expected[] = {
			{ "second", second + 0x10 }, { "first", first + 0x20 - kCallSize }
		};
		failures += !test("call within a function", team, *architecture,
			provider, stack, expected);
	}
	{
		const target_addr_t stack[] = { last + 0x10, second, 0 };
		const Expected expected[] = {
			{ "last", last + 0x10 }, { "first", second - kCallSize }
		};
		failures += !test("call at the end, a function follows", team,
			*architecture, provider, stack, expected);
	}
	{
		const target_addr_t stack[] = { first + 0x10, secondEnd, second, 0 };
		const Expected expected[] = {
			{ "first", first + 0x10 }, { "second", secondEnd - kCallSize },
			{ "first", second - kCallSize }
		};
		failures += !test("call at the end, nothing follows", team,
			*architecture, provider, stack, expected);
	}
	{
		const target_addr_t stack[] = { first + 0x10, lastEnd, 0 };
		const Expected expected[] = {
			{ "first", first + 0x10 }, { "last", lastEnd - kCallSize }
		};
		failures += !test("call at the end of the image", team, *architecture,
			provider, stack, expected);
	}
	{
		// not a return address: the function starts here
		const target_addr_t stack[] = { second, first + 0x20, 0 };
		const Expected expected[] = {
			{ "second", second }, { "first", first + 0x20 - kCallSize }
		};
		failures += !test("top frame at the start of a function", team,
			*architecture, provider, stack, expected);
	}
	{
		// a return address made up by the system: nothing is before it
		const target_addr_t stack[] = { second + 0x10, last, 0 };
		const Expected expected[] = {
			{ "second", second + 0x10 }, { "last", last }
		};
		failures += !test("return to the start of a function", team,
			*architecture, provider, stack, expected);
	}
	{
		// below a signal handler is the instruction that was interrupted
		const target_addr_t stack[] = { last + 0x10, signalHandler + 0x20,
			second, 0 };
		const Expected expected[] = {
			{ "last", last + 0x10 },
			{ "commpage_signal_handler", signalHandler + 0x20 - kCallSize },
			{ "second", second }
		};
		failures += !test("interrupted at the start of a function", team,
			*architecture, provider, stack, expected);
	}

	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
