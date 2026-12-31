/*
 * Copyright 2002-2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Looper.h>
#include <Messenger.h>
#include <OS.h>

#include <new>

#include <LooperList.h>

#include "common.h"

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


// A looper whose memory is unmapped when it is deleted, so that any use of
// it after that crashes at once instead of reading freed heap memory.
class UnmappedOnDeleteLooper : public BLooper {
public:
	UnmappedOnDeleteLooper()
		:
		BLooper("unmapped on delete", B_REAL_TIME_DISPLAY_PRIORITY)
	{
	}

	static void* operator new(size_t size)
	{
		void* address;
		size = (size + B_PAGE_SIZE - 1) / B_PAGE_SIZE * B_PAGE_SIZE;
		if (create_area("looper", &address, B_ANY_ADDRESS, size, B_NO_LOCK,
				B_READ_AREA | B_WRITE_AREA) < 0) {
			throw std::bad_alloc();
		}
		return address;
	}

	static void operator delete(void* address)
	{
		delete_area(area_for(address));
	}
};


static bool sDestructorCalled;


class DestructorLooper : public BLooper {
public:
	virtual ~DestructorLooper()
	{
		// Take a while, so that a reply sent too early is seen
		snooze(100000);
		sDestructorCalled = true;
	}
};


class LooperTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(LooperTest);
	CPPUNIT_TEST(ValidTid_LooperForThread_ReturnsLooper);
	CPPUNIT_TEST(InvalidTid_LooperForThread_ReturnsNull);
	CPPUNIT_TEST(CalledTwice_Run_Debugger);
	CPPUNIT_TEST(CheckThreadId_Run_Matches);
	CPPUNIT_TEST(DeleteRunning_Run_Debugger);
	CPPUNIT_TEST(Unlocked_Quit_Error);
	CPPUNIT_TEST(ViaMessage_Quit_Succeeds);
	CPPUNIT_TEST(QuitRequestedQueued_QuitFromOtherThread_Succeeds);
	CPPUNIT_TEST(ViaMessage_Quit_RepliesWhenDeleted);
	CPPUNIT_TEST(Looper_Sizeof_MatchR5);
	CPPUNIT_TEST(EmptyLooper_Perform_ReturnsNameNotFound);
	CPPUNIT_TEST(OutOfRange_LooperAt_ReturnsNull);
	CPPUNIT_TEST_SUITE_END();

public:
	void ValidTid_LooperForThread_ReturnsLooper()
	{
		BLooper* Looper = new BLooper;
		thread_id tid = Looper->Run();
		CPPUNIT_ASSERT(Looper == BLooper::LooperForThread(tid));
		Looper->Lock();
		Looper->Quit();
	}

	void InvalidTid_LooperForThread_ReturnsNull()
	{
		CPPUNIT_ASSERT(BLooper::LooperForThread(find_thread(NULL)) == NULL);
	}

	/**
		Run()
		@case		Attempt to call Run() twice
		@results	debugger message "can't call BLooper::Run twice!"
	 */
	void CalledTwice_Run_Debugger()
	{
		DEBUGGER_ESCAPE;

		BLooper Looper;
		Looper.Run();
		Looper.Run();
		Looper.Quit();
	}

	/**
		Run()
		@case		Check thread_id of Looper
		@results	Run() and Thread() return the same thread_id
	 */
	void CheckThreadId_Run_Matches()
	{
		BLooper* Looper = new BLooper;
		thread_id tid = Looper->Run();
		CPPUNIT_ASSERT(tid == Looper->Thread());
		Looper->Lock();
		Looper->Quit();
	}

	/**
		Run()
		@case		Delete looper after calling Run()
		@results	Debugger message "You can't call delete on a BLooper object
					once it is running."
	 */
	void DeleteRunning_Run_Debugger()
	{
		DEBUGGER_ESCAPE;

		BLooper* Looper = new BLooper;
		Looper->Run();
		delete Looper;
	}

	/**
		Quit()
		@case	Looper is unlocked
		@result	Prints message "ERROR - you must Lock a looper before calling
				Quit(), team=%ld, looper=%s\n"
	 */
	void Unlocked_Quit_Error()
	{
		BLooper* looper = new BLooper;
		looper->Unlock();
		looper->Quit();
	}

	void ViaMessage_Quit_Succeeds()
	{
		BLooper* looper = new BLooper;
		looper->Run();

		BMessage reply;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BMessenger(looper).SendMessage(B_QUIT_REQUESTED, &reply));
		CPPUNIT_ASSERT_EQUAL((uint32)B_REPLY, reply.what);
		bool result = false;
		CPPUNIT_ASSERT_EQUAL(B_OK, reply.FindBool("result", &result));
		CPPUNIT_ASSERT(result);
	}

	/**
		Quit()
		@case		Looper quits on a synchronous B_QUIT_REQUESTED
		@results	The reply comes once the looper has been deleted
	 */
	void ViaMessage_Quit_RepliesWhenDeleted()
	{
		sDestructorCalled = false;
		BLooper* looper = new DestructorLooper;
		looper->Run();

		BMessage reply;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			BMessenger(looper).SendMessage(B_QUIT_REQUESTED, &reply));
		CPPUNIT_ASSERT_EQUAL((uint32)B_REPLY, reply.what);
		CPPUNIT_ASSERT(sDestructorCalled);
	}

	/**
		Quit()
		@case		Called from another thread while a B_QUIT_REQUESTED is
					waiting in the queue, so that the looper may quit and
					delete itself as soon as Quit() unlocks it
		@results	Quit() doesn't touch the deleted looper; the looper's
					memory is unmapped when it is deleted, so it would crash
	 */
	void QuitRequestedQueued_QuitFromOtherThread_Succeeds()
	{
		for (int i = 0; i < 200; i++) {
			BLooper* looper = new UnmappedOnDeleteLooper;
			looper->Run();
			looper->Lock();
			looper->PostMessage(B_QUIT_REQUESTED);
			looper->Quit();
		}
	}

	void Looper_Sizeof_MatchR5()
	{
#ifdef B_HAIKU_32_BIT
		const size_t R5BLooperSize = 172;
		CPPUNIT_ASSERT(sizeof (BLooper) == R5BLooperSize);
#else
		CPPUNIT_ASSERT(true);
#endif
	}

	void EmptyLooper_Perform_ReturnsNameNotFound()
	{
		BLooper Looper;
		CPPUNIT_ASSERT_EQUAL(B_NAME_NOT_FOUND, Looper.Perform(1, NULL));
	}

	/**
		LooperAt()
		@case		Index below zero or past the end, as a scripting message
					("get Looper" with a reverse index) can give it
		@results	Returns NULL instead of reading outside the list
	 */
	void OutOfRange_LooperAt_ReturnsNull()
	{
		using BPrivate::gLooperList;

		BLooper* looper = new BLooper;
		looper->Run();

		int32 count = gLooperList.CountLoopers();
		CPPUNIT_ASSERT(count > 0);
		CPPUNIT_ASSERT(gLooperList.LooperAt(count) == NULL);
		CPPUNIT_ASSERT(gLooperList.LooperAt(-1) == NULL);
		CPPUNIT_ASSERT(gLooperList.LooperAt(INT32_MIN) == NULL);

		looper->Lock();
		looper->Quit();
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(LooperTest, getTestSuiteName());
