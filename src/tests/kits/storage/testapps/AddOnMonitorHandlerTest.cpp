/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Tests the hooks AddOnMonitorHandler calls when add-ons are created,
	renamed, moved, touched and removed in two add-on directories, where
	"first" shadows "second".
*/


#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>

#include <Autolock.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Looper.h>
#include <Path.h>
#include <String.h>
#include <StringList.h>

#include <AddOnMonitorHandler.h>


static BString sBasePath;
static node_ref sFirstDirectory;
static node_ref sSecondDirectory;
static int sFailures = 0;


class RecordingHandler : public AddOnMonitorHandler {
public:
	virtual void AddOnCreated(const add_on_entry_info* info)
	{
		_Record("created", info);
	}

	virtual void AddOnEnabled(const add_on_entry_info* info)
	{
		_Record("enabled", info);
	}

	virtual void AddOnDisabled(const add_on_entry_info* info)
	{
		_Record("disabled", info);
	}

	virtual void AddOnRemoved(const add_on_entry_info* info)
	{
		_Record("removed", info);
	}

	/*!	Handles a late B_ENTRY_CREATED for an entry the handler knows
		already, as AddDirectory() can get for an entry created while it
		reads the directory; the looper must be locked.
	*/
	void LateEntryCreated(const char* path)
	{
		BEntry entry(path);
		node_ref nodeRef;
		entry_ref ref;
		if (entry.GetNodeRef(&nodeRef) != B_OK || entry.GetRef(&ref) != B_OK)
			return;
		EntryCreated(ref.name, ref.directory, ref.device, nodeRef.node);
	}

	//! Returns and clears the hooks called so far; the looper must be locked.
	BString TakeEvents()
	{
		BString events = fEvents.Join(", ");
		fEvents.MakeEmpty();
		return events;
	}

private:
	void _Record(const char* hook, const add_on_entry_info* info)
	{
		const char* directory = "?";
		if (info->dir_nref == sFirstDirectory)
			directory = "first";
		else if (info->dir_nref == sSecondDirectory)
			directory = "second";

		fEvents.Add(BString().SetToFormat("%s %s/%s", hook, directory,
			info->name));
	}

private:
	BStringList	fEvents;
};


static BLooper* sLooper;
static RecordingHandler* sHandler;


static BString
test_path(const char* subPath)
{
	BString path(sBasePath);
	path << '/' << subPath;
	return path;
}


static void
remove_recursively(BEntry& entry)
{
	if (entry.IsDirectory()) {
		BDirectory directory(&entry);
		BEntry child;
		while (directory.GetNextEntry(&child) == B_OK)
			remove_recursively(child);
	}
	entry.Remove();
}


/*!	Creates a file. Unless \a pending is true, its modification time is set
	to the past, so that the handler takes it right away.
*/
static void
create_file(const char* subPath, bool pending = false)
{
	BString path = test_path(subPath);
	BFile(path.String(), B_CREATE_FILE | B_READ_WRITE);
	if (!pending) {
		struct timeval times[2] = {{0, 0}, {0, 0}};
		gettimeofday(&times[0], NULL);
		times[0].tv_sec -= 60;
		times[1] = times[0];
		utimes(path.String(), times);
	}
}


static void
move_entry(const char* from, const char* to)
{
	rename(test_path(from).String(), test_path(to).String());
}


static void
touch(const char* subPath)
{
	struct timeval times[2] = {{0, 0}, {0, 0}};
	gettimeofday(&times[0], NULL);
	times[0].tv_sec -= 30;
	times[1] = times[0];
	utimes(test_path(subPath).String(), times);
}


static void
pulse()
{
	// let the node monitor notifications arrive first
	snooze(200000);
	sLooper->PostMessage(B_PULSE, sHandler);
}


/*!	Waits for the notifications and the pulses to be handled, and compares
	the hooks that were called with \a expected.
*/
static void
expect(const char* step, const char* expected)
{
	snooze(300000);
	BAutolock _(sLooper);
	BString events = sHandler->TakeEvents();
	bool ok = events == expected;
	printf("  %s: %s\n", step, ok ? "ok" : "FAILED");
	if (!ok) {
		printf("    expected: %s\n    got:      %s\n", expected,
			events.String());
		sFailures++;
	}
}


static void
start(const char* name)
{
	printf("%s\n", name);

	BEntry entry(sBasePath);
	if (entry.Exists())
		remove_recursively(entry);
	create_directory(test_path("first").String(), 0755);
	create_directory(test_path("second").String(), 0755);
	create_directory(test_path("outside").String(), 0755);

	BDirectory(test_path("first").String()).GetNodeRef(&sFirstDirectory);
	BDirectory(test_path("second").String()).GetNodeRef(&sSecondDirectory);

	sLooper = new BLooper("add-on monitor test");
	sHandler = new RecordingHandler;
	sLooper->AddHandler(sHandler);
	sLooper->Run();
}


static void
add_directories()
{
	sHandler->AddDirectory(&sFirstDirectory, true);
	sHandler->AddDirectory(&sSecondDirectory, true);
}


static void
stop()
{
	sLooper->Lock();
	sLooper->RemoveHandler(sHandler);
	delete sHandler;
	sLooper->Quit();
}


static void
test_rename_pending()
{
	start("rename_pending");
	add_directories();

	// a new add-on is pending until it is a second old
	create_file("first/addon.tmp", true);
	move_entry("first/addon.tmp", "first/addon");
	expect("renamed while pending", "");

	snooze(1100000);
	pulse();
	expect("taken under its new name",
		"created first/addon, enabled first/addon");

	// moved out while pending: nothing to report, ever
	create_file("first/gone", true);
	move_entry("first/gone", "outside/gone");
	snooze(1100000);
	pulse();
	expect("moved out while pending", "");

	stop();
}


static void
test_rename_pending_after_pulse()
{
	start("rename_pending_after_pulse");
	add_directories();

	create_file("first/addon.tmp", true);
	expect("created", "");

	// a pulse that is handled before the rename notification no longer
	// finds the old name
	sLooper->Lock();
	sLooper->PostMessage(B_PULSE, sHandler);
	move_entry("first/addon.tmp", "first/addon");
	sLooper->Unlock();
	expect("renamed after a pulse was queued", "");

	snooze(1100000);
	pulse();
	expect("taken under its new name",
		"created first/addon, enabled first/addon");

	stop();
}


static void
test_move_out_pending_and_known()
{
	start("move_out_pending_and_known");
	create_file("first/addon");
	add_directories();
	expect("setup", "created first/addon, enabled first/addon");

	sLooper->Lock();
	sHandler->LateEntryCreated(test_path("first/addon").String());
	move_entry("first/addon", "outside/addon");
	sLooper->Unlock();
	expect("known add-on moved out", "disabled first/addon, "
		"removed first/addon");

	snooze(1100000);
	pulse();
	expect("nothing left pending", "");

	stop();
}


static void
test_move_out()
{
	start("move_out");
	create_file("first/addon");
	create_file("second/addon");
	add_directories();
	expect("setup", "created first/addon, enabled first/addon, "
		"created second/addon");

	move_entry("second/addon", "outside/addon2");
	expect("shadowed add-on moved out", "removed second/addon");

	create_file("second/addon");
	pulse();
	expect("shadowed add-on again", "created second/addon");

	move_entry("first/addon", "outside/addon1");
	expect("enabled add-on moved out", "disabled first/addon, "
		"removed first/addon, enabled second/addon");

	stop();
}


static void
test_move_in_shadowed()
{
	start("move_in_shadowed");
	create_file("first/addon");
	add_directories();
	expect("setup", "created first/addon, enabled first/addon");

	create_file("outside/addon");
	move_entry("outside/addon", "second/addon");
	expect("shadowed add-on moved in", "created second/addon");

	BEntry(test_path("first/addon").String()).Remove();
	expect("shadowing add-on removed", "disabled first/addon, "
		"removed first/addon, enabled second/addon");

	stop();
}


static void
test_touch_shadowed()
{
	start("touch_shadowed");
	create_file("first/addon");
	create_file("second/addon");
	add_directories();
	expect("setup", "created first/addon, enabled first/addon, "
		"created second/addon");

	touch("second/addon");
	expect("shadowed add-on touched", "removed second/addon, "
		"created second/addon");

	touch("first/addon");
	expect("enabled add-on touched", "disabled first/addon, "
		"removed first/addon, created first/addon, enabled first/addon");

	stop();
}


static void
remove_leaf_directories(const char* leaf)
{
	const directory_which directories[] = {
		B_USER_NONPACKAGED_ADDONS_DIRECTORY,
		B_SYSTEM_NONPACKAGED_ADDONS_DIRECTORY,
	};
	for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]);
			i++) {
		BPath path;
		if (find_directory(directories[i], &path) != B_OK
			|| path.Append(leaf) != B_OK) {
			continue;
		}
		BEntry entry(path.Path());
		if (entry.Exists())
			remove_recursively(entry);
	}
}


static void
test_missing_folder()
{
	start("missing_folder");

	const char* leaf = "add-on-monitor-test";
	remove_leaf_directories(leaf);
	sHandler->AddAddOnDirectories(leaf);

	BPath path;
	find_directory(B_USER_NONPACKAGED_ADDONS_DIRECTORY, &path);
	path.Append(leaf);
	path.Append("addon");
	BFile(path.Path(), B_CREATE_FILE | B_READ_WRITE);
	struct timeval times[2] = {{0, 0}, {0, 0}};
	gettimeofday(&times[0], NULL);
	times[0].tv_sec -= 60;
	times[1] = times[0];
	utimes(path.Path(), times);

	pulse();
	expect("add-on in a folder that did not exist",
		"created ?/addon, enabled ?/addon");

	stop();
	remove_leaf_directories(leaf);
}


int
main()
{
	BPath path;
	if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &path) != B_OK
		|| path.Append("add-on-monitor-test") != B_OK) {
		printf("no temporary directory\n");
		return 1;
	}
	sBasePath = path.Path();

	test_rename_pending();
	test_rename_pending_after_pulse();
	test_move_out_pending_and_known();
	test_move_out();
	test_move_in_shadowed();
	test_touch_shadowed();
	test_missing_folder();

	BEntry entry(sBasePath);
	remove_recursively(entry);

	if (sFailures != 0) {
		printf("%d CHECK(S) FAILED\n", sFailures);
		return 1;
	}
	printf("ALL CHECKS PASSED\n");
	return 0;
}
