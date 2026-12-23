/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Haiku ticket #20306: CharacterMap's context menu offers Alt-C to copy the
	character under the mouse, but the key went to the focused filter text
	control, which copied its own (empty) selection instead.

	The test launches CharacterMap (the given binary, or the installed one),
	puts the mouse over the character grid, and sends Alt-C and Shift-Alt-C
	key presses to the window's focus view. Alt-C must copy the same single
	character that Shift-Alt-C copies as an escaped byte string.
	Run on a test desktop. The test moves the pointer and uses the clipboard.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Application.h>
#include <Clipboard.h>
#include <Entry.h>
#include <InterfaceDefs.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>
#include <WindowScreen.h>

#include <MessengerPrivate.h>
#include <TokenSpace.h>


static const char* kCharacterMapSignature
	= "application/x-vnd.Haiku-CharacterMap";


static status_t
send_to_window(BMessenger& app, BMessage& message, BMessage* reply = NULL)
{
	message.AddSpecifier("Window", (int32)0);
	BMessage dummy;
	return app.SendMessage(&message, reply != NULL ? reply : &dummy, 2000000,
		2000000);
}


static void
set_clipboard(const char* text)
{
	if (!be_clipboard->Lock())
		return;
	be_clipboard->Clear();
	be_clipboard->Data()->AddData("text/plain", B_MIME_TYPE, text,
		strlen(text));
	be_clipboard->Commit();
	be_clipboard->Unlock();
}


static BString
get_clipboard()
{
	BString text;
	if (!be_clipboard->Lock())
		return text;
	const char* data;
	ssize_t size;
	if (be_clipboard->Data()->FindData("text/plain", B_MIME_TYPE,
			(const void**)&data, &size) == B_OK) {
		text.SetTo(data, size);
	}
	be_clipboard->Unlock();
	return text;
}


/*!	Returns a messenger to the preferred handler (the focus view) of the
	first window, the way the app_server sends key presses.
*/
static BMessenger
focus_messenger(BMessenger& app)
{
	BMessenger focus;
	BMessage getMessenger(B_GET_PROPERTY);
	getMessenger.AddSpecifier("Messenger");
	BMessage reply;
	BMessenger window;
	if (send_to_window(app, getMessenger, &reply) != B_OK
		|| reply.FindMessenger("result", &window) != B_OK) {
		return focus;
	}

	BMessenger::Private windowPrivate(window);
	BMessenger::Private(focus).SetTo(windowPrivate.Team(),
		windowPrivate.Port(), B_PREFERRED_TOKEN);
	return focus;
}


static void
press_c(BMessenger& focus, uint32 modifiers)
{
	const char* bytes = (modifiers & B_SHIFT_KEY) != 0 ? "C" : "c";
	BMessage keyDown(B_KEY_DOWN);
	keyDown.AddInt64("when", system_time());
	keyDown.AddInt32("modifiers", modifiers);
	keyDown.AddInt32("key", 0x4e);
		// the C key
	keyDown.AddInt32("raw_char", 'c');
	keyDown.AddString("bytes", bytes);
	keyDown.AddInt8("byte", bytes[0]);
	uint32 count = be_clipboard->SystemCount();
	if (focus.SendMessage(&keyDown, (BHandler*)NULL, 2000000) != B_OK)
		return;
	bigtime_t deadline = system_time() + 2000000;
	while (be_clipboard->SystemCount() == count && system_time() < deadline)
		snooze(10000);
}


/*!	Turns "\xe2\x82\xac" into the bytes it stands for. */
static BString
unescape(const BString& escaped)
{
	BString result;
	const char* text = escaped.String();
	while (text[0] == '\\' && text[1] == 'x' && text[2] != '\0'
		&& text[3] != '\0') {
		char hex[3] = { text[2], text[3], '\0' };
		char byte = (char)strtol(hex, NULL, 16);
		result.Append(&byte, 1);
		text += 4;
	}
	if (text[0] != '\0')
		return "";
	return result;
}


static int sFailures = 0;
static int sChecks = 0;


static void
check(bool ok, const char* what)
{
	sChecks++;
	if (ok)
		printf("PASS: %s\n", what);
	else {
		printf("FAIL: %s\n", what);
		sFailures++;
	}
}


int
main(int argc, char** argv)
{
	const char* path = argc > 1 ? argv[1] : "/boot/system/apps/CharacterMap";

	BApplication app("application/x-vnd.RenkuOS-CharacterMapCopyTest");

	if (be_roster->IsRunning(kCharacterMapSignature)) {
		fprintf(stderr, "CharacterMap is already running, quit it first\n");
		return 2;
	}

	entry_ref ref;
	if (get_ref_for_path(path, &ref) != B_OK) {
		fprintf(stderr, "no CharacterMap binary at %s\n", path);
		return 2;
	}

	team_id team;
	status_t status = be_roster->Launch(&ref, (BMessage*)NULL, &team);
	if (status != B_OK) {
		fprintf(stderr, "could not launch %s: %s\n", path, strerror(status));
		return 2;
	}
	BMessenger characterMap;
	BRect frame;
	bigtime_t deadline = system_time() + 10000000;
	do {
		characterMap = BMessenger(NULL, team);
		BMessage getFrame(B_GET_PROPERTY);
		getFrame.AddSpecifier("Frame");
		BMessage reply;
		if (send_to_window(characterMap, getFrame, &reply) == B_OK
			&& reply.FindRect("result", &frame) == B_OK && frame.IsValid()) {
			break;
		}
		snooze(20000);
	} while (system_time() < deadline);
	if (!frame.IsValid()) {
		fprintf(stderr, "could not get the window frame\n");
		characterMap.SendMessage(B_QUIT_REQUESTED);
		return 2;
	}

	BMessage activate(B_SET_PROPERTY);
	activate.AddSpecifier("Active");
	activate.AddBool("data", true);
	send_to_window(characterMap, activate);

	// the character grid fills the right part of the window
	int32 x = (int32)(frame.left + frame.Width() * 0.65);
	int32 y = (int32)(frame.top + frame.Height() * 0.45);
	set_mouse_position(x - 3, y - 3);
	snooze(200000);
	set_mouse_position(x, y);
	snooze(500000);

	BMessenger focus = focus_messenger(characterMap);
	if (!focus.IsValid()) {
		fprintf(stderr, "could not get a messenger to the window\n");
		characterMap.SendMessage(B_QUIT_REQUESTED);
		return 2;
	}

	if (!be_clipboard->Lock()) {
		characterMap.SendMessage(B_QUIT_REQUESTED);
		return 2;
	}
	BMessage savedClipboard(*be_clipboard->Data());
	be_clipboard->Unlock();

	set_clipboard("sentinel");
	press_c(focus, B_COMMAND_KEY | B_LEFT_COMMAND_KEY);
	BString character = get_clipboard();

	set_clipboard("sentinel");
	press_c(focus,
		B_COMMAND_KEY | B_LEFT_COMMAND_KEY | B_SHIFT_KEY | B_LEFT_SHIFT_KEY);
	BString escaped = get_clipboard();

	if (be_clipboard->Lock()) {
		*be_clipboard->Data() = savedClipboard;
		be_clipboard->Commit();
		be_clipboard->Unlock();
	}

	characterMap.SendMessage(B_QUIT_REQUESTED);

	printf("Alt-C copied \"%s\", Shift-Alt-C copied \"%s\"\n",
		character.String(), escaped.String());

	check(escaped != "sentinel" && escaped.StartsWith("\\x"),
		"Shift-Alt-C copies the character as an escaped byte string");
	check(character != "sentinel" && character.CountChars() == 1,
		"Alt-C copies a single character");
	check(character.Length() > 0 && character == unescape(escaped),
		"Alt-C copies the character that Shift-Alt-C copies");

	if (sFailures > 0) {
		printf("%d of %d checks failed\n", sFailures, sChecks);
		return 1;
	}
	printf("all %d checks passed\n", sChecks);
	return 0;
}
