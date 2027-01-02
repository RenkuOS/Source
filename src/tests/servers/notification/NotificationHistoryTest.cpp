/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Host- and target-runnable C++98 unit tests for notification_server's
 * bounded history ring buffer, message-ID deduplication, per-app group
 * dismissal, unread tracking, Do Not Disturb state, and live IPC round-trip.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef NOTIFICATION_HISTORY_HOST_TEST
#include <stdint.h>
typedef int32_t int32;
typedef int64_t int64;
#else
#include <Application.h>
#include <Message.h>
#include <Messenger.h>
#include <Notification.h>
#include <Notifications.h>
#include <SupportDefs.h>
#endif

#include "NotificationHistory.h"

static int sFailures = 0;

#define CHECK(cond, msg) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL (%s:%d): %s\n", __FILE__, __LINE__, msg); \
		++sFailures; \
	} \
} while (0)


static NotificationHistoryEntry
make_entry(const char* group, const char* title, const char* content,
	const char* sig, const char* msgID, int64 ts)
{
	NotificationHistoryEntry e;
	e.timestamp = ts;
	e.type = 0;
	e.group = group != NULL ? group : "";
	e.title = title != NULL ? title : "";
	e.content = content != NULL ? content : "";
	e.sourceSignature = sig != NULL ? sig : "";
	e.sourceName = group != NULL ? group : "";
	e.messageID = msgID != NULL ? msgID : "";
	e.onClickApp = sig != NULL ? sig : "";
	e.read = false;
	return e;
}


static void
test_ring_buffer_ordering_and_eviction()
{
	NotificationHistoryStore store(3);
	CHECK(store.Count() == 0, "empty store has count 0");
	CHECK(store.UnreadCount() == 0, "empty store has unread 0");
	CHECK(!store.IsDnd(), "DND defaults to false");

	int64 id1 = store.Record(make_entry("Mail", "One", "Body 1", "app/mail", "", 100));
	int64 id2 = store.Record(make_entry("Tracker", "Two", "Body 2", "app/trak", "", 200));
	int64 id3 = store.Record(make_entry("Mail", "Three", "Body 3", "app/mail", "", 300));
	CHECK(id1 > 0 && id2 > id1 && id3 > id2, "IDs are strictly monotonic");
	CHECK(store.Count() == 3, "count is 3");
	CHECK(store.UnreadCount() == 3, "unread is 3");
	CHECK(store.EntryAt(0)->id == id3, "newest entry is at index 0");
	CHECK(store.EntryAt(2)->id == id1, "oldest entry is at index 2");

	// 4th entry evicts oldest (id1)
	int64 id4 = store.Record(make_entry("System", "Four", "Body 4", "app/sys", "", 400));
	CHECK(store.Count() == 3, "ring buffer enforces capacity cap");
	CHECK(store.EntryAt(0)->id == id4, "newest entry id4 at front");
	CHECK(store.EntryAt(2)->id == id2, "oldest evicted, id2 now last");
}


static void
test_message_id_deduplication_and_group_normalization()
{
	NotificationHistoryStore store(10);

	// Updating same messageID updates in place and moves to newest without duplicating
	int64 p1 = store.Record(make_entry("Downloads", "ISO", "10%", "app/web", "dl-1", 100));
	store.Record(make_entry("Mail", "Hello", "World", "app/mail", "", 150));
	int64 p2 = store.Record(make_entry("Downloads", "ISO", "90%", "app/web", "dl-1", 200));

	CHECK(p1 == p2, "duplicate messageID preserves original ID");
	CHECK(store.Count() == 2, "duplicate messageID does not add duplicate row");
	CHECK(store.EntryAt(0)->id == p1, "updated messageID moves to front");
	CHECK(store.EntryAt(0)->content == "90%", "content updated in place");

	// Empty group falls back to sourceName -> sourceSignature -> System
	NotificationHistoryEntry noGroup;
	noGroup.timestamp = 300;
	noGroup.title = "Alert";
	noGroup.sourceSignature = "application/x-test";
	store.Record(noGroup);
	CHECK(store.EntryAt(0)->group == "application/x-test",
		"empty group falls back to sourceSignature");

	NotificationHistoryEntry bare;
	bare.timestamp = 310;
	bare.title = "Bare";
	store.Record(bare);
	CHECK(store.EntryAt(0)->group == "System",
		"completely empty source falls back to System");
}


static void
test_dismiss_mark_read_clear_and_dnd()
{
	NotificationHistoryStore store(10);
	int64 a = store.Record(make_entry("Mail", "M1", "B1", "app/mail", "", 100));
	int64 b = store.Record(make_entry("Tracker", "T1", "B2", "app/trak", "", 200));
	store.Record(make_entry("Mail", "M2", "B3", "app/mail", "", 300));

	CHECK(store.UnreadCount() == 3, "3 unread before mark-read");
	store.MarkAllRead();
	CHECK(store.UnreadCount() == 0, "0 unread after MarkAllRead");

	// Dismiss by ID
	CHECK(store.DismissByID(b), "DismissByID removes existing item");
	CHECK(!store.DismissByID(b), "DismissByID returns false on missing item");
	CHECK(store.Count() == 2, "count decremented to 2");

	// Dismiss by group
	size_t removed = store.DismissByGroup("Mail");
	CHECK(removed == 2, "DismissByGroup removes both Mail items");
	CHECK(store.Count() == 0, "store empty after group dismissal");

	// Restore + monotonic NextID + DND toggle + Clear
	store.SetDnd(true);
	CHECK(store.IsDnd(), "DND enabled");

	NotificationHistoryEntry restored = make_entry("Net", "Up", "Connected", "app/net", "", 500);
	restored.id = 42;
	restored.read = true;
	store.RestoreEntry(restored);
	CHECK(store.Count() == 1, "RestoreEntry inserts persisted entry");
	CHECK(store.UnreadCount() == 0, "restored read entry stays read");
	int64 afterRestore = store.Record(make_entry("Net", "Down", "Lost", "app/net", "", 600));
	CHECK(afterRestore > 42, "NextID advances past restored max ID");
	CHECK(store.UnreadCount() == 1, "new entry increments unread count");

	store.Clear();
	CHECK(store.Count() == 0 && store.UnreadCount() == 0, "Clear empties store");
	CHECK(store.IsDnd(), "Clear preserves DND setting");
	(void)a;
}


static void
test_timed_dnd_and_per_app_muting()
{
	NotificationHistoryStore store(10);

	// Indefinite DND stays active regardless of wall clock
	store.SetDnd(true, 0);
	CHECK(store.IsDnd() && store.DndUntil() == 0, "indefinite DND has dnd_until=0");
	CHECK(store.IsDndAt(99999999), "indefinite DND active at future timestamp");
	CHECK(!store.ExpireDndIfNeeded(99999999), "indefinite DND does not expire");

	// Timed DND expires cleanly at/after deadline
	store.SetDnd(true, 5000);
	CHECK(store.DndUntil() == 5000, "timed DND records deadline");
	CHECK(store.IsDndAt(4999), "timed DND active before deadline");
	CHECK(!store.ExpireDndIfNeeded(4999), "timed DND does not expire early");
	CHECK(!store.IsDndAt(5000), "timed DND inactive at deadline");
	CHECK(store.ExpireDndIfNeeded(5000), "ExpireDndIfNeeded transitions state once");
	CHECK(!store.IsDnd() && store.DndUntil() == 0, "expired DND resets state and deadline");
	CHECK(!store.ExpireDndIfNeeded(6000), "second ExpireDndIfNeeded is a no-op");

	// Turning DND off clears any pending deadline
	store.SetDnd(true, 9000);
	store.SetDnd(false, 9000);
	CHECK(!store.IsDnd() && store.DndUntil() == 0, "SetDnd(false) clears deadline");

	// Per-app muting matches either sourceSignature or normalized group,
	// falling back to "System" when both are empty.
	bool changed = false;
	CHECK(!store.IsMuted("app/pkg", "Package daemon"), "unmuted by default");
	CHECK(store.SetMuted("app/pkg", true, &changed) && changed,
		"muting new app returns ok+changed");
	CHECK(store.SetMuted("app/pkg", true, &changed) && !changed,
		"muting already-muted app returns ok+unchanged");
	CHECK(store.IsMuted("app/pkg", "Other"), "matches muted sourceSignature");
	CHECK(store.ShouldSuppressDelivery(100, "app/pkg", "Other"),
		"muted app suppresses popup/beep delivery even when DND is off");
	CHECK(!store.ShouldSuppressDelivery(100, "app/other", "Other"),
		"unmuted app delivers normally when DND is off");
	CHECK(store.SetMuted("Package daemon", true, &changed) && changed,
		"muting group returns ok+changed");
	CHECK(store.IsMuted("", "Package daemon"), "matches muted group");
	CHECK(store.MutedApps().size() == 2, "tracks both muted keys");

	// Empty or overly long keys fail cleanly; capacity cap rejects extras
	CHECK(!store.SetMuted("", true, &changed) && !changed,
		"empty key rejected");
	CHECK(!store.SetMuted(std::string(kMaxMutedAppKeyLength + 1, 'a'), true,
		&changed) && !changed, "oversized key rejected");
	CHECK(store.SetMuted("System", true, &changed) && changed,
		"muting System succeeds");
	CHECK(store.IsMuted("", ""), "anonymous notification matches System mute");
	CHECK(store.SetMuted("System", false, &changed) && changed,
		"unmuting System succeeds");

	// Record() normalizes empty group onto outRecorded so delivery suppression
	// and group-based muting agree on the resolved key.
	NotificationHistoryEntry emptyGroupRaw;
	emptyGroupRaw.timestamp = 101;
	emptyGroupRaw.title = "Battery";
	emptyGroupRaw.content = "Low";
	emptyGroupRaw.sourceSignature = "app/powerstatus";
	emptyGroupRaw.sourceName = "PowerStatus";
	NotificationHistoryEntry emptyGroupRecorded;
	store.Record(emptyGroupRaw, &emptyGroupRecorded);
	CHECK(emptyGroupRecorded.group == "PowerStatus",
		"Record fills outRecorded.group when source group is empty");
	CHECK(store.SetMuted("PowerStatus", true, &changed) && changed,
		"muting normalized group succeeds");
	CHECK(store.ShouldSuppressDelivery(101, emptyGroupRecorded.sourceSignature,
			emptyGroupRecorded.group),
		"delivery checks match normalized group returned by Record()");
	CHECK(store.SetMuted("PowerStatus", false, &changed) && changed,
		"unmuting normalized group succeeds");

	// Clear() preserves muted apps
	store.Record(make_entry("Mail", "M1", "Body", "app/mail", "", 100));
	store.Clear();
	CHECK(store.MutedApps().size() == 2, "Clear preserves muted apps");

	// Unmuting restores delivery
	CHECK(store.SetMuted("app/pkg", false, &changed) && changed,
		"unmuting returns ok+changed");
	CHECK(!store.IsMuted("app/pkg", "Other"), "unmuted app allowed again");
	CHECK(store.SetMuted("app/pkg", false, &changed) && !changed,
		"double unmute returns ok+unchanged");
	CHECK(store.SetMuted("Package daemon", false, &changed) && changed,
		"unmuting group cleans store");

	// Fill up to kMaxMutedNotificationApps and verify overflow fails cleanly
	for (size_t i = 0; i < kMaxMutedNotificationApps; ++i) {
		char buf[32];
		snprintf(buf, sizeof(buf), "app/%u", (unsigned)i);
		CHECK(store.SetMuted(buf, true, &changed), "fill muted cap");
	}
	CHECK(!store.SetMuted("app/overflow", true, &changed) && !changed,
		"overflow above kMaxMutedNotificationApps fails cleanly");
}


#ifndef NOTIFICATION_HISTORY_HOST_TEST
static void
test_live_notification_server_ipc()
{
	BApplication app("application/x-vnd.Renku-NotificationHistoryTest");
	BMessenger server(kNotificationServerSignature);
	if (!server.IsValid()) {
		fprintf(stderr, "SKIP live IPC test: notification_server not running\n");
		return;
	}

	// Snapshot original DND state
	BMessage getDnd(kNotificationGetDnd);
	BMessage dndReply;
	if (server.SendMessage(&getDnd, &dndReply, 2000000, 2000000) != B_OK) {
		fprintf(stderr, "SKIP live IPC test: notification_server did not reply\n");
		return;
	}
	bool origDnd = false;
	dndReply.FindBool("dnd", &origDnd);

	// Enable DND so test notification is suppressed visually but still recorded
	BMessage setDnd(kNotificationSetDnd);
	setDnd.AddBool("dnd", true);
	BMessage reply;
	CHECK(server.SendMessage(&setDnd, &reply, 2000000, 2000000) == B_OK,
		"live SetDnd(true) replies B_OK");

	// Send a test notification while DND is active
	BNotification notif(B_INFORMATION_NOTIFICATION);
	notif.SetGroup("RenkuTest");
	notif.SetTitle("History Test");
	notif.SetContent("Recorded under DND");
	notif.SetMessageID("renku-history-test-1");
	CHECK(notif.Send() == B_OK, "BNotification::Send succeeds under DND");

	// Query history and verify entry is recorded & DND is true
	BMessage getHist(kNotificationGetHistory);
	BMessage histReply;
	CHECK(server.SendMessage(&getHist, &histReply, 2000000, 2000000) == B_OK,
		"live GetHistory replies B_OK");
	bool curDnd = false;
	CHECK(histReply.FindBool("dnd", &curDnd) == B_OK && curDnd,
		"GetHistory reports dnd=true");

	int64 foundID = -1;
	BMessage entryMsg;
	for (int32 i = 0; histReply.FindMessage("entry", i, &entryMsg) == B_OK; ++i) {
		const char* mid = NULL;
		if (entryMsg.FindString("message_id", &mid) == B_OK
			&& strcmp(mid, "renku-history-test-1") == 0) {
			entryMsg.FindInt64("id", &foundID);
			break;
		}
	}
	CHECK(foundID > 0, "DND-suppressed notification recorded in persistent history");

	// Mark read & dismiss our test entry cleanly
	BMessage markRead(kNotificationMarkRead);
	server.SendMessage(&markRead, &reply, 2000000, 2000000);

	if (foundID > 0) {
		BMessage dismiss(kNotificationDismissEntry);
		dismiss.AddInt64("id", foundID);
		BMessage disReply;
		CHECK(server.SendMessage(&dismiss, &disReply, 2000000, 2000000) == B_OK,
			"DismissByID succeeds for test entry");
	}

	// Restore original DND
	BMessage restoreDnd(kNotificationSetDnd);
	restoreDnd.AddBool("dnd", origDnd);
	server.SendMessage(&restoreDnd, &reply, 2000000, 2000000);

	// Verify muted app notifications are recorded in history (visual delivery
	// suppressed, not silently dropped) even when DND is off
	if (origDnd) {
		BMessage tempOff(kNotificationSetDnd);
		tempOff.AddBool("dnd", false);
		server.SendMessage(&tempOff, &reply, 2000000, 2000000);
	}

	BMessage muteMsg(kNotificationSetAppMuted);
	muteMsg.AddString("app", "RenkuMutedLiveTest");
	muteMsg.AddBool("muted", true);
	CHECK(server.SendMessage(&muteMsg, &reply, 2000000, 2000000) == B_OK,
		"live SetAppMuted(true) replies B_OK");

	BNotification mutedNotif(B_INFORMATION_NOTIFICATION);
	mutedNotif.SetGroup("RenkuMutedLiveTest");
	mutedNotif.SetTitle("Muted History Test");
	mutedNotif.SetContent("Recorded while app muted");
	mutedNotif.SetMessageID("renku-muted-history-test-1");
	CHECK(mutedNotif.Send() == B_OK, "BNotification::Send succeeds while muted");

	BMessage mutedHistReply;
	CHECK(server.SendMessage(&getHist, &mutedHistReply, 2000000, 2000000) == B_OK,
		"live GetHistory after muted send replies B_OK");
	int64 mutedID = -1;
	for (int32 i = 0; mutedHistReply.FindMessage("entry", i, &entryMsg) == B_OK; ++i) {
		const char* mid = NULL;
		if (entryMsg.FindString("message_id", &mid) == B_OK
			&& strcmp(mid, "renku-muted-history-test-1") == 0) {
			entryMsg.FindInt64("id", &mutedID);
			break;
		}
	}
	CHECK(mutedID > 0, "muted-app notification recorded in persistent history");

	if (mutedID > 0) {
		BMessage dismissMuted(kNotificationDismissEntry);
		dismissMuted.AddInt64("id", mutedID);
		server.SendMessage(&dismissMuted, &reply, 2000000, 2000000);
	}
	BMessage unmuteMsg(kNotificationSetAppMuted);
	unmuteMsg.AddString("app", "RenkuMutedLiveTest");
	unmuteMsg.AddBool("muted", false);
	server.SendMessage(&unmuteMsg, &reply, 2000000, 2000000);
	if (origDnd) {
		server.SendMessage(&restoreDnd, &reply, 2000000, 2000000);
	}
}
#endif


int
main(int argc, char** argv)
{
	test_ring_buffer_ordering_and_eviction();
	test_message_id_deduplication_and_group_normalization();
	test_dismiss_mark_read_clear_and_dnd();
	test_timed_dnd_and_per_app_muting();

#ifndef NOTIFICATION_HISTORY_HOST_TEST
	if (argc > 1 && strcmp(argv[1], "--live") == 0)
		test_live_notification_server_ipc();
#else
	(void)argc;
	(void)argv;
#endif

	if (sFailures != 0) {
		fprintf(stderr, "NotificationHistoryTest: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("NotificationHistoryTest: ALL PASSED\n");
	return 0;
}
