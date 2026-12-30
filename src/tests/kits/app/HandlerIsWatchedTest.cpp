/*
 * Copyright 2002-2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Handler.h>
#include <Messenger.h>
#include <OS.h>

#include <MessengerPrivate.h>
#include <TokenSpace.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


class HandlerIsWatchedTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(HandlerIsWatchedTest);
	CPPUNIT_TEST(NoWatchers_IsWatched_ReturnsFalse);
	CPPUNIT_TEST(AddThenRemove_IsWatched_ReturnsFalse);
	CPPUNIT_TEST(AddNotifyRemove_IsWatched_ReturnsFalse);
	CPPUNIT_TEST(RemoveNonexistent_IsWatched_ReturnsFalse);
	CPPUNIT_TEST(SendNoticeWithoutWatchers_IsWatched_ReturnsFalse);
	CPPUNIT_TEST(FullPortWatcher_SendNotices_DoesNotBlock);
	CPPUNIT_TEST(DeletedPortWatcher_SendNotices_DropsWatcher);
	CPPUNIT_TEST_SUITE_END();

	BHandler fHandler;

public:
	/**
		IsWatched()
		@case		No added watchers
		@results	Returns false
	*/
	void NoWatchers_IsWatched_ReturnsFalse()
	{
		CPPUNIT_ASSERT(!fHandler.IsWatched());
	}

	/**
		IsWatched()
		@case		Add then remove watcher
		@results	Returns true after add, returns false after remove
		@note		Original implementation fails this test.  Either the removal
					doesn't happen (unlikely) or some list-within-a-list doesn't
					get removed when there's nothing in it anymore.
	*/
	void AddThenRemove_IsWatched_ReturnsFalse()
	{
		BHandler Watcher;
		fHandler.StartWatching(&Watcher, '1234');
		CPPUNIT_ASSERT(fHandler.IsWatched() == true);

		fHandler.StopWatching(&Watcher, '1234');
	#ifndef TEST_R5
		CPPUNIT_ASSERT(fHandler.IsWatched() == false);
	#endif
	}

	/**
		IsWatched()
		@case		Add watcher, send notice, then remove watcher
		@results	Returns true after add, returns false after remove
	*/
	void AddNotifyRemove_IsWatched_ReturnsFalse()
	{
		BHandler Watcher;
		fHandler.StartWatching(&Watcher, '1234');
		CPPUNIT_ASSERT(fHandler.IsWatched() == true);

		fHandler.SendNotices('1234');

		fHandler.StopWatching(&Watcher, '1234');
		CPPUNIT_ASSERT(fHandler.IsWatched() == false);
	}

	/**
		IsWatched()
		@case		Remove inexistent watcher
		@results	Returns false
	*/
	void RemoveNonexistent_IsWatched_ReturnsFalse()
	{
		BHandler Watcher;

		fHandler.StopWatching(&Watcher, '1234');
		CPPUNIT_ASSERT(fHandler.IsWatched() == false);
	}

	/**
		IsWatched()
		@case		Send notices without watchers
		@results	Returns false
	*/
	void SendNoticeWithoutWatchers_IsWatched_ReturnsFalse()
	{
		BHandler Watcher;

		// Create handler's internal list
		fHandler.StartWatching(&Watcher, '1234');
		fHandler.StopWatching(&Watcher, '1234');

		fHandler.SendNotices('1234');
		CPPUNIT_ASSERT(fHandler.IsWatched() == false);
	}

	/**
		SendNotices()
		@case		Watcher is a messenger to a port that is full, as one
					from a team that doesn't read its port
		@results	SendNotices() returns at once and drops the watcher
	*/
	void FullPortWatcher_SendNotices_DoesNotBlock()
	{
		port_id port = create_port(1, "full watcher port");
		CPPUNIT_ASSERT(port >= 0);
		CPPUNIT_ASSERT(write_port(port, 0, NULL, 0) == B_OK);

		_AddWatcher(_MessengerForPort(port));
		CPPUNIT_ASSERT(fHandler.IsWatched() == true);

		thread_id thread = spawn_thread(&_SendNoticesThread, "send notices",
			B_NORMAL_PRIORITY, &fHandler);
		CPPUNIT_ASSERT(thread >= 0);
		resume_thread(thread);

		// Give it two seconds, then unblock it by deleting the port
		bool returned = _WaitForThread(thread, 2000000);
		delete_port(port);
		status_t status;
		wait_for_thread(thread, &status);

		CPPUNIT_ASSERT(returned);
		CPPUNIT_ASSERT(fHandler.IsWatched() == false);
	}

	/**
		SendNotices()
		@case		Watcher is a messenger to a port that was deleted
		@results	The watcher is dropped
	*/
	void DeletedPortWatcher_SendNotices_DropsWatcher()
	{
		port_id port = create_port(1, "gone watcher port");
		CPPUNIT_ASSERT(port >= 0);

		_AddWatcher(_MessengerForPort(port));
		CPPUNIT_ASSERT(fHandler.IsWatched() == true);

		delete_port(port);
		fHandler.SendNotices('1234');
		CPPUNIT_ASSERT(fHandler.IsWatched() == false);
	}

private:
	void _AddWatcher(const BMessenger& watcher)
	{
		// What BHandler::StartWatching(BMessenger, uint32) sends to the
		// watched handler; any team can send it with any messenger.
		BMessage message('_OBS');
		message.AddMessenger("be:observe_target", watcher);
		message.AddInt32(B_OBSERVE_WHAT_CHANGE, '1234');
		fHandler.MessageReceived(&message);
	}

	static BMessenger _MessengerForPort(port_id port)
	{
		// No handler token: the notice goes through the port, as it does
		// to a watcher in another team
		port_info info;
		get_port_info(port, &info);
		BMessenger messenger;
		BMessenger::Private(messenger).SetTo(info.team, port, B_NULL_TOKEN);
		return messenger;
	}

	static status_t _SendNoticesThread(void* data)
	{
		static_cast<BHandler*>(data)->SendNotices('1234');
		return B_OK;
	}

	static bool _WaitForThread(thread_id thread, bigtime_t timeout)
	{
		bigtime_t end = system_time() + timeout;
		while (system_time() < end) {
			thread_info info;
			if (get_thread_info(thread, &info) != B_OK)
				return true;
			snooze(10000);
		}
		return false;
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(HandlerIsWatchedTest, getTestSuiteName());
