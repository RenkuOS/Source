/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Sets the screen saver module in the ScreenSaver settings, or prints it.
	Usage: set_screensaver_module [<module name>]
*/


#include <stdio.h>

#include <ScreenSaverSettings.h>


int
main(int argc, char** argv)
{
	ScreenSaverSettings settings;
	settings.Load();
	if (argc < 2) {
		printf("%s\n", settings.ModuleName());
		return 0;
	}

	settings.SetModuleName(argv[1]);
	settings.Save();
	return 0;
}
