/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #8321: saving a document in StyledEdit
	under the name of an existing symbolic link (the save panel asks whether
	to replace it, the user answers "Replace") overwrote the file the link
	points to and left the link in place.

	The test starts StyledEdit with a document, then sends its window the
	B_SAVE_REQUESTED message the save panel sends after "Replace", naming
	the symbolic link.

	The file that replaces the link is written under a temporary name first.
	The second case takes the first two of these names beforehand, with a
	symbolic link and with a file: neither may be followed, erased or
	removed.

	Usage: SymlinkSaveTest <empty scratch dir> [StyledEdit binary]
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <Application.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>


static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("  %s: %s\n", condition ? "ok  " : "FAIL", what);
	if (!condition)
		sFailures++;
}


static bool
is_file_with(const BString& path, const char* content)
{
	struct stat st;
	if (lstat(path.String(), &st) != 0 || !S_ISREG(st.st_mode))
		return false;
	BFile file(path.String(), B_READ_ONLY);
	if (file.InitCheck() != B_OK)
		return false;
	char buffer[256];
	ssize_t bytes = file.Read(buffer, sizeof(buffer) - 1);
	if (bytes < 0)
		return false;
	buffer[bytes] = '\0';
	// StyledEdit may or may not add a final newline.
	size_t length = strlen(content);
	return strncmp(buffer, content, length) == 0
		&& (buffer[length] == '\0'
			|| (buffer[length] == '\n' && buffer[length + 1] == '\0'));
}


static bool
is_link_to(const BString& path, const char* target)
{
	char buffer[B_PATH_NAME_LENGTH];
	ssize_t length = readlink(path.String(), buffer, sizeof(buffer) - 1);
	if (length < 0)
		return false;
	buffer[length] = '\0';
	return strcmp(buffer, target) == 0;
}


static void
make_file(const BString& path, const char* content)
{
	BFile file(path.String(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
	if (file.InitCheck() != B_OK
		|| file.Write(content, strlen(content)) != (ssize_t)strlen(content)) {
		fprintf(stderr, "cannot create %s\n", path.String());
		exit(2);
	}
}


/*!	Returns the thread of the team's window with the given title. */
static thread_id
window_thread(team_id team, const char* title)
{
	BString name("w>");
	name << title;
	thread_info info;
	int32 cookie = 0;
	while (get_next_thread_info(team, &cookie, &info) == B_OK) {
		if (name == info.name)
			return info.thread;
	}
	return -1;
}


static BString
cat(const BString& base, const char* path)
{
	BString result(base);
	result << path;
	return result;
}


int
main(int argc, char** argv)
{
	if (argc < 2 || argc > 3) {
		fprintf(stderr, "Usage: %s <empty scratch dir> [StyledEdit binary]\n",
			argv[0]);
		return 2;
	}
	BString dir(argv[1]);
	const char* styledEdit = argc == 3 ? argv[2] : "/boot/system/apps/StyledEdit";

	BApplication app("application/x-vnd.RenkuOS-StyledEditSymlinkSaveTest");

	make_file(cat(dir, "/master.txt"), "MASTER");
	if (symlink("master.txt", cat(dir, "/link").String()) != 0) {
		fprintf(stderr, "cannot create the link\n");
		return 2;
	}
	make_file(cat(dir, "/new.txt"), "EXPERIMENTAL");

	entry_ref appRef;
	if (get_ref_for_path(styledEdit, &appRef) != B_OK) {
		fprintf(stderr, "no %s\n", styledEdit);
		return 2;
	}
	BString document = cat(dir, "/new.txt");
	const char* launchArgs[] = { document.String(), NULL };
	team_id team;
	status_t status = be_roster->Launch(&appRef, 1, launchArgs, &team);
	if (status != B_OK) {
		fprintf(stderr, "cannot launch %s: %s\n", styledEdit, strerror(status));
		return 2;
	}

	// Find the document window.
	BMessenger application(NULL, team);
	BMessenger window;
	for (int i = 0; i < 100 && !window.IsValid(); i++) {
		BMessage get(B_GET_PROPERTY);
		get.AddSpecifier("Messenger");
		get.AddSpecifier("Window", "new.txt");
		BMessage reply;
		if (application.SendMessage(&get, &reply, 1000000, 1000000) == B_OK)
			reply.FindMessenger("result", &window);
		if (!window.IsValid())
			snooze(100000);
	}
	if (!window.IsValid()) {
		fprintf(stderr, "no StyledEdit window \"new.txt\"\n");
		BMessenger(NULL, team).SendMessage(B_QUIT_REQUESTED);
		return 2;
	}

	const thread_id windowThread = window_thread(team, "new.txt");

	printf("case save-as: save the document as \"link\" (a symbolic link to "
		"master.txt)\n");
	entry_ref dirRef;
	get_ref_for_path(dir.String(), &dirRef);
	BMessage save(B_SAVE_REQUESTED);
	save.AddRef("directory", &dirRef);
	save.AddString("name", "link");
	window.SendMessage(&save);

	BString linkPath = cat(dir, "/link");
	for (int i = 0; i < 50 && !is_file_with(linkPath, "EXPERIMENTAL"); i++)
		snooze(100000);

	check(is_file_with(cat(dir, "/master.txt"), "MASTER"),
		"the link target master.txt is unchanged");
	check(is_file_with(linkPath, "EXPERIMENTAL"),
		"\"link\" is now a file with the document");
	check(!is_link_to(linkPath, "master.txt"), "the link is gone");
	BDirectory directory(dir.String());
	check(directory.CountEntries() == 3, "no other file left in the folder");

	printf("case taken names: the first two temporary names exist already\n");
	if (windowThread < 0) {
		check(false, "found the window thread");
	} else {
		BString first;
		first.SetToFormat("%s/.StyledEdit-save-%" B_PRId32 "-0", dir.String(),
			windowThread);
		BString second;
		second.SetToFormat("%s/.StyledEdit-save-%" B_PRId32 "-1",
			dir.String(), windowThread);
		make_file(cat(dir, "/victim.txt"), "VICTIM");
		make_file(second, "KEEP");
		if (symlink("victim.txt", first.String()) != 0
			|| symlink("master.txt", cat(dir, "/link2").String()) != 0) {
			fprintf(stderr, "cannot create the links\n");
			BMessenger(NULL, team).SendMessage(B_QUIT_REQUESTED);
			return 2;
		}

		BMessage saveAgain(B_SAVE_REQUESTED);
		saveAgain.AddRef("directory", &dirRef);
		saveAgain.AddString("name", "link2");
		window.SendMessage(&saveAgain);

		BString link2Path = cat(dir, "/link2");
		for (int i = 0; i < 50 && !is_file_with(link2Path, "EXPERIMENTAL");
				i++) {
			snooze(100000);
		}

		check(is_file_with(link2Path, "EXPERIMENTAL"),
			"\"link2\" is now a file with the document");
		check(is_file_with(cat(dir, "/master.txt"), "MASTER"),
			"the link target master.txt is unchanged");
		check(is_link_to(first, "victim.txt"),
			"the link with the first temporary name is still there");
		check(is_file_with(cat(dir, "/victim.txt"), "VICTIM"),
			"its target victim.txt is unchanged");
		check(is_file_with(second, "KEEP"),
			"the file with the second temporary name is unchanged");
		directory.Rewind();
		check(directory.CountEntries() == 7,
			"no other file left in the folder");
	}

	BMessenger(NULL, team).SendMessage(B_QUIT_REQUESTED);
	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
