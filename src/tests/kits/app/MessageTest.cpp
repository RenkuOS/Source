/*
 * Copyright 2002-2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Looper.h>
#include <MessageQueue.h>
#include <Message.h>
#include <Messenger.h>
#include <Node.h>

#include <MessagePrivate.h>
#include <TokenSpace.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


/**
	~BMessage
	@case			no reply to sent message
	@results		B_NO_REPLY reply is received
 */
class Looper1 : public BLooper
{
	public:
		Looper1(const char* name)
			:
			BLooper(name),
			fRepliesSent(0),
			fRepliesFailed(0)
		{
		}
		
		void MessageReceived(BMessage* msg)
		{
			switch (msg->what)
			{
				case '1234':
					break;
				case '2345':
					msg->SendReply('3456');
					break;
				case '4567':
				{
					BMessage reply('5678');
					BMessage replyToReply;
					msg->SendReply(&reply, &replyToReply);
					break;
				}
				case 'echo':
				{
					BMessage reply('ecko');
					reply.AddInt32("index", msg->GetInt32("index", -1));
					ssize_t size = msg->GetInt32("size", 0);
					if (size > 0) {
						char* data = new char[size];
						reply.AddData("data", B_RAW_TYPE, data, size);
						delete[] data;
					}
					if (msg->SendReply(&reply) == B_OK)
						fRepliesSent++;
					else
						fRepliesFailed++;
					break;
				}
				default:
					BLooper::MessageReceived(msg);
			}
		}

		int32 fRepliesSent;
		int32 fRepliesFailed;
};


// Collects 'ecko' replies; stops reading its port while 'blok' is handled.
class SinkLooper : public BLooper
{
	public:
		SinkLooper()
			:
			BLooper("sink", B_NORMAL_PRIORITY, 1),
			fCount(0)
		{
			fBlocked = create_sem(0, "blocked");
			fUnblock = create_sem(0, "unblock");
			fDone = create_sem(0, "done");
		}

		~SinkLooper()
		{
			delete_sem(fBlocked);
			delete_sem(fUnblock);
			delete_sem(fDone);
		}

		void MessageReceived(BMessage* msg)
		{
			switch (msg->what) {
				case 'blok':
					release_sem(fBlocked);
					acquire_sem(fUnblock);
					break;
				case 'ecko':
					if (fCount < kCount)
						fIndices[fCount] = msg->GetInt32("index", -1);
					if (++fCount == kCount)
						release_sem(fDone);
					break;
				default:
					BLooper::MessageReceived(msg);
			}
		}

		static const int32 kCount = 5;
		sem_id fBlocked;
		sem_id fUnblock;
		sem_id fDone;
		int32 fCount;
		int32 fIndices[kCount];
};


class MessageTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(MessageTest);
	CPPUNIT_TEST(Constructor_Default_WhatIsZero);
	CPPUNIT_TEST(NodeRef_AddAndReplace_StoreOnlyTheRef);
	CPPUNIT_TEST(Constructor_WithWhat_WhatIsCorrect);
	CPPUNIT_TEST(Constructor_Copy_Matches);
	CPPUNIT_TEST(Unflatten_ByArea_SenderCannotChangeIt);
	CPPUNIT_TEST(Destructor_WithReply_ReceivedReply);
	CPPUNIT_TEST(Destructor_NoReply_ReceivedNoReply);
	CPPUNIT_TEST(Destructor_ReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(Destructor_KMessageReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(SendReply_KMessageReplyFails_PortNotGivenToKernel);
	CPPUNIT_TEST(EasyFind_OnEmpty_ReturnsDefaults);
	CPPUNIT_TEST(Assignment_Typical_WhatMatches);
	CPPUNIT_TEST(SendReply_ReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(SendReply_ReplyToReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(SendReply_AsyncReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(SendReply_ReplyPortBusy_RepliesArriveInOrder);
	CPPUNIT_TEST(SendReply_ReplyPortNeverRead_QueueIsCapped);
	CPPUNIT_TEST(SendReply_WhileQueueLockedByReplier_DoesNotDeadlock);
	CPPUNIT_TEST(HasSameData_Deep_ComparesNestedFields);
	CPPUNIT_TEST_SUITE_END();

	void _CheckNullConstruction(BMessage& msg)
	{
		CPPUNIT_ASSERT(msg.CountNames(B_ANY_TYPE) == 0);
		CPPUNIT_ASSERT(msg.IsEmpty());
		CPPUNIT_ASSERT(!msg.IsSystem());
		CPPUNIT_ASSERT(!msg.IsReply());
		CPPUNIT_ASSERT(!msg.WasDelivered());
		CPPUNIT_ASSERT(!msg.IsSourceWaiting());
		CPPUNIT_ASSERT(!msg.IsSourceRemote());
	}

public:
	void Constructor_Default_WhatIsZero()
	{
		BMessage msg;
		CPPUNIT_ASSERT(msg.what == 0);
		_CheckNullConstruction(msg);
	}

	/**
		AddNodeRef(), ReplaceNodeRef()
		@case			a node_ref is added, then replaced
		@results		the field holds the device and the node, nothing more
	 */
	void NodeRef_AddAndReplace_StoreOnlyTheRef()
	{
		const ssize_t flatSize = sizeof(dev_t) + sizeof(ino_t);
		BMessage message;
		node_ref ref(3, 4);
		CPPUNIT_ASSERT_EQUAL(B_OK, message.AddNodeRef("ref", &ref));
		const void* data;
		ssize_t size;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			message.FindData("ref", B_NODE_REF_TYPE, &data, &size));
		CPPUNIT_ASSERT_EQUAL(flatSize, size);

		node_ref replacement(5, 6);
		CPPUNIT_ASSERT_EQUAL(B_OK, message.ReplaceNodeRef("ref", &replacement));
		CPPUNIT_ASSERT_EQUAL(B_OK,
			message.FindData("ref", B_NODE_REF_TYPE, &data, &size));
		CPPUNIT_ASSERT_EQUAL(flatSize, size);

		node_ref found;
		CPPUNIT_ASSERT_EQUAL(B_OK, message.FindNodeRef("ref", &found));
		CPPUNIT_ASSERT(found == replacement);
	}

	/**
		BMessage(uint32 what)
		@case			what initialization constructor
		@params	what	a uint32 message ID code
		@results		BMessage::what == what param
	 */
	void Constructor_WithWhat_WhatIsCorrect()
	{
		BMessage msg(1234);
		CPPUNIT_ASSERT(msg.what == 1234);
		BMessage::Private access(msg);
		CPPUNIT_ASSERT(access.GetMessageHeader() != NULL);
		CPPUNIT_ASSERT(access.GetMessageHeader()->what == msg.what);
		_CheckNullConstruction(msg);
	}

	/**
		BMessage(const BMessage& msg)
		@case			copy of default constructed
		@params	msg		a default constructed BMessage instance
		@results		what == msg.what and ConfirmNullConstruction is good
	 */
	void Constructor_Copy_Matches()
	{
		BMessage msg1(1234);
		CPPUNIT_ASSERT(msg1.what == 1234);
		_CheckNullConstruction(msg1);

		BMessage msg2(msg1);
		CPPUNIT_ASSERT(msg2.what == msg1.what);
		_CheckNullConstruction(msg2);
	}

	/**
		Unflatten(BDataIO*) of a message passed in an area
		@case			the sender keeps a writable clone of the area and
						writes to it after the message was received
		@results		the received message doesn't change, and the
						received area is deleted
	 */
	void Unflatten_ByArea_SenderCannotChangeIt()
	{
		BMessage source('area');
		CPPUNIT_ASSERT_EQUAL(B_OK, source.AddString("name", "original"));
		ssize_t flatSize = source.FlattenedSize();
		char* flat = (char*)malloc(flatSize);
		CPPUNIT_ASSERT(flat != NULL);
		CPPUNIT_ASSERT_EQUAL(B_OK, source.Flatten(flat, flatSize));

		// Do what BMessage::_SendMessage() does for a large message, and
		// what a hostile sender would add: keep a clone of the area.
		BMessage::message_header header;
		memcpy(&header, flat, sizeof(header));
		size_t bodySize = flatSize - sizeof(header);
		size_t areaSize = (bodySize + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);
		void* address = NULL;
		area_id area = create_area("BMessage data", &address, B_ANY_ADDRESS,
			areaSize, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		CPPUNIT_ASSERT(area >= 0);
		memcpy(address, flat + sizeof(header), bodySize);
		free(flat);

		void* cloneAddress = NULL;
		area_id clone = clone_area("BMessage data clone", &cloneAddress,
			B_ANY_ADDRESS, B_READ_AREA | B_WRITE_AREA, area);
		CPPUNIT_ASSERT(clone >= 0);

		header.flags |= MESSAGE_FLAG_PASS_BY_AREA;
		header.message_area = area;

		BMessage message;
		CPPUNIT_ASSERT_EQUAL(B_OK, message.Unflatten((const char*)&header));
		CPPUNIT_ASSERT_EQUAL(std::string("original"),
			std::string(message.GetString("name", "")));
		area_info info;
		CPPUNIT_ASSERT(get_area_info(area, &info) != B_OK);

		char* string = (char*)memmem(cloneAddress, bodySize, "original", 8);
		CPPUNIT_ASSERT(string != NULL);
		memcpy(string, "changed", 8);
		CPPUNIT_ASSERT_EQUAL(std::string("original"),
			std::string(message.GetString("name", "")));

		delete_area(clone);
	}

	void Destructor_WithReply_ReceivedReply()
	{
		BLooper* looper1 = new Looper1("looper1");
		looper1->Run();

		BMessenger msgr(NULL, looper1);
		BMessage reply;
		CPPUNIT_ASSERT_EQUAL(B_OK, msgr.SendMessage('2345', &reply));
		CPPUNIT_ASSERT(reply.what == '3456');

		looper1->Lock();
		looper1->Quit();
	}

	void Destructor_NoReply_ReceivedNoReply()
	{
		BLooper* looper1 = new Looper1("looper1");

		looper1->Run();

		BMessenger msgr(NULL, looper1);
		BMessage reply;
		CPPUNIT_ASSERT_EQUAL(B_OK, msgr.SendMessage('1234', &reply));
		CPPUNIT_ASSERT(reply.what == B_NO_REPLY);

		looper1->Lock();
		looper1->Quit();
	}

	static status_t _DeleteMessage(void* message)
	{
		delete (BMessage*)message;
		return B_OK;
	}

	/**
		~BMessage
		@case			the sender waits for a reply, but its reply port is
						full and nobody reads it
		@results		deleting the message doesn't wait for the port
	 */
	void Destructor_ReplyPortFull_DoesNotBlock()
	{
		_CheckReplyPortFull(0);
	}

	void Destructor_KMessageReplyPortFull_DoesNotBlock()
	{
		// the reply goes out as a KMessage, which has its own send path
		_CheckReplyPortFull(MESSAGE_FLAG_REPLY_AS_KMESSAGE);
	}

	void _CheckReplyPortFull(uint32 extraFlags)
	{
		port_id port = create_port(1, "full reply port");
		CPPUNIT_ASSERT(port >= 0);
		CPPUNIT_ASSERT_EQUAL(B_OK, write_port(port, 0, NULL, 0));

		// what any team can send: a message that asks for a reply on a
		// port it picked
		BMessage source('test');
		BMessage::message_header header;
		CPPUNIT_ASSERT_EQUAL((ssize_t)sizeof(header), source.FlattenedSize());
		CPPUNIT_ASSERT_EQUAL(B_OK, source.Flatten((char*)&header,
			sizeof(header)));
		header.flags |= MESSAGE_FLAG_REPLY_REQUIRED
			| MESSAGE_FLAG_WAS_DELIVERED | extraFlags;
		header.reply_port = port;
		thread_info threadInfo;
		get_thread_info(find_thread(NULL), &threadInfo);
		header.reply_team = threadInfo.team;
		header.reply_target = B_NULL_TOKEN;

		BMessage* message = new BMessage;
		CPPUNIT_ASSERT_EQUAL(B_OK, message->Unflatten((const char*)&header));
		CPPUNIT_ASSERT(message->IsSourceWaiting());

		thread_id thread = spawn_thread(_DeleteMessage, "delete message",
			B_NORMAL_PRIORITY, message);
		CPPUNIT_ASSERT(thread >= 0);
		resume_thread(thread);
		status_t result;
		status_t status = wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT,
			2000000, &result);
		if (status == B_TIMED_OUT) {
			// let it go
			delete_port(port);
			wait_for_thread(thread, &result);
		} else
			delete_port(port);
		CPPUNIT_ASSERT_EQUAL(B_OK, status);
	}

	/**
		SendReply()
		@case			a message that came as a KMessage, whose reply team
						is B_SYSTEM_TEAM, can't be answered: the reply port
						is full
		@results		the reply port isn't given to the kernel team
	 */
	void SendReply_KMessageReplyFails_PortNotGivenToKernel()
	{
		port_id port = create_port(1, "full reply port");
		CPPUNIT_ASSERT(port >= 0);
		CPPUNIT_ASSERT_EQUAL(B_OK, write_port(port, 0, NULL, 0));

		BMessage source('test');
		BMessage::message_header header;
		CPPUNIT_ASSERT_EQUAL(B_OK, source.Flatten((char*)&header,
			sizeof(header)));
		header.flags |= MESSAGE_FLAG_REPLY_REQUIRED
			| MESSAGE_FLAG_WAS_DELIVERED | MESSAGE_FLAG_REPLY_AS_KMESSAGE;
		header.reply_port = port;
		header.reply_team = B_SYSTEM_TEAM;
		header.reply_target = B_NULL_TOKEN;

		BMessage message;
		CPPUNIT_ASSERT_EQUAL(B_OK, message.Unflatten((const char*)&header));
		BMessage reply(B_NO_REPLY);
		status_t status = message.SendReply(&reply, BMessenger(), 0);

		port_info info;
		CPPUNIT_ASSERT_EQUAL(B_OK, get_port_info(port, &info));
		delete_port(port);
		CPPUNIT_ASSERT_EQUAL(B_WOULD_BLOCK, status);
		thread_info threadInfo;
		get_thread_info(find_thread(NULL), &threadInfo);
		CPPUNIT_ASSERT_EQUAL(threadInfo.team, info.team);
	}

	void EasyFind_OnEmpty_ReturnsDefaults()
	{
		BRect r(0, 0, -1, -1);
		BPoint p(0, 0);
		BMessage msg;
		CPPUNIT_ASSERT(msg.FindRect("data") == r);
		CPPUNIT_ASSERT(msg.FindPoint("data") == p);
		CPPUNIT_ASSERT(msg.FindString("data") == NULL);
		CPPUNIT_ASSERT(msg.FindInt8("data") == 0);
		CPPUNIT_ASSERT(msg.FindInt16("data") == 0);
		CPPUNIT_ASSERT(msg.FindInt32("data") == 0);
		CPPUNIT_ASSERT(msg.FindInt64("data") == 0);
		CPPUNIT_ASSERT(msg.FindBool("data") == false);
		CPPUNIT_ASSERT(msg.FindFloat("data") == 0);
		CPPUNIT_ASSERT(msg.FindDouble("data") == 0);
	}

	void Assignment_Typical_WhatMatches()
	{
		BMessage msg1(1234);
		BMessage msg2;
		msg2 = msg1;
		CPPUNIT_ASSERT(msg2.what == msg1.what);
	}

	/**
		SendReply()
		@case			a message asks for a reply on a port that is full
						and nobody reads, as any team can send one
		@results		the looper replying doesn't wait for the port and
						still answers the next synchronous message
	 */
	void SendReply_ReplyPortFull_DoesNotBlock()
	{
		_CheckReplyToFullPort('2345', true);
	}

	void SendReply_ReplyToReplyPortFull_DoesNotBlock()
	{
		// the reply is itself sent synchronously
		_CheckReplyToFullPort('4567', true);
	}

	/**
		SendReply()
		@case			an asynchronous message names a full port nobody
						reads as its reply target, as any team can send
						one; every handler answers B_GET_SUPPORTED_SUITES
		@results		the looper still answers the next message
	 */
	void SendReply_AsyncReplyPortFull_DoesNotBlock()
	{
		_CheckReplyToFullPort(B_GET_SUPPORTED_SUITES, false);
	}

	/**
		SendReply()
		@case			the reply target is a looper that doesn't read its
						port for a while, and its port is full
		@results		the replying looper keeps answering, and all replies
						arrive in order once the target reads its port again
	 */
	void SendReply_ReplyPortBusy_RepliesArriveInOrder()
	{
		SinkLooper* sink = new SinkLooper;
		sink->Run();
		BMessenger sinkMessenger(NULL, sink);
		CPPUNIT_ASSERT_EQUAL(B_OK, sinkMessenger.SendMessage('blok'));
		CPPUNIT_ASSERT_EQUAL(B_OK, acquire_sem(sink->fBlocked));
		BMessage fill('fill');
		while (sinkMessenger.SendMessage(&fill, (BHandler*)NULL, 0) == B_OK)
			;

		Looper1* looper = new Looper1("looper1");
		looper->Run();
		BMessenger messenger(NULL, looper);
		for (int32 i = 0; i < SinkLooper::kCount; i++) {
			BMessage request('echo');
			request.AddInt32("index", i);
			CPPUNIT_ASSERT_EQUAL(B_OK,
				messenger.SendMessage(&request, sinkMessenger));
		}

		// the replying looper must still answer
		BMessage request('2345');
		BMessage reply;
		status_t status = messenger.SendMessage(&request, &reply,
			B_INFINITE_TIMEOUT, 2000000);

		release_sem(sink->fUnblock);
		CPPUNIT_ASSERT_EQUAL(B_OK, status);
		CPPUNIT_ASSERT_EQUAL(B_OK,
			acquire_sem_etc(sink->fDone, 1, B_RELATIVE_TIMEOUT, 5000000));
		for (int32 i = 0; i < SinkLooper::kCount; i++)
			CPPUNIT_ASSERT_EQUAL(i, sink->fIndices[i]);

		looper->Lock();
		looper->Quit();
		sink->Lock();
		sink->Quit();
	}

	/**
		SendReply()
		@case			many replies go to full ports nobody reads
		@results		the replying looper never waits, and only a limited
						number of replies is kept: per port, and in bytes
	 */
	void SendReply_ReplyPortNeverRead_QueueIsCapped()
	{
		Looper1* looper = new Looper1("looper1");
		looper->Run();
		BMessenger messenger(NULL, looper);

		port_id small = _CreateFullPort();
		port_id large = _CreateFullPort();
		_SendEchoRequests(messenger, small, 50, 0);
		_SendEchoRequests(messenger, large, 50, 100000);

		// queued in order after the requests, so it comes last
		BMessage request('2345');
		BMessage reply;
		status_t status = messenger.SendMessage(&request, &reply,
			B_INFINITE_TIMEOUT, 2000000);
		delete_port(small);
		delete_port(large);
		CPPUNIT_ASSERT_EQUAL(B_OK, status);

		looper->Lock();
		int32 sent = looper->fRepliesSent;
		int32 failed = looper->fRepliesFailed;
		looper->Quit();

		// 32 small ones fit, and the 1 MB budget takes 10 of 100 kB
		printf("queued %" B_PRId32 ", dropped %" B_PRId32 "\n", sent, failed);
		CPPUNIT_ASSERT_EQUAL((int32)100, sent + failed);
		CPPUNIT_ASSERT(sent >= 32 + 1 && sent <= 32 + 10);
	}

	/**
		SendReply()
		@case			one thread holds a looper's message queue lock and
						deletes a message that still owes a reply to a full
						port, as BView::GetMouse() does with old mouse
						messages, while another thread replies to a handler
						of that looper
		@results		neither thread waits for the other
	 */
	void SendReply_WhileQueueLockedByReplier_DoesNotDeadlock()
	{
		BLooper* looper = new BLooper("target");
		looper->Run();
		port_id port = _CreateFullPort();

		DeadlockState state;
		state.queue = looper->MessageQueue();
		state.locked = create_sem(0, "locked");
		state.deleteNow = create_sem(0, "delete now");
		state.deleted = create_sem(0, "deleted");
		state.replied = create_sem(0, "replied");

		// It owes a reply to the full port.
		state.owing = new BMessage('owes');
		BMessage::Private(state.owing).SetReply(_MessengerFor(port));
		BMessage::Private(state.owing).GetMessageHeader()->flags
			|= MESSAGE_FLAG_REPLY_REQUIRED;

		// Its reply goes to the looper, which is a direct target.
		state.request = new BMessage('rqst');
		BMessage::Private(state.request).SetReply(BMessenger(looper));
		BMessage::Private(state.request).GetMessageHeader()->flags
			|= MESSAGE_FLAG_WAS_DELIVERED;

		thread_id locker = spawn_thread(_HoldQueueAndDelete, "queue locker",
			B_NORMAL_PRIORITY, &state);
		resume_thread(locker);
		CPPUNIT_ASSERT_EQUAL(B_OK, acquire_sem(state.locked));

		// The replier waits for the queue lock.
		thread_id replier = spawn_thread(_Reply, "replier", B_NORMAL_PRIORITY,
			&state);
		resume_thread(replier);
		thread_info info;
		for (int32 i = 0; i < 100; i++) {
			snooze(10000);
			if (get_thread_info(replier, &info) == B_OK
				&& info.state == B_THREAD_WAITING)
				break;
		}
		snooze(50000);

		release_sem(state.deleteNow);
		status_t deleted = acquire_sem_etc(state.deleted, 1,
			B_RELATIVE_TIMEOUT, 2000000);
		status_t replied = acquire_sem_etc(state.replied, 1,
			B_RELATIVE_TIMEOUT, 2000000);
		CPPUNIT_ASSERT_EQUAL(B_OK, deleted);
		CPPUNIT_ASSERT_EQUAL(B_OK, replied);

		status_t result;
		wait_for_thread(locker, &result);
		wait_for_thread(replier, &result);
		delete state.request;
		delete_port(port);
		delete_sem(state.locked);
		delete_sem(state.deleteNow);
		delete_sem(state.deleted);
		delete_sem(state.replied);
		looper->Lock();
		looper->Quit();
	}

	struct DeadlockState {
		BMessageQueue*	queue;
		BMessage*		owing;
		BMessage*		request;
		sem_id			locked;
		sem_id			deleteNow;
		sem_id			deleted;
		sem_id			replied;
	};

	static status_t _HoldQueueAndDelete(void* data)
	{
		DeadlockState* state = (DeadlockState*)data;
		state->queue->Lock();
		release_sem(state->locked);
		acquire_sem(state->deleteNow);
		delete state->owing;
		state->queue->Unlock();
		release_sem(state->deleted);
		return B_OK;
	}

	static status_t _Reply(void* data)
	{
		DeadlockState* state = (DeadlockState*)data;
		state->request->SendReply('rply');
		release_sem(state->replied);
		return B_OK;
	}

	port_id _CreateFullPort()
	{
		port_id port = create_port(1, "full reply port");
		CPPUNIT_ASSERT(port >= 0);
		CPPUNIT_ASSERT_EQUAL(B_OK, write_port(port, 0, NULL, 0));
		return port;
	}

	BMessenger _MessengerFor(port_id port)
	{
		thread_info threadInfo;
		get_thread_info(find_thread(NULL), &threadInfo);
		BMessenger messenger;
		BMessenger::Private(messenger).SetTo(threadInfo.team, port,
			B_NULL_TOKEN);
		return messenger;
	}

	void _SendEchoRequests(BMessenger& messenger, port_id port, int32 count,
		int32 size)
	{
		BMessenger replyTo = _MessengerFor(port);
		for (int32 i = 0; i < count; i++) {
			BMessage request('echo');
			request.AddInt32("index", i);
			request.AddInt32("size", size);
			CPPUNIT_ASSERT_EQUAL(B_OK,
				messenger.SendMessage(&request, replyTo));
		}
	}

	void _CheckReplyToFullPort(uint32 what, bool replyRequired)
	{
		port_id port = _CreateFullPort();

		BLooper* looper = new Looper1("looper1");
		looper->Run();
		BMessenger messenger(NULL, looper);
		BMessenger replyTo = _MessengerFor(port);

		// sent through the looper's port, as from another team
		BMessage message(what);
		CPPUNIT_ASSERT_EQUAL(B_OK, BMessage::Private(message).SendMessage(
			BMessenger::Private(messenger).Port(), -1, B_PREFERRED_TOKEN,
			B_INFINITE_TIMEOUT, replyRequired, replyTo));

		// the looper must still answer
		BMessage request('2345');
		BMessage reply;
		status_t status = messenger.SendMessage(&request, &reply,
			B_INFINITE_TIMEOUT, 2000000);

		// frees a looper stuck in write_port()
		delete_port(port);

		CPPUNIT_ASSERT_EQUAL(B_OK, status);
		CPPUNIT_ASSERT(reply.what == '3456');

		looper->Lock();
		looper->Quit();
	}

	/**
		HasSameData(const BMessage& other, bool ignoreFieldOrder, bool deep)
		@case			nested messages with the same fields in another order
		@results		they are the same if deep and ignoreFieldOrder are
						set, and only then
	 */
	void HasSameData_Deep_ComparesNestedFields()
	{
		BMessage inner1;
		inner1.AddInt32("a", 1);
		inner1.AddInt32("b", 2);
		BMessage inner2;
		inner2.AddInt32("b", 2);
		inner2.AddInt32("a", 1);
		BMessage inner3;
		inner3.AddInt32("a", 1);
		inner3.AddInt32("b", 3);

		BMessage outer1;
		outer1.AddMessage("inner", &inner1);
		BMessage outer2;
		outer2.AddMessage("inner", &inner2);
		BMessage outer3;
		outer3.AddMessage("inner", &inner3);

		CPPUNIT_ASSERT(outer1.HasSameData(outer2, true, true));
		CPPUNIT_ASSERT(!outer1.HasSameData(outer2, false, true));
		CPPUNIT_ASSERT(!outer1.HasSameData(outer2, true, false));
		CPPUNIT_ASSERT(!outer1.HasSameData(outer3, true, true));

		// and each item of a field, not just the first one
		outer1.AddMessage("inner", &inner2);
		outer2.AddMessage("inner", &inner1);
		CPPUNIT_ASSERT(outer1.HasSameData(outer2, true, true));
		outer3.AddMessage("inner", &inner1);
		outer3.ReplaceMessage("inner", 0, &inner1);
		CPPUNIT_ASSERT(outer1.HasSameData(outer3, true, true));
		outer3.ReplaceMessage("inner", 1, &inner3);
		CPPUNIT_ASSERT(!outer1.HasSameData(outer3, true, true));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(MessageTest, getTestSuiteName());
