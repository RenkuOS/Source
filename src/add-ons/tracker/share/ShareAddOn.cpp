/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Tracker add-on entry point for network folder sharing. Tracker
 * loads this into its own process and calls process_refs with the
 * selected items; the menu item label is the add-on file's name.
 * The add-on opens a ShareDialog per selected folder -- the dialog
 * talks to BShareRegistry, and only to BShareRegistry.
 */

#include "ShareDialog.h"

#include <vector>

#include <Entry.h>
#include <Message.h>
#include <OS.h>
#include <Path.h>

#include <add-ons/tracker/TrackerAddOn.h>


void
process_refs(entry_ref baseRef, BMessage* message, void* reserved)
{
	std::vector<BEntry> folders;

	entry_ref ref;
	for (int32 i = 0; message->FindRef("refs", i, &ref) == B_OK; i++) {
		BEntry entry(&ref, true);
		if (entry.InitCheck() != B_OK || !entry.IsDirectory())
			continue;

		bool duplicate = false;
		for (size_t j = 0; j < folders.size(); j++) {
			if (folders[j] == entry) {
				duplicate = true;
				break;
			}
		}
		if (!duplicate)
			folders.push_back(BEntry(entry));
	}

	// nothing selected means the window's own folder -- the classic
	// tracker add-on convention
	if (folders.empty()) {
		BEntry entry(&baseRef, true);
		if (entry.InitCheck() == B_OK && entry.IsDirectory())
			folders.push_back(BEntry(entry));
	}

	std::vector<thread_id> dialogThreads;
	for (size_t i = 0; i < folders.size(); i++) {
		BPath path;
		if (folders[i].GetPath(&path) != B_OK)
			continue;
		const char* leaf = strrchr(path.Path(), '/');
		leaf = leaf != NULL ? leaf + 1 : path.Path();

		ShareDialog* dialog = new(std::nothrow) ShareDialog(path.Path(), leaf);
		if (dialog == NULL)
			continue;
		dialog->Show();
		dialogThreads.push_back(dialog->Thread());
	}

	// Tracker unloads the add-on image the moment process_refs returns
	// (AddOnThread() in ContainerWindow.cpp), so returning while the
	// dialogs live would leave them executing unloaded code -- the
	// crash the load harness reproduces. process_refs runs on a thread
	// of its own, so the correct and simple thing is to wait here until
	// every dialog this call opened has closed.
	for (size_t i = 0; i < dialogThreads.size(); i++) {
		status_t exitValue;
		wait_for_thread(dialogThreads[i], &exitValue);
	}
}
