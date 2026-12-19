/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * HEICMain.cpp
 */

#include <Application.h>
#include <Catalog.h>

#include "HEICTranslator.h"
#include "ConfigView.h"
#include "TranslatorWindow.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "main"


int
main()
{
	BApplication app("application/x-vnd.Haiku-HEICTranslator");
	if (LaunchTranslatorWindow(new HEICTranslator,
			B_TRANSLATE("HEIC Settings")) != B_OK) {
		return 1;
	}
	app.Run();
	return 0;
}
