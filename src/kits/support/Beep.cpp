/*
 * Copyright 2004-2009, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2007, Jérôme Duval. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include <Beep.h>

#include <stdio.h>

#include <DataExchange.h>
#include <MediaSounds.h>


// A media server that hangs must not block the caller, often a window
// thread, for good
static const bigtime_t kTimeout = 3000000;


/*!	Returns the status a media server replied with. The media add-on server
	replies with the status as the reply's \c what code, and the media server
	sends no reply on success (the message deleted unanswered sends a
	\c B_NO_REPLY). An "error" field, if there is one, wins.
*/
static status_t
reply_status(const BMessage& reply)
{
	int32 error;
	if (reply.FindInt32("error", &error) == B_OK)
		return error;

	if ((int32)reply.what < 0)
		return (int32)reply.what;

	return B_OK;
}


status_t
system_beep(const char* eventName)
{
	BMessenger messenger("application/x-vnd.Be.addon-host");
	if (!messenger.IsValid())
		return B_ERROR;

	BMessage msg(MEDIA_ADD_ON_SERVER_PLAY_MEDIA), reply;
	msg.AddString(MEDIA_NAME_KEY, eventName ? eventName : MEDIA_SOUNDS_BEEP);
	msg.AddString(MEDIA_TYPE_KEY, MEDIA_TYPE_SOUNDS);

	if (messenger.SendMessage(&msg, &reply, kTimeout, kTimeout) != B_OK)
		return B_BAD_REPLY;

	return reply_status(reply);
}


status_t
beep()
{
	return system_beep(NULL);
}


status_t
add_system_beep_event(const char* name, uint32 flags)
{
	BMessenger messenger("application/x-vnd.Be.media-server");
	if (!messenger.IsValid())
		return B_ERROR;

	BMessage msg(MEDIA_SERVER_ADD_SYSTEM_BEEP_EVENT), reply;
	msg.AddString(MEDIA_NAME_KEY, name);
	msg.AddString(MEDIA_TYPE_KEY, MEDIA_TYPE_SOUNDS);
	msg.AddInt32(MEDIA_FLAGS_KEY, flags);

	if (messenger.SendMessage(&msg, &reply, kTimeout, kTimeout) != B_OK)
		return B_BAD_REPLY;

	return reply_status(reply);
}
