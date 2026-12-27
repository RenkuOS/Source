/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

// Checks that a BShelf unloads a replicant's add-on when the last
// replicant from it is deleted, also when a replicant from the same add-on
// failed to instantiate before (it then counted the error code as the
// add-on's image).
//
// Needs a running app_server and libShelfTestReplicant.so, mimeset, next
// to this program (BRoster::FindApp() finds the add-on by its signature).


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Shelf.h>
#include <View.h>
#include <Window.h>


static const char* kSignature = "application/x-vnd.Haiku-ShelfTestReplicant";


static bool
add_on_loaded()
{
	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &info) == B_OK) {
		if (strstr(info.name, "libShelfTestReplicant.so") != NULL)
			return true;
	}
	return false;
}


static status_t
add_replicant(BShelf* shelf, const char* className)
{
	// the shelf takes over the archive on success
	BMessage* archive = new BMessage;
	archive->AddString("class", className);
	archive->AddString("add_on", kSignature);
	archive->AddRect("_frame", BRect(0, 0, 10, 10));
	status_t status = shelf->AddReplicant(archive, BPoint(0, 0));
	if (status != B_OK)
		delete archive;
	return status;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	BApplication app("application/x-vnd.Haiku-ShelfImageTest");

	BWindow* window = new BWindow(BRect(50, 50, 250, 250), "ShelfImageTest",
		B_TITLED_WINDOW, 0);
	BView* container = new BView(window->Bounds(), "container",
		B_FOLLOW_ALL, 0);
	window->AddChild(container);
	window->Lock();
	BShelf* shelf = new BShelf(container, false, "ShelfImageTest");

	// A replicant whose class is not in the add-on, then a real one.
	status_t status = add_replicant(shelf, "TNoSuchClass");
	printf("replicant of a missing class added: %s\n", strerror(status));
	status = add_replicant(shelf, "TShelfTestReplicant");
	printf("real replicant added: %s, add-on loaded: %d, replicants: %d\n",
		strerror(status), add_on_loaded(), (int)shelf->CountReplicants());

	while (shelf->CountReplicants() > 0)
		shelf->DeleteReplicant((int32)0);

	bool loaded = add_on_loaded();
	printf("all replicants deleted, add-on loaded: %d\n", loaded);

	delete shelf;
	window->Quit();

	printf("%s\n", loaded ? "FAILED: the add-on is still loaded" : "PASSED");
	return loaded ? 1 : 0;
}
