/*
 * Copyright 2010-2017, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Pier Luigi Fiorini, pierluigi.fiorini@gmail.com
 */


#include "NotificationServer.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include <Alert.h>
#include <AppUsage.h>
#include <Beep.h>
#include <Bitmap.h>
#include <Catalog.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <MessageRunner.h>
#include <NodeInfo.h>
#include <NodeMonitor.h>
#include <Notification.h>
#include <Notifications.h>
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


static const size_t kMaxNotificationSubscribers = 64;


static void
pack_history_entry(const NotificationHistoryEntry& entry, BMessage& out)
{
	out.AddInt64("id", entry.id);
	out.AddInt64("timestamp", entry.timestamp);
	out.AddInt32("type", entry.type);
	out.AddString("group", entry.group.c_str());
	out.AddString("title", entry.title.c_str());
	out.AddString("content", entry.content.c_str());
	out.AddString("source_sig", entry.sourceSignature.c_str());
	out.AddString("source_name", entry.sourceName.c_str());
	out.AddString("message_id", entry.messageID.c_str());
	out.AddString("on_click_app", entry.onClickApp.c_str());
	out.AddBool("read", entry.read);
}


static bool
unpack_history_entry(const BMessage& msg, NotificationHistoryEntry& out)
{
	if (msg.FindInt64("id", &out.id) != B_OK)
		return false;
	msg.FindInt64("timestamp", &out.timestamp);
	msg.FindInt32("type", &out.type);
	const char* str = NULL;
	if (msg.FindString("group", &str) == B_OK && str != NULL)
		out.group = str;
	if (msg.FindString("title", &str) == B_OK && str != NULL)
		out.title = str;
	if (msg.FindString("content", &str) == B_OK && str != NULL)
		out.content = str;
	if (msg.FindString("source_sig", &str) == B_OK && str != NULL)
		out.sourceSignature = str;
	if (msg.FindString("source_name", &str) == B_OK && str != NULL)
		out.sourceName = str;
	if (msg.FindString("message_id", &str) == B_OK && str != NULL)
		out.messageID = str;
	if (msg.FindString("on_click_app", &str) == B_OK && str != NULL)
		out.onClickApp = str;
	msg.FindBool("read", &out.read);
	return true;
}


NotificationServer::NotificationServer(status_t& error)
	:
	BServer(kNotificationServerSignature, true, &error),
	fWindow(NULL),
	fDndTimer(NULL),
	fOOMKillerPort(-1),
	fOOMKillerThread(-1)
{
}


NotificationServer::~NotificationServer()
{
	delete fDndTimer;
	fDndTimer = NULL;
	if (fOOMKillerPort >= 0) {
		delete_port(fOOMKillerPort);
		status_t result;
		wait_for_thread(fOOMKillerThread, &result);
	}
}


void
NotificationServer::ReadyToRun()
{
	if (find_directory(B_USER_CACHE_DIRECTORY, &fHistoryPath) == B_OK) {
		fHistoryPath.Append("Notifications");
		create_directory(fHistoryPath.Path(), 0755);
		fHistoryPath.Append("history.msg");
		_LoadHistory();
		_ScheduleDndTimer();
	}
	_LoadAppMutesFromSettings(true);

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
	while (true) {
		// a signal or being suspended and resumed interrupts the wait
		status_t status = get_port_message_info_etc(port, &info, 0, 0);
		if (status == B_INTERRUPTED)
			continue;
		if (status != B_OK)
			break;

		oom_killer_notification killed;
		int32 code;
		if (read_port(port, &code, &killed, sizeof(killed))
				!= (ssize_t)sizeof(killed)
			|| code != OOM_KILLER_TEAM_KILLED
			|| info.sender_team != B_SYSTEM_TEAM) {
			// only the kernel tells
			continue;
		}

		killed.name[sizeof(killed.name) - 1] = '\0';
		killed.path[sizeof(killed.path) - 1] = '\0';
		const char* name = killed.name;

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
		if (killed.path[0] == '/'
			&& get_ref_for_path(killed.path, &ref) == B_OK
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
		case B_NODE_MONITOR:
			_LoadAppMutesFromSettings(false);
			_NotifySubscribers();
			break;
		case kNotificationMessage:
		{
			_ExpireDndIfNeeded();

			NotificationHistoryEntry entry;
			bool valid = _RecordNotification(message, entry);

			if (fHistory.ShouldSuppressDelivery((int64)time(NULL),
					valid ? entry.sourceSignature : std::string(),
					valid ? entry.group : std::string())) {
				// Under Do Not Disturb or per-app muting, record into
				// persistent history and notify subscribers, but suppress
				// audio beeps and popup toasts while acknowledging the sender.
				if (message->IsSourceWaiting()) {
					BMessage reply(B_REPLY);
					reply.AddInt32("error", B_OK);
					message->SendReply(&reply);
				}
				return;
			}

			// Skip visual delivery if we don't have the window
			if (!fWindow)
				return;

			// Emit a sound for this event
			// Progress notifications only emit a sound if the visible percentage changed
			int32 type = 0;
			if (message->FindInt32("_type", &type) == B_OK) {
				if (type >= 0
					&& type < (int32)(sizeof(kSoundNames) / sizeof(const char*))
					&& kSoundNames[type] != NULL
					&& type != B_PROGRESS_NOTIFICATION) {
					system_beep(kSoundNames[type]);
				}
			}

			// Let the notification window handle this message
			BMessenger(fWindow).SendMessage(message);
			break;
		}
		case kNotificationDndExpired:
			_ExpireDndIfNeeded();
			_ScheduleDndTimer();
			break;
		case kNotificationGetHistory:
			_ExpireDndIfNeeded();
			_HandleGetHistory(message);
			break;
		case kNotificationDismissEntry:
			_HandleDismissEntry(message);
			break;
		case kNotificationSetAppMuted:
			_HandleSetAppMuted(message);
			break;
		case kNotificationClearHistory:
		{
			fHistory.Clear();
			_SaveHistory();
			_NotifySubscribers();
			if (message->IsSourceWaiting()) {
				BMessage reply(B_REPLY);
				reply.AddInt32("error", B_OK);
				message->SendReply(&reply);
			}
			break;
		}
		case kNotificationMarkRead:
		{
			fHistory.MarkAllRead();
			_SaveHistory();
			_NotifySubscribers();
			if (message->IsSourceWaiting()) {
				BMessage reply(B_REPLY);
				reply.AddInt32("error", B_OK);
				message->SendReply(&reply);
			}
			break;
		}
		case kNotificationGetDnd:
		{
			_ExpireDndIfNeeded();
			BMessage reply(B_REPLY);
			reply.AddBool("dnd", fHistory.IsDnd());
			reply.AddInt64("dnd_until", fHistory.DndUntil());
			reply.AddInt32("unread_count", (int32)fHistory.UnreadCount());
			reply.AddInt32("count", (int32)fHistory.Count());
			for (std::set<std::string>::const_iterator it
					= fHistory.MutedApps().begin();
				it != fHistory.MutedApps().end(); ++it) {
				reply.AddString("muted_app", it->c_str());
			}
			message->SendReply(&reply);
			break;
		}
		case kNotificationSetDnd:
		{
			bool dnd = false;
			int64 dndUntil = 0;
			status_t status = B_BAD_VALUE;
			type_code type = B_ANY_TYPE;
			int32 count = 0;
			bool validUntil = true;
			if (message->GetInfo("dnd_until", &type, &count) == B_OK) {
				if (message->FindInt64("dnd_until", &dndUntil) != B_OK
					|| dndUntil < 0) {
					validUntil = false;
				}
			}
			if (validUntil && message->FindBool("dnd", &dnd) == B_OK) {
				fHistory.SetDnd(dnd, dndUntil);
				_ExpireDndIfNeeded();
				_ScheduleDndTimer();
				_SaveHistory();
				_NotifySubscribers();
				status = B_OK;
			}
			if (message->IsSourceWaiting()) {
				BMessage reply(B_REPLY);
				reply.AddInt32("error", status);
				reply.AddBool("dnd", fHistory.IsDnd());
				reply.AddInt64("dnd_until", fHistory.DndUntil());
				message->SendReply(&reply);
			}
			break;
		}
		case kNotificationSubscribe:
			_ExpireDndIfNeeded();
			_HandleSubscribe(message, true);
			break;
		case kNotificationUnsubscribe:
			_HandleSubscribe(message, false);
			break;
		default:
			BApplication::MessageReceived(message);
	}
}


void
NotificationServer::_ScheduleDndTimer()
{
	delete fDndTimer;
	fDndTimer = NULL;

	if (!fHistory.IsDnd() || fHistory.DndUntil() <= 0)
		return;

	int64 now = (int64)time(NULL);
	int64 remaining = fHistory.DndUntil() - now;
	if (remaining <= 0) {
		_ExpireDndIfNeeded();
		return;
	}
	// Cap single sleep hop to 3600s so clock jumps stay bounded within an
	// hour while keeping 0% idle CPU.
	if (remaining > 3600)
		remaining = 3600;
	bigtime_t delayUs = (bigtime_t)remaining * 1000000LL;
	fDndTimer = new BMessageRunner(BMessenger(this),
		BMessage(kNotificationDndExpired), delayUs, 1);
}


void
NotificationServer::_ExpireDndIfNeeded()
{
	if (fHistory.ExpireDndIfNeeded((int64)time(NULL))) {
		delete fDndTimer;
		fDndTimer = NULL;
		_SaveHistory();
		_NotifySubscribers();
	} else if (fHistory.IsDnd() && fHistory.DndUntil() > 0) {
		_ScheduleDndTimer();
	}
}


void
NotificationServer::_LoadAppMutesFromSettings(bool startMonitor)
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK)
		return;
	path.Append(kSettingsFile);

	BFile file(path.Path(),
		startMonitor ? (B_READ_ONLY | B_CREATE_FILE) : B_READ_ONLY);
	if (file.InitCheck() == B_OK) {
		BMessage settings;
		if (settings.Unflatten(&file) == B_OK) {
			fHistory.ClearMuted();

			type_code type;
			int32 count = 0;
			if (settings.GetInfo("app_usage", &type, &count) == B_OK) {
				for (int32 i = 0; i < count; i++) {
					AppUsage app;
					if (settings.FindFlat("app_usage", i, &app) == B_OK
						&& !app.Allowed()) {
						const char* key = (app.Signature() != NULL
							&& app.Signature()[0] != '\0')
							? app.Signature() : app.AppName();
						if (key != NULL && key[0] != '\0')
							fHistory.SetMuted(key, true);
					}
				}
			}
		}
	}

	if (startMonitor) {
		node_ref nref;
		BEntry entry(path.Path());
		if (entry.GetNodeRef(&nref) == B_OK)
			watch_node(&nref, B_WATCH_ALL, BMessenger(this));
	}
}


status_t
NotificationServer::_SaveAppMuteToSettings(const char* appKey, bool muted)
{
	if (appKey == NULL || appKey[0] == '\0')
		return B_BAD_VALUE;

	BPath path;
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	if (status != B_OK)
		return status;
	status = path.Append(kSettingsFile);
	if (status != B_OK)
		return status;

	BFile file(path.Path(), B_READ_WRITE | B_CREATE_FILE);
	status = file.InitCheck();
	if (status != B_OK)
		return status;

	BMessage settings;
	off_t size = 0;
	if (file.GetSize(&size) == B_OK && size > 0) {
		status = settings.Unflatten(&file);
		if (status != B_OK)
			return status;
	}

	type_code type;
	int32 count = 0;
	int32 matchIndex = -1;
	AppUsage matched;
	if (settings.GetInfo("app_usage", &type, &count) == B_OK) {
		for (int32 i = 0; i < count; i++) {
			AppUsage app;
			if (settings.FindFlat("app_usage", i, &app) != B_OK)
				continue;
			if (app.Signature() != NULL && strcmp(app.Signature(), appKey) == 0) {
				matchIndex = i;
				matched = app;
				break;
			}
		}
	}

	if (matchIndex >= 0) {
		matched.SetAllowed(!muted);
		status = settings.ReplaceFlat("app_usage", matchIndex, &matched);
	} else if (muted) {
		AppUsage app(appKey, appKey, false);
		status = settings.AddFlat("app_usage", &app);
	} else {
		return B_OK;
	}
	if (status != B_OK)
		return status;

	status = file.Seek(0, SEEK_SET);
	if (status != B_OK)
		return status;
	status = settings.Flatten(&file);
	if (status != B_OK)
		return status;
	return file.SetSize(file.Position());
}


void
NotificationServer::_LoadHistory()
{
	if (fHistoryPath.InitCheck() != B_OK)
		return;

	BFile file(fHistoryPath.Path(), B_READ_ONLY);
	if (file.InitCheck() != B_OK)
		return;

	off_t fileSize = 0;
	if (file.GetSize(&fileSize) != B_OK || fileSize <= 0
		|| (size_t)fileSize > kMaxPersistedNotificationBytes) {
		return;
	}

	BMessage archive;
	if (archive.Unflatten(&file) != B_OK)
		return;

	bool dnd = false;
	int64 dndUntil = 0;
	archive.FindInt64("dnd_until", &dndUntil);
	if (archive.FindBool("dnd", &dnd) == B_OK) {
		fHistory.SetDnd(dnd, dndUntil);
		fHistory.ExpireDndIfNeeded((int64)time(NULL));
	}

	BMessage entryMsg;
	for (int32 i = 0; archive.FindMessage("entry", i, &entryMsg) == B_OK; ++i) {
		NotificationHistoryEntry entry;
		if (unpack_history_entry(entryMsg, entry))
			fHistory.RestoreEntry(entry);
	}
}


void
NotificationServer::_SaveHistory()
{
	if (fHistoryPath.InitCheck() != B_OK)
		return;

	BMessage archive('nhst');
	archive.AddBool("dnd", fHistory.IsDnd());
	archive.AddInt64("dnd_until", fHistory.DndUntil());
	for (size_t i = 0; i < fHistory.Count(); ++i) {
		const NotificationHistoryEntry* entry = fHistory.EntryAt(i);
		if (entry == NULL)
			continue;
		BMessage entryMsg;
		pack_history_entry(*entry, entryMsg);
		archive.AddMessage("entry", &entryMsg);
	}

	BString tmpPath(fHistoryPath.Path());
	tmpPath << ".tmp";
	BFile file(tmpPath.String(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (file.InitCheck() != B_OK)
		return;

	if (archive.Flatten(&file) == B_OK) {
		file.Sync();
		file.Unset();
		rename(tmpPath.String(), fHistoryPath.Path());
	} else {
		file.Unset();
		remove(tmpPath.String());
	}
}


bool
NotificationServer::_RecordNotification(const BMessage* message,
	NotificationHistoryEntry& outEntry)
{
	if (message == NULL)
		return false;

	BMessage copy(*message);
	BNotification notification(&copy);
	if (notification.InitCheck() != B_OK)
		return false;

	NotificationHistoryEntry entry;
	entry.timestamp = (int64)time(NULL);
	entry.type = (int32)notification.Type();
	if (notification.Group() != NULL)
		entry.group = notification.Group();
	if (notification.Title() != NULL)
		entry.title = notification.Title();
	if (notification.Content() != NULL)
		entry.content = notification.Content();
	if (notification.SourceSignature() != NULL)
		entry.sourceSignature = notification.SourceSignature();
	if (notification.SourceName() != NULL)
		entry.sourceName = notification.SourceName();
	if (notification.MessageID() != NULL)
		entry.messageID = notification.MessageID();
	if (notification.OnClickApp() != NULL)
		entry.onClickApp = notification.OnClickApp();

	fHistory.Record(entry, &outEntry);
	_SaveHistory();
	_NotifySubscribers();
	return true;
}


void
NotificationServer::_HandleGetHistory(BMessage* message)
{
	BMessage reply(B_REPLY);
	reply.AddBool("dnd", fHistory.IsDnd());
	reply.AddInt64("dnd_until", fHistory.DndUntil());
	reply.AddInt32("unread_count", (int32)fHistory.UnreadCount());
	reply.AddInt32("count", (int32)fHistory.Count());

	for (std::set<std::string>::const_iterator it
			= fHistory.MutedApps().begin();
		it != fHistory.MutedApps().end(); ++it) {
		reply.AddString("muted_app", it->c_str());
	}

	for (size_t i = 0; i < fHistory.Count(); ++i) {
		const NotificationHistoryEntry* entry = fHistory.EntryAt(i);
		if (entry == NULL)
			continue;
		BMessage entryMsg;
		pack_history_entry(*entry, entryMsg);
		reply.AddMessage("entry", &entryMsg);
	}

	message->SendReply(&reply);
}


void
NotificationServer::_HandleSetAppMuted(BMessage* message)
{
	status_t status = B_BAD_VALUE;
	bool historyChanged = false;
	bool notifySubscribers = false;

	const char* appKey = NULL;
	bool muted = false;
	bool dismissExisting = false;
	if (message->FindString("app", &appKey) == B_OK
		&& appKey != NULL && appKey[0] != '\0'
		&& strlen(appKey) <= kMaxMutedAppKeyLength
		&& message->FindBool("muted", &muted) == B_OK) {
		bool wasMuted = fHistory.MutedApps().find(appKey)
			!= fHistory.MutedApps().end();
		bool muteChanged = false;
		if (!fHistory.SetMuted(appKey, muted, &muteChanged)) {
			status = B_NO_MEMORY;
		} else {
			status = _SaveAppMuteToSettings(appKey, muted);
			if (status != B_OK) {
				if (muteChanged)
					fHistory.SetMuted(appKey, wasMuted);
			} else {
				_LoadAppMutesFromSettings(false);
				if (muteChanged)
					notifySubscribers = true;
				if (muted
					&& message->FindBool("dismiss_existing", &dismissExisting)
						== B_OK
					&& dismissExisting) {
					if (fHistory.DismissByAppKey(appKey) > 0) {
						historyChanged = true;
						notifySubscribers = true;
					}
				}
			}
		}
	}

	if (historyChanged)
		_SaveHistory();
	if (notifySubscribers)
		_NotifySubscribers();

	if (message->IsSourceWaiting()) {
		BMessage reply(B_REPLY);
		reply.AddInt32("error", status);
		for (std::set<std::string>::const_iterator it
				= fHistory.MutedApps().begin();
			it != fHistory.MutedApps().end(); ++it) {
			reply.AddString("muted_app", it->c_str());
		}
		message->SendReply(&reply);
	}
}


void
NotificationServer::_HandleDismissEntry(BMessage* message)
{
	status_t status = B_BAD_VALUE;
	bool changed = false;

	int64 id = 0;
	const char* group = NULL;
	if (message->FindInt64("id", &id) == B_OK) {
		changed = fHistory.DismissByID(id);
		status = changed ? B_OK : B_ENTRY_NOT_FOUND;
	} else if (message->FindString("group", &group) == B_OK && group != NULL) {
		changed = fHistory.DismissByGroup(group) > 0;
		status = changed ? B_OK : B_ENTRY_NOT_FOUND;
	}

	if (changed) {
		_SaveHistory();
		_NotifySubscribers();
	}

	if (message->IsSourceWaiting()) {
		BMessage reply(B_REPLY);
		reply.AddInt32("error", status);
		message->SendReply(&reply);
	}
}


void
NotificationServer::_HandleSubscribe(BMessage* message, bool add)
{
	BMessenger target;
	status_t status = message->FindMessenger("target", &target);
	if (status == B_OK && target.IsValid()) {
		for (std::vector<BMessenger>::iterator it = fSubscribers.begin();
			it != fSubscribers.end(); ) {
			if (!it->IsValid() || *it == target)
				it = fSubscribers.erase(it);
			else
				++it;
		}
		if (add && fSubscribers.size() < kMaxNotificationSubscribers)
			fSubscribers.push_back(target);
	}

	if (message->IsSourceWaiting()) {
		BMessage reply(B_REPLY);
		reply.AddInt32("error", status);
		reply.AddBool("dnd", fHistory.IsDnd());
		reply.AddInt64("dnd_until", fHistory.DndUntil());
		reply.AddInt32("unread_count", (int32)fHistory.UnreadCount());
		reply.AddInt32("count", (int32)fHistory.Count());
		message->SendReply(&reply);
	}
}


void
NotificationServer::_NotifySubscribers()
{
	BMessage update(kNotificationStateChanged);
	update.AddBool("dnd", fHistory.IsDnd());
	update.AddInt64("dnd_until", fHistory.DndUntil());
	update.AddInt32("unread_count", (int32)fHistory.UnreadCount());
	update.AddInt32("count", (int32)fHistory.Count());

	for (std::vector<BMessenger>::iterator it = fSubscribers.begin();
		it != fSubscribers.end(); ) {
		if (!it->IsValid()
			|| it->SendMessage(&update, (BHandler*)NULL, 100000) != B_OK) {
			it = fSubscribers.erase(it);
		} else {
			++it;
		}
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
