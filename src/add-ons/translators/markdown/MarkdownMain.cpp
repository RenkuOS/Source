/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <Application.h>
#include <Catalog.h>

#include "MarkdownTranslator.h"
#include "TranslatorWindow.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "main"


int
main()
{
	BApplication app("application/x-vnd.Haiku-MarkdownTranslator");
	if (LaunchTranslatorWindow(new MarkdownTranslator,
			B_TRANSLATE("Markdown settings")) != B_OK)
		return 1;

	app.Run();
	return 0;
}
