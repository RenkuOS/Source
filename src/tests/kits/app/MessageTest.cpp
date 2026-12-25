/*
 * Copyright 2002-2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <stdio.h>

#include <Looper.h>
#include <Message.h>
#include <Messenger.h>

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
		Looper1(const char* name) : BLooper(name) {;}
		
		void MessageReceived(BMessage* msg)
		{
			switch (msg->what)
			{
				case '1234':
					break;
				case '2345':
					msg->SendReply('3456');
					break;
				default:
					BLooper::MessageReceived(msg);
			}
		}
};


class MessageTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(MessageTest);
	CPPUNIT_TEST(Constructor_Default_WhatIsZero);
	CPPUNIT_TEST(Constructor_WithWhat_WhatIsCorrect);
	CPPUNIT_TEST(Constructor_Copy_Matches);
	CPPUNIT_TEST(Destructor_WithReply_ReceivedReply);
	CPPUNIT_TEST(Destructor_NoReply_ReceivedNoReply);
	CPPUNIT_TEST(Destructor_ReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(Destructor_KMessageReplyPortFull_DoesNotBlock);
	CPPUNIT_TEST(EasyFind_OnEmpty_ReturnsDefaults);
	CPPUNIT_TEST(Assignment_Typical_WhatMatches);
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
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(MessageTest, getTestSuiteName());
