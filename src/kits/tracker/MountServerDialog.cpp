/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "MountServerDialog.h"

#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <Catalog.h>
#include <Directory.h>
#include <Entry.h>
#include <LayoutBuilder.h>
#include <Locale.h>
#include <Messenger.h>
#include <Path.h>
#include <TextControl.h>

#include <fs_volume.h>

#include <OS.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "MountServerDialog"


static const uint32 kMsgMountServerNow = 'msmn';
static const uint32 kMsgUpdateMountPoint = 'msup';
static const uint32 kMsgMountPointEdited = 'mped';
static const uint32 kMsgMountDone = 'mdon';


namespace BPrivate {

MountServerDialog::MountServerDialog()
	:
	BWindow(BRect(0, 0, 380, 0), B_TRANSLATE("Connect to server"),
		B_TITLED_WINDOW, B_NOT_ZOOMABLE | B_NOT_RESIZABLE
			| B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fMountPointAuto(true)
{
	fServer = new BTextControl(B_TRANSLATE("Server:"), NULL,
		new BMessage(kMsgUpdateMountPoint));
	fServer->SetModificationMessage(new BMessage(kMsgUpdateMountPoint));

	fShare = new BTextControl(B_TRANSLATE("Share:"), NULL,
		new BMessage(kMsgUpdateMountPoint));
	fShare->SetModificationMessage(new BMessage(kMsgUpdateMountPoint));

	fUser = new BTextControl(B_TRANSLATE("User:"), NULL, NULL);
	fPassword = new BTextControl(B_TRANSLATE("Password:"), NULL, NULL);
	fPassword->TextView()->HideTyping(true);

	fMountPoint = new BTextControl(B_TRANSLATE("Mount point:"), NULL, NULL);
	fMountPoint->SetModificationMessage(new BMessage(kMsgMountPointEdited));

	fMountButton = new BButton(B_TRANSLATE("Mount"),
		new BMessage(kMsgMountServerNow));
	fMountButton->MakeDefault(true);
	BButton* cancelButton = new BButton(B_TRANSLATE("Cancel"),
		new BMessage(B_QUIT_REQUESTED));

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.SetInsets(B_USE_WINDOW_INSETS)
		.AddGrid(B_USE_SMALL_SPACING, B_USE_SMALL_SPACING)
			.Add(fServer->CreateLabelLayoutItem(), 0, 0)
			.Add(fServer->CreateTextViewLayoutItem(), 1, 0)
			.Add(fShare->CreateLabelLayoutItem(), 0, 1)
			.Add(fShare->CreateTextViewLayoutItem(), 1, 1)
			.Add(fUser->CreateLabelLayoutItem(), 0, 2)
			.Add(fUser->CreateTextViewLayoutItem(), 1, 2)
			.Add(fPassword->CreateLabelLayoutItem(), 0, 3)
			.Add(fPassword->CreateTextViewLayoutItem(), 1, 3)
			.Add(fMountPoint->CreateLabelLayoutItem(), 0, 4)
			.Add(fMountPoint->CreateTextViewLayoutItem(), 1, 4)
		.End()
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(cancelButton)
			.Add(fMountButton)
		.End()
	.End();

	fServer->MakeFocus(true);
	CenterOnScreen();
}


void
MountServerDialog::_UpdateMountPoint()
{
	// auto-fill tracks the share name only until the user types into
	// the mount point field themselves; once they do, their value wins.
	// What the fill writes is remembered in fLastAutoFill because
	// SetText() notifies asynchronously: the modification message cannot
	// be suppressed for programmatic edits, but the typed ones are told
	// from it by content in the message handler.
	if (!fMountPointAuto)
		return;

	BString share = fShare->Text();
	if (share.Length() == 0) {
		fMountPoint->SetText("");
		fLastAutoFill = "";
		return;
	}

	// strip leading slashes/backslashes from the share name to
	// derive the default mount point
	const char* name = share.String();
	while (*name == '/' || *name == '\\')
		name++;

	BString path;
	path.SetToFormat("/boot/home/%s", name);
	fMountPoint->SetText(path.String());
	fLastAutoFill = path;
}


/*!	Overwrites a BString's contents before it is freed. The mount
	parameters carry the password in clear, and the copies in the
	dialog's BStrings would otherwise sit in freed heap until the
	allocator reuses them.
*/
static void
wipe_string(BString& string)
{
	int32 length = string.Length();
	if (length == 0)
		return;
	// LockBuffer(length) never resizes: the allocation already holds
	// length bytes plus the terminator. Locking for length + 1 would
	// demand one more, and a reallocating resize can move the buffer -
	// the copy would get wiped while the original leaks unwiped
	char* buffer = string.LockBuffer(length);
	if (buffer == NULL)
		return;
	memset(buffer, 0, length + 1);
	string.UnlockBuffer(0);
}


/*!	Escapes one mount-parameter value for the smbfs parser: a backslash
	quotes the next character literally, so commas and backslashes in
	passwords or share names survive the comma-separated format instead
	of splitting into injected keys.
*/
static size_t
escaped_length(const char* value)
{
	size_t length = 0;
	for (const char* p = value; *p != '\0'; p++)
		length += (*p == '\\' || *p == ',') ? 2 : 1;
	return length;
}


/*!	Copies value escaped for the parameter format into out, returning
	the position after the last byte written.
*/
static char*
escape_copy(char* out, const char* value)
{
	for (const char* p = value; *p != '\0'; p++) {
		if (*p == '\\' || *p == ',')
			*out++ = '\\';
		*out++ = *p;
	}
	return out;
}


/*!	Everything the worker thread needs, copied out of the window so the
	dialog can close while the mount is still in flight. The thread
	never touches the window itself, only the messenger - which simply
	fails if the window is already gone.
*/
struct MountJob {
	BMessenger	messenger;
	BString		mountPoint;
	BString		fileSystem;
	char*		parameters;
		// malloc'd so it can be wiped before it is freed: it carries
		// the password in clear
	bool		createdDirectory;
};


static int32
mount_worker(void* data)
{
	MountJob* job = (MountJob*)data;
	dev_t volume = fs_mount_volume(job->mountPoint.String(), NULL,
		job->fileSystem.String(), 0, job->parameters);

	memset(job->parameters, 0, strlen(job->parameters) + 1);
	free(job->parameters);

	if (volume >= B_OK) {
		// tell Tracker to open the new mount, as if the user had opened
		// the mount point folder themselves
		BMessage message(B_REFS_RECEIVED);
		BEntry entry(job->mountPoint.String());
		entry_ref ref;
		if (entry.GetRef(&ref) == B_OK)
			message.AddRef("refs", &ref);
		be_app->PostMessage(&message);
	} else if (job->createdDirectory) {
		// the directory was made for this mount only; do not leave it
		// behind when the mount itself failed
		rmdir(job->mountPoint.String());
	}

	BMessage reply(kMsgMountDone);
	reply.AddInt32("result", volume);
	job->messenger.SendMessage(&reply);
	delete job;
	return 0;
}


void
MountServerDialog::_Mount()
{
	const char* server = fServer->Text();
	const char* share = fShare->Text();
	const char* mountPoint = fMountPoint->Text();

	if (server[0] == '\0' || share[0] == '\0' || mountPoint[0] == '\0') {
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			B_TRANSLATE("Server, share and mount point must all be filled in."),
			B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}

	// create the mount point directory if it does not exist
	bool createdDirectory = false;
	struct stat statBuffer;
	if (stat(mountPoint, &statBuffer) != 0) {
		if (mkdir(mountPoint, 0755) != 0) {
			BString message;
			message.SetToFormat(B_TRANSLATE(
				"Could not create mount point '%s': %s"),
				mountPoint, strerror(errno));
			BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
				message.String(), B_TRANSLATE("OK"), NULL, NULL,
				B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->Go();
			return;
		}
		createdDirectory = true;
	} else if (!S_ISDIR(statBuffer.st_mode)) {
		BString message;
		message.SetToFormat(B_TRANSLATE("'%s' exists and is not a directory."),
			mountPoint);
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			message.String(), B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL,
			B_WARNING_ALERT);
		alert->Go();
		return;
	}

	// the parameters are assembled directly into the worker's malloc'd
	// buffer, with every value escaped on the way: an unescaped comma in
	// a password or share name would split into an injected extra key
	// (password=x,server=evil), and the parser treats backslash as the
	// quoting character. Building through BStrings would go through
	// reallocating appends, and every reallocation can free an unwiped
	// copy of the cleartext password - defeating the wipe below. This
	// way exactly two copies ever exist: the text control's own, wiped
	// into passwordValue, and the worker's, wiped before it is freed.
	BString passwordValue = fPassword->Text();
	const char* user = fUser->Text();

	size_t size = strlen("server=,share=,user=,password=") + 1
		+ escaped_length(server) + escaped_length(share)
		+ escaped_length(user) + escaped_length(passwordValue.String());
	char* parameters = (char*)malloc(size);
	if (parameters != NULL) {
		static const char* const keys[]
			= { "server=", ",share=", ",user=", ",password=" };
		const char* values[]
			= { server, share, user, passwordValue.String() };
		char* out = parameters;
		for (int32 i = 0; i < 4; i++) {
			size_t keyLength = strlen(keys[i]);
			memcpy(out, keys[i], keyLength);
			out += keyLength;
			out = escape_copy(out, values[i]);
		}
		*out = '\0';
	}

	MountJob* job = new(std::nothrow) MountJob;
	if (job != NULL) {
		job->messenger = BMessenger(this);
		job->mountPoint = mountPoint;
		job->fileSystem = "smbfs";
		job->parameters = parameters;
		job->createdDirectory = createdDirectory;
	}
	// the password only needs to live in the worker's copy now; the
	// version this scope still holds is wiped before it is freed
	wipe_string(passwordValue);
	if (job == NULL || parameters == NULL) {
		if (parameters != NULL) {
			memset(parameters, 0, size);
			free(parameters);
		}
		delete job;
		if (createdDirectory)
			rmdir(mountPoint);
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			B_TRANSLATE("Out of memory."), B_TRANSLATE("OK"), NULL, NULL,
			B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}

	// the mount itself can block for a whole network timeout against an
	// unreachable server, so it runs on a worker thread; the dialog
	// stays responsive, and closing it early is safe because the thread
	// only ever talks to a messenger, never to the window itself
	thread_id worker = spawn_thread(mount_worker, "mount server",
		B_NORMAL_PRIORITY, job);
	if (worker >= B_OK && resume_thread(worker) != B_OK) {
		kill_thread(worker);
		worker = B_ERROR;
	}
	if (worker < B_OK) {
		memset(job->parameters, 0, strlen(job->parameters) + 1);
		free(job->parameters);
		delete job;
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			B_TRANSLATE("Could not start the mount worker thread."),
			B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}

	fMountButton->SetEnabled(false);
}


void
MountServerDialog::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgMountServerNow:
			_Mount();
			break;

		case kMsgMountDone:
		{
			int32 result;
			if (message->FindInt32("result", &result) != B_OK)
				break;
			if (result >= B_OK) {
				PostMessage(B_QUIT_REQUESTED);
				break;
			}
			fMountButton->SetEnabled(true);
			BString text;
			text.SetToFormat(B_TRANSLATE(
				"Could not mount the share: %s"),
				strerror(result));
			BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
				text.String(), B_TRANSLATE("OK"), NULL, NULL,
				B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->Go();
			break;
		}

		case kMsgUpdateMountPoint:
			_UpdateMountPoint();
			break;

		case kMsgMountPointEdited:
			// SetText() notifies asynchronously, so this message arrives
			// for programmatic fills as well as typed input. The two are
			// told apart by content: only the user can produce a text
			// that differs from what the last fill wrote.
			if (fLastAutoFill != fMountPoint->Text())
				fMountPointAuto = false;
			break;

		default:
			BWindow::MessageReceived(message);
	}
}

} // namespace BPrivate
