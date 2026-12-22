/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <Application.h>
#include <Catalog.h>

#include <unistd.h>

#include "PDFHelper.h"
#include "PDFTranslator.h"
#include "TranslatorWindow.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "main"


int
main(int argc, char** argv)
{
	if (is_pdf_helper(argc, argv))
		_exit(pdf_helper_main(argc, argv));

	BApplication app("application/x-vnd.Haiku-PDFTranslator");
	if (LaunchTranslatorWindow(new PDFTranslator, B_TRANSLATE("PDF Settings"))
			!= B_OK) {
		return 1;
	}
	app.Run();
	return 0;
}
