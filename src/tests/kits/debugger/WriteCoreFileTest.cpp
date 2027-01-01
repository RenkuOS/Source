/*
 * Copyright 2026, RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Lets a core file be written, once with success and once without. Whoever
	asked must be told why it failed, and the job must give back its reference
	to the debugger interface.

	Run without arguments. Exit status 0, if all tests passed.
*/


#include <stdio.h>
#include <string.h>

#include <Entry.h>

#include "DebuggerInterface.h"
#include "Jobs.h"
#include "Team.h"
#include "TeamDebugInfo.h"
#include "Worker.h"


static bool sDeleted;


class TestInterface : public DebuggerInterface {
public:
	TestInterface(status_t result)
		:
		fResult(result)
	{
	}

	virtual ~TestInterface() { sDeleted = true; }

	virtual status_t WriteCoreFile(const char* path) { return fResult; }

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
	virtual status_t GetSymbolInfos(team_id team, image_id image,
		BObjectList<SymbolInfo, true>& infos)
		{ return B_UNSUPPORTED; }
	virtual status_t GetMemoryProperties(target_addr_t address,
		uint32& protection, uint32& locking)
		{ return B_UNSUPPORTED; }
	virtual ssize_t ReadMemory(target_addr_t address, void* buffer, size_t size)
		{ return B_UNSUPPORTED; }
	virtual ssize_t WriteMemory(target_addr_t address, void* buffer,
		size_t size)
		{ return B_UNSUPPORTED; }

private:
	status_t	fResult;
};


class TestListener : public JobListener {
public:
	TestListener()
		:
		fDone(create_sem(0, "job done")),
		fFailed(false),
		fResult(B_OK)
	{
	}

	virtual ~TestListener() { delete_sem(fDone); }

	virtual void JobDone(Job* job) { release_sem(fDone); }

	virtual void JobFailed(Job* job)
	{
		fFailed = true;
		fResult = static_cast<WriteCoreFileJob*>(job)->Result();
		release_sem(fDone);
	}

	bool Wait()
	{
		return acquire_sem_etc(fDone, 1, B_RELATIVE_TIMEOUT, 5000000) == B_OK;
	}

	bool Failed() const { return fFailed; }
	status_t Result() const { return fResult; }

private:
	sem_id		fDone;
	bool		fFailed;
	status_t	fResult;
};


static bool
test(const char* name, status_t result)
{
	sDeleted = false;
	TestInterface* interface = new TestInterface(result);
	bool passed = true;
	{
		BReference<TeamDebugInfo> info(
			new TeamDebugInfo(interface, NULL, NULL), true);
		Team team(1, interface, NULL, info, NULL);
		TestListener listener;
		Worker worker;
		entry_ref ref;
		if (worker.Init() != B_OK
			|| get_ref_for_path("/boot/home/test.core", &ref) != B_OK
			|| worker.ScheduleJob(new WriteCoreFileJob(&team, interface, ref),
				&listener) != B_OK
			|| !listener.Wait()) {
			printf("%s: FAILED, the job didn't run\n", name);
			return false;
		}
		worker.ShutDown();
			// the job is gone afterwards

		if (listener.Failed() != (result != B_OK)
			|| listener.Result() != result) {
			printf("%s: FAILED, got \"%s\" instead of \"%s\"\n", name,
				strerror(listener.Result()), strerror(result));
			passed = false;
		}
	}

	interface->ReleaseReference();
	if (!sDeleted) {
		printf("%s: FAILED, the debugger interface is still referenced\n",
			name);
		passed = false;
	}

	if (passed)
		printf("%s: ok\n", name);
	return passed;
}


int
main()
{
	bool passed = test("written", B_OK);
	passed &= test("device full", B_DEVICE_FULL);
	return passed ? 0 : 1;
}
