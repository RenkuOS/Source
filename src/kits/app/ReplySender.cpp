/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


//!	Delivers replies to full ports later, so a looper never waits for one.


#include "ReplySender.h"

#include <new>
#include <pthread.h>
#include <stdlib.h>

#include <AppMisc.h>
#include <DirectMessageTarget.h>
#include <MessagePrivate.h>
#include <MessengerPrivate.h>
#include <TokenSpace.h>


namespace BPrivate {


// A port whose reader is stuck must not use up the queue, nor memory. A
// looper's own port already holds B_LOOPER_PORT_DEFAULT_CAPACITY messages,
// so a port that is full with this many replies waiting is not just busy.
static const int32 kMaxRepliesPerPort = 32;
static const size_t kMaxQueuedSize = 1024 * 1024;
static const bigtime_t kRetryDelay = 20000;


struct QueuedReply {
	QueuedReply*	next;
	BMessage*		message;
	BMessenger		target;
	BMessenger		replyTo;
	size_t			size;
};

struct ReplyPort {
	ReplyPort*		next;
	port_id			port;
	QueuedReply*	first;
	QueuedReply*	last;
	int32			count;
};


// sLock only guards the lists and counters below. Nothing that sends a
// message, touches a BDirectMessageTarget, or deletes a BMessage is called
// while it is held: those take the lock of a looper's message queue, or
// come back here through BMessage::_Clear(), whose callers may hold that
// lock themselves.
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static ReplyPort* sPorts;
static size_t sQueuedSize;
static thread_id sThread = -1;
static bool sQuitting;
static bool sAtExitRegistered;


static bool
is_direct_target(BMessenger& target)
{
	BMessenger::Private targetPrivate(target);
	if (targetPrivate.Team() != current_team())
		return false;

	BDirectMessageTarget* direct = NULL;
	gDefaultTokens.AcquireHandlerTarget(targetPrivate.Token(), &direct);
	if (direct == NULL)
		return false;

	direct->Release();
	return true;
}


static status_t
try_send(BMessenger& target, BMessage* message, BMessenger& replyTo,
	bool direct)
{
	if (!direct) {
		// Don't flatten the message, nor hand over an area for a large one,
		// when the port is full anyway.
		port_info info;
		status_t status = get_port_info(BMessenger::Private(target).Port(),
			&info);
		if (status != B_OK)
			return status;
		if (info.queue_count >= info.capacity)
			return B_WOULD_BLOCK;
	}

	return target.SendMessage(message, replyTo, 0);
}


static inline bool
would_block(status_t status)
{
	return status == B_WOULD_BLOCK || status == B_TIMED_OUT;
}


static ReplyPort*
find_port(port_id portID)
{
	ReplyPort* port = sPorts;
	while (port != NULL && port->port != portID)
		port = port->next;
	return port;
}


static void
delete_reply(QueuedReply* reply)
{
	delete reply->message;
	delete reply;
}


/*!	Removes the first reply of \a port, and the port when that was its last
	one. Returns the port to try next. Must hold sLock.
*/
static ReplyPort*
remove_first_reply(ReplyPort* port)
{
	QueuedReply* reply = port->first;
	port->first = reply->next;
	port->count--;
	sQueuedSize -= reply->size;
	if (port->first != NULL)
		return port;

	ReplyPort* next = port->next;
	ReplyPort** link = &sPorts;
	while (*link != port)
		link = &(*link)->next;
	*link = next;
	delete port;
	return next;
}


/*!	Only this thread removes replies from the queue, so the first reply of
	a port, and the port itself, stay valid while it sends without sLock.
	Other threads only append, which keeps the order of each port.
*/
static status_t
reply_sender_thread(void*)
{
	bool progress = true;
	while (true) {
		if (!progress)
			snooze(kRetryDelay);
		progress = false;

		pthread_mutex_lock(&sLock);
		ReplyPort* port = sPorts;
		while (port != NULL && !sQuitting) {
			QueuedReply* reply = port->first;
			pthread_mutex_unlock(&sLock);

			status_t status = try_send(reply->target, reply->message,
				reply->replyTo, is_direct_target(reply->target));

			pthread_mutex_lock(&sLock);
			if (would_block(status)) {
				port = port->next;
				continue;
			}

			// Sent, or it never can be: B_BAD_PORT_ID once the port is gone.
			port = remove_first_reply(port);
			pthread_mutex_unlock(&sLock);
			delete_reply(reply);
			progress = true;
			pthread_mutex_lock(&sLock);
		}

		if (sPorts == NULL || sQuitting) {
			sThread = -1;
			pthread_mutex_unlock(&sLock);
			return B_OK;
		}
		pthread_mutex_unlock(&sLock);
	}
}


static void
reply_sender_exit()
{
	// Stop before the objects the thread uses are destroyed. Replies that
	// are still queued are lost with the team.
	pthread_mutex_lock(&sLock);
	sQuitting = true;
	thread_id thread = sThread;
	pthread_mutex_unlock(&sLock);

	// It may be sending without the lock; a send doesn't wait.
	if (thread >= 0)
		wait_for_thread(thread, NULL);
}


//!	Must hold sLock.
static status_t
queue_reply(port_id portID, QueuedReply* reply)
{
	if (sQuitting)
		return B_WOULD_BLOCK;

	ReplyPort* port = find_port(portID);
	if ((port != NULL && port->count >= kMaxRepliesPerPort)
		|| sQueuedSize + reply->size > kMaxQueuedSize)
		return B_WOULD_BLOCK;

	if (port == NULL && (port = new(std::nothrow) ReplyPort()) == NULL)
		return B_NO_MEMORY;

	if (sThread < 0) {
		if (!sAtExitRegistered) {
			// Registered after the static objects of libbe were
			// constructed, so it runs before they are destroyed.
			if (atexit(reply_sender_exit) != 0) {
				if (port->first == NULL)
					delete port;
				return B_NO_MEMORY;
			}
			sAtExitRegistered = true;
		}

		sThread = spawn_thread(reply_sender_thread, "reply sender",
			B_NORMAL_PRIORITY, NULL);
		if (sThread < 0 || resume_thread(sThread) != B_OK) {
			status_t status = sThread < 0 ? sThread : B_ERROR;
			sThread = -1;
			if (port->first == NULL)
				delete port;
			return status;
		}
	}

	reply->next = NULL;
	if (port->first == NULL) {
		port->next = sPorts;
		port->port = portID;
		port->first = reply;
		port->count = 0;
		sPorts = port;
	} else
		port->last->next = reply;
	port->last = reply;
	port->count++;
	sQueuedSize += reply->size;
	return B_OK;
}


static QueuedReply*
copy_reply(BMessenger& target, BMessage* message, BMessenger& replyTo)
{
	QueuedReply* reply = new(std::nothrow) QueuedReply;
	if (reply == NULL)
		return NULL;

	reply->message = new(std::nothrow) BMessage(*message);
	if (reply->message == NULL
		|| BMessage::Private(reply->message).GetMessageHeader() == NULL) {
		delete reply->message;
		delete reply;
		return NULL;
	}

	// The copy drops the flags that make it a reply. It doesn't take over
	// a synchronous reply the message itself still owes: that stays with
	// the original.
	BMessage::Private(reply->message).GetMessageHeader()->flags
		= BMessage::Private(message).GetMessageHeader()->flags
			& ~(MESSAGE_FLAG_REPLY_REQUIRED | MESSAGE_FLAG_REPLY_DONE);
	reply->target = target;
	reply->replyTo = replyTo;
	reply->size = sizeof(QueuedReply) + sizeof(BMessage)
		+ message->FlattenedSize();
	return reply;
}


/*!	Sends a reply like BMessenger::SendMessage(). With B_INFINITE_TIMEOUT,
	it doesn't wait for room in the port, which belongs to whoever sent the
	message: when the port is full, the reply is queued and sent as soon as
	there is room. Replies to a port stay in order.
*/
status_t
send_reply(BMessenger& target, BMessage* reply, BMessenger& replyTo,
	bigtime_t timeout)
{
	if (timeout != B_INFINITE_TIMEOUT)
		return target.SendMessage(reply, replyTo, timeout);

	// A handler in this team gets the message in its queue directly, which
	// never waits, so it doesn't need the queue here.
	bool direct = is_direct_target(target);
	port_id portID = BMessenger::Private(target).Port();

	bool queued = false;
	if (!direct) {
		pthread_mutex_lock(&sLock);
		queued = find_port(portID) != NULL;
		pthread_mutex_unlock(&sLock);
	}

	// While a port has queued replies, later ones join them, so they stay
	// in order. When the queue empties meanwhile, the reply goes after the
	// ones that were sent.
	if (!queued) {
		status_t status = try_send(target, reply, replyTo, direct);
		if (!would_block(status))
			return status;
	}

	QueuedReply* copy = copy_reply(target, reply, replyTo);
	if (copy == NULL)
		return B_NO_MEMORY;

	pthread_mutex_lock(&sLock);
	status_t status = queue_reply(portID, copy);
	pthread_mutex_unlock(&sLock);

	if (status != B_OK)
		delete_reply(copy);
	return status;
}


void
reply_sender_init_after_fork()
{
	// Only the forking thread is left, and another thread may have held a
	// lock that deleting a message needs, so the queue is only forgotten.
	// The parent sends the queued replies.
	sLock = (pthread_mutex_t)PTHREAD_MUTEX_INITIALIZER;
	sThread = -1;
	sPorts = NULL;
	sQueuedSize = 0;
}


}	// namespace BPrivate
