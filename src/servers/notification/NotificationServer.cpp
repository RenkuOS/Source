/*
 * Copyright 2010-2017, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Pier Luigi Fiorini, pierluigi.fiorini@gmail.com
 */


#include "NotificationServer.h"

#include <stdlib.h>
#include <string.h>

#include <Alert.h>
#include <Beep.h>
#include <Bitmap.h>
#include <Catalog.h>
#include <Entry.h>
#include <NodeInfo.h>
#include <Notification.h>
#include <Notifications.h>
#include <Path.h>
#include <PropertyInfo.h>
#include <Roster.h>
#include <StringFormat.h>

#include <oom_killer_defs.h>

#include "NotificationWindow.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "NotificationServer"


const char* kSoundNames[] = {
	"Notification information",
	"Notification important",
	"Notification error",
	"Notification progress",
	NULL
};


NotificationServer::NotificationServer(status_t& error)
	:
	BServer(kNotificationServerSignature, true, &error),
	fOOMKillerPort(-1),
	fOOMKillerThread(-1)
{
}


NotificationServer::~NotificationServer()
{
	if (fOOMKillerPort >= 0) {
		delete_port(fOOMKillerPort);
		status_t result;
		wait_for_thread(fOOMKillerThread, &result);
	}
}


void
NotificationServer::ReadyToRun()
{
	fWindow = new NotificationWindow();

	fOOMKillerPort = create_port(4, OOM_KILLER_PORT_NAME);
	if (fOOMKillerPort >= 0) {
		fOOMKillerThread = spawn_thread(&_WatchOOMKiller, "oom killer watcher",
			B_LOW_PRIORITY, (void*)(addr_t)fOOMKillerPort);
		if (fOOMKillerThread < 0 || resume_thread(fOOMKillerThread) != B_OK) {
			delete_port(fOOMKillerPort);
			fOOMKillerPort = -1;
		}
	}
}


/*!	Tells the user about every team the kernel killed because memory ran
	out. Ends when the port is deleted.
*/
/*static*/ status_t
NotificationServer::_WatchOOMKiller(void* data)
{
	const port_id port = (port_id)(addr_t)data;
	port_message_info info;
	while (get_port_message_info_etc(port, &info, 0, 0) == B_OK) {
		oom_killer_notification killed;
		int32 code;
		if (read_port(port, &code, &killed, sizeof(killed))
				!= (ssize_t)sizeof(killed)
			|| code != OOM_KILLER_TEAM_KILLED
			|| info.sender_team != B_SYSTEM_TEAM) {
			// only the kernel tells
			continue;
		}

		// The path is everything up to the first argument.
		killed.args[sizeof(killed.args) - 1] = '\0';
		char* space = strchr(killed.args, ' ');
		if (space != NULL)
			*space = '\0';
		BPath path(killed.args);
		const char* name = path.Leaf() != NULL ? path.Leaf() : killed.args;

		BString content;
		BStringFormat format(B_TRANSLATE("%name% was quit because the "
			"computer ran out of memory. It used {0, plural, other{# MiB}}."));
		format.Format(content, (int32)(killed.committed / (1024 * 1024)));
		content.ReplaceFirst("%name%", name);

		BNotification notification(B_IMPORTANT_NOTIFICATION);
		notification.SetGroup(B_TRANSLATE("System"));
		notification.SetTitle(B_TRANSLATE("Out of memory"));
		notification.SetContent(content);

		entry_ref ref;
		BBitmap icon(BRect(0, 0, 31, 31), B_RGBA32);
		if (get_ref_for_path(killed.args, &ref) == B_OK
			&& BNodeInfo::GetTrackerIcon(&ref, &icon, B_LARGE_ICON) == B_OK) {
			notification.SetIcon(&icon);
		}
		notification.Send();
	}
	return B_OK;
}


void
NotificationServer::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kNotificationMessage:
		{
			// Skip this message if we don't have the window
			if (!fWindow)
				return;

			// Emit a sound for this event
			// Progress notifications only emit a sound if the visible percentage changed
			int32 type = 0;
			if (message->FindInt32("_type", &type) == B_OK) {
				if (type < (int32)(sizeof(kSoundNames) / sizeof(const char*))
					&& type != B_PROGRESS_NOTIFICATION)
					system_beep(kSoundNames[type]);
			}

			// Let the notification window handle this message
			BMessenger(fWindow).SendMessage(message);
			break;
		}
		default:
			BApplication::MessageReceived(message);
	}
}


status_t
NotificationServer::GetSupportedSuites(BMessage* msg)
{
	msg->AddString("suites", "suite/x-vnd.Haiku-notification_server");

	BPropertyInfo info(main_prop_list);
	msg->AddFlat("messages", &info);

	return BApplication::GetSupportedSuites(msg);
}


BHandler*
NotificationServer::ResolveSpecifier(BMessage* msg, int32 index,
	BMessage* spec, int32 from, const char* prop)
{
	BPropertyInfo info(main_prop_list);

	if (strcmp(prop, "message") == 0) {
		BMessenger messenger(fWindow);
		messenger.SendMessage(msg, fWindow);
		return NULL;
	}

	return BApplication::ResolveSpecifier(msg, index, spec, from, prop);
}


// #pragma mark -


int
main(int argc, char* argv[])
{
	int32 i = 0;

	// Add system sounds
	while (kSoundNames[i] != NULL)
		add_system_beep_event(kSoundNames[i++], 0);

	// Start!
	status_t error;
	NotificationServer server(error);
	if (error == B_OK)
		server.Run();

	return error == B_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
