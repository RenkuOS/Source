/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * JXLMain.cpp
 */

#include <Application.h>
#include <Catalog.h>

#include "JXLTranslator.h"
#include "ConfigView.h"
#include "TranslatorWindow.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "main"


int
main()
{
	BApplication app("application/x-vnd.Haiku-JXLTranslator");
	if (LaunchTranslatorWindow(new JXLTranslator,
			B_TRANSLATE("JPEG XL Settings")) != B_OK) {
		return 1;
	}
	app.Run();
	return 0;
}
