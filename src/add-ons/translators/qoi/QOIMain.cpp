/*
 * QOIMain.cpp - QOI image translator for Haiku
 *
 * Copyright (c) 2026 Johan Wagenheim <johan@dospuntos.no>
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <Application.h>
#include <Catalog.h>

#include "QOITranslator.h"
#include "TranslatorWindow.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "main"


int
main()
{
	BApplication app("application/x-vnd.Haiku-QOITranslator");
	if (LaunchTranslatorWindow(new QOITranslator, B_TRANSLATE("QOI Settings")) != B_OK)
		return 1;

	app.Run();
	return 0;
}
