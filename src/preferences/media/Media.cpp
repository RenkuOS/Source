/*
 * Copyright 2003-2006, Haiku. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors in chronological order:
 *		Sikosis
 *		Jérôme Duval
 */


#include "Media.h"

#include <math.h>
#include <stdio.h>

#include <Catalog.h>
#include <InterfaceDefs.h>
#include <Locale.h>
#include <StorageKit.h>
#include <String.h>


Media::Media() 
	:
	BApplication("application/x-vnd.Haiku-Media"),
	fIcons(),
	fWindow(NULL)
{
	// the size at 100%
	BRect rect(32, 64, 637, 462);
	bool sizeAt100Percent = true;

	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) == B_OK) {
		path.Append(SETTINGS_FILE);
		BFile file(path.Path(),B_READ_ONLY);
		if (file.InitCheck()==B_OK) {
			char buffer[255];
			ssize_t size = 0;
			while ((size = file.Read(buffer, 255)) > 0) {
				int32 i = 0;
				while (buffer[i] == '#') {
					while (i < size && buffer[i] != '\n')
						i++;
					i++;
				}
				// the size is saved at 100%, older settings have it in
				// pixels
				float a, b, c, d;
				int32 e, f, g, h;
				const char* scanString = " rect = %li,%li,%li,%li";
				const char* scanString100
					= " rect at 100%% = %f,%f,%f,%f";
				if (sscanf(&buffer[i], scanString100, &a, &b, &c, &d) == 4) {
					sizeAt100Percent = true;
				} else if (sscanf(&buffer[i], scanString, &e, &f, &g, &h)
						== 4) {
					a = e;
					b = f;
					c = g;
					d = h;
					sizeAt100Percent = false;
				} else
					continue;

				if (c - a >= rect.Width()) {
					rect.left = a;
					rect.right = c;
				}
				if (d - b >= rect.Height()) {
					rect.top = b;
					rect.bottom = d;
				}
			}
		}
	}

	if (sizeAt100Percent) {
		const float scaling = ui_scale();
		rect.right = roundf(rect.left + (rect.Width() + 1) * scaling - 1);
		rect.bottom = roundf(rect.top + (rect.Height() + 1) * scaling - 1);
	}

	MediaListItem::SetIcons(&fIcons);
	fWindow = new MediaWindow(rect);
}


status_t
Media::InitCheck()
{
	if (fWindow)
		return fWindow->InitCheck();
	return B_OK;
}


//	#pragma mark -


int
main(int, char**)
{
	Media app;
	if (app.InitCheck() == B_OK)
		app.Run();

	return 0;
}

