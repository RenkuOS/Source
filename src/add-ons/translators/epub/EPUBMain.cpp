/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <Application.h>
#include <Catalog.h>

#include "EPUBTranslator.h"
#include "TranslatorWindow.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "main"


int
main()
{
	BApplication app("application/x-vnd.Haiku-EPUBTranslator");
	if (LaunchTranslatorWindow(new EPUBTranslator,
			B_TRANSLATE("EPUB settings")) != B_OK)
		return 1;

	app.Run();
	return 0;
}
