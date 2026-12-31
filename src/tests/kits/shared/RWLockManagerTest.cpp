/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


#include <OS.h>
#include <RWLockManager.h>
#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class RWLockManagerTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(RWLockManagerTest);
	CPPUNIT_TEST(TestWriterExcludesOthers);
	CPPUNIT_TEST(TestReadersShare);
	CPPUNIT_TEST(TestWriterIsRecursive);
	CPPUNIT_TEST(TestManyThreads);
	CPPUNIT_TEST_SUITE_END();

public:
	void TestWriterExcludesOthers()
	{
		CPPUNIT_ASSERT(fManager.WriteLock(&fLockable));
		CPPUNIT_ASSERT_EQUAL((int32)0, _RunThread(&_TryThread, this));
		fManager.WriteUnlock(&fLockable);
		CPPUNIT_ASSERT_EQUAL((int32)(READ | READ_TIMEOUT | WRITE
			| WRITE_TIMEOUT), _RunThread(&_TryThread, this));
	}

	void TestReadersShare()
	{
		CPPUNIT_ASSERT(fManager.ReadLock(&fLockable));
		CPPUNIT_ASSERT_EQUAL((int32)(READ | READ_TIMEOUT),
			_RunThread(&_TryThread, this));
		fManager.ReadUnlock(&fLockable);
	}

	void TestWriterIsRecursive()
	{
		CPPUNIT_ASSERT(fManager.WriteLock(&fLockable));
		CPPUNIT_ASSERT(fManager.TryWriteLock(&fLockable));
		fManager.WriteUnlock(&fLockable);
		CPPUNIT_ASSERT_EQUAL((int32)0, _RunThread(&_TryThread, this));
		fManager.WriteUnlock(&fLockable);
		CPPUNIT_ASSERT(fManager.TryReadLock(&fLockable));
		fManager.ReadUnlock(&fLockable);
	}

	void TestManyThreads()
	{
		fReaders = fWriters = fErrors = 0;
		thread_id threads[6];
		for (int32 i = 0; i < 6; i++) {
			threads[i] = spawn_thread(&_StressThread, "rw lock stress",
				B_NORMAL_PRIORITY, this);
			CPPUNIT_ASSERT(threads[i] >= 0);
			resume_thread(threads[i]);
		}
		for (int32 i = 0; i < 6; i++) {
			status_t result;
			wait_for_thread(threads[i], &result);
		}
		CPPUNIT_ASSERT_EQUAL((int32)0, fErrors);
	}

private:
	enum {
		READ			= 0x1,
		READ_TIMEOUT	= 0x2,
		WRITE			= 0x4,
		WRITE_TIMEOUT	= 0x8
	};

	static int32 _RunThread(thread_func function, void* data)
	{
		thread_id thread = spawn_thread(function, "rw lock try",
			B_NORMAL_PRIORITY, data);
		resume_thread(thread);
		status_t result = B_ERROR;
		wait_for_thread(thread, &result);
		return result;
	}

	// returns which ways to get the lock were successful
	static status_t _TryThread(void* data)
	{
		RWLockManagerTest* test = (RWLockManagerTest*)data;
		RWLockManager& manager = test->fManager;
		RWLockable* lockable = &test->fLockable;

		int32 result = 0;
		if (manager.TryReadLock(lockable)) {
			result |= READ;
			manager.ReadUnlock(lockable);
		}
		if (manager.ReadLockWithTimeout(lockable, 10000) == B_OK) {
			result |= READ_TIMEOUT;
			manager.ReadUnlock(lockable);
		}
		if (manager.TryWriteLock(lockable)) {
			result |= WRITE;
			manager.WriteUnlock(lockable);
		}
		if (manager.WriteLockWithTimeout(lockable, 10000) == B_OK) {
			result |= WRITE_TIMEOUT;
			manager.WriteUnlock(lockable);
		}
		return result;
	}

	static status_t _StressThread(void* data)
	{
		RWLockManagerTest* test = (RWLockManagerTest*)data;
		for (int32 i = 0; i < 2000; i++) {
			bool write = (i + find_thread(NULL)) % 4 == 0;
			if (!test->fManager.GenericLock(write, &test->fLockable)) {
				atomic_add(&test->fErrors, 1);
				continue;
			}

			int32* counter = write ? &test->fWriters : &test->fReaders;
			atomic_add(counter, 1);
			if (i % 16 == 0)
				snooze(50);
			if (atomic_get(&test->fWriters) != (write ? 1 : 0)
				|| (write && atomic_get(&test->fReaders) != 0)) {
				atomic_add(&test->fErrors, 1);
			}
			atomic_add(counter, -1);

			test->fManager.GenericUnlock(write, &test->fLockable);
		}
		return B_OK;
	}

private:
	RWLockManager	fManager;
	RWLockable		fLockable;
	int32			fReaders;
	int32			fWriters;
	int32			fErrors;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(RWLockManagerTest, getTestSuiteName());
