/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	Two users of one clipboard: Commit(true) must fail for the one whose
	copy is older than the other's commit, and leave the clipboard alone.
*/


#include <stdio.h>
#include <string.h>

#include <Clipboard.h>
#include <OS.h>


static bool sFailed = false;


static void
check(bool condition, const char* what)
{
	printf("%s: %s\n", condition ? "ok" : "FAILED", what);
	if (!condition)
		sFailed = true;
}


static bool
set_text(BClipboard& clipboard, const char* text)
{
	BMessage* data = clipboard.Data();
	return clipboard.Clear() == B_OK && data != NULL
		&& data->AddData("text/plain", B_MIME_TYPE, text, strlen(text) + 1)
			== B_OK;
}


static bool
has_text(BClipboard& clipboard, const char* text)
{
	const char* found;
	ssize_t size;
	BMessage* data = clipboard.Data();
	return data != NULL
		&& data->FindData("text/plain", B_MIME_TYPE, (const void**)&found,
			&size) == B_OK
		&& strcmp(found, text) == 0;
}


int
main()
{
	char name[64];
	snprintf(name, sizeof(name), "commit test %" B_PRId32,
		(int32)find_thread(NULL));

	BClipboard first(name);
	BClipboard second(name);

	// both read the clipboard, then the first one commits
	check(first.Lock() && second.Lock(), "both clipboards locked");
	check(set_text(first, "first") && first.Commit(true) == B_OK,
		"first Commit(true) succeeds");
	first.Unlock();

	// the second one's copy is now out of date
	check(set_text(second, "second"), "second clipboard changed");
	status_t status = second.Commit(true);
	check(status != B_OK, "second Commit(true) fails after the first commit");
	second.Unlock();

	check(first.Lock() && has_text(first, "first"),
		"clipboard still holds the first commit");
	first.Unlock();

	// after reading it again, the second one may commit
	check(second.Lock() && set_text(second, "second")
		&& second.Commit(true) == B_OK, "second Commit(true) succeeds after "
		"reading the clipboard again");
	second.Unlock();

	check(first.Lock() && has_text(first, "second"),
		"clipboard holds the second commit");
	first.Unlock();

	printf("%s\n", sFailed ? "FAILED" : "PASSED");
	return sFailed ? 1 : 0;
}
