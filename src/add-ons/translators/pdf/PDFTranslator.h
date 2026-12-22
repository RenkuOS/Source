/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef PDF_TRANSLATOR_H
#define PDF_TRANSLATOR_H


#include "BaseTranslator.h"


#define PDF_TRANSLATOR_VERSION	B_TRANSLATION_MAKE_VERSION(1, 0, 0)
#define PDF_FORMAT				'PDF '

#define PDF_SETTING_DPI			"pdf /dpi"
#define PDF_MIN_DPI				50
#define PDF_MAX_DPI				600


class PDFTranslator : public BaseTranslator {
public:
							PDFTranslator();

	virtual	status_t		DerivedIdentify(BPositionIO* source,
								const translation_format* format,
								BMessage* extension, translator_info* info,
								uint32 outType);
	virtual	status_t		DerivedTranslate(BPositionIO* source,
								const translator_info* info,
								BMessage* extension, uint32 outType,
								BPositionIO* target, int32 baseType);
	virtual	BView*			NewConfigView(TranslatorSettings* settings);
};


#endif	// PDF_TRANSLATOR_H
