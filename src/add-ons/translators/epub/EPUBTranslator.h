/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef EPUB_TRANSLATOR_H
#define EPUB_TRANSLATOR_H


#include "BaseTranslator.h"


#define EPUB_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 1, 0)
#define EPUB_FORMAT 'EPUB'


class EPUBTranslator : public BaseTranslator {
public:
								EPUBTranslator();

	virtual	status_t			DerivedIdentify(BPositionIO* source,
									const translation_format* format,
									BMessage* extension, translator_info* info,
									uint32 outType);
	virtual	status_t			DerivedTranslate(BPositionIO* source,
									const translator_info* info,
									BMessage* extension, uint32 outType,
									BPositionIO* target, int32 baseType);
	virtual	BView*				NewConfigView(TranslatorSettings* settings);

protected:
	virtual						~EPUBTranslator();
};


#endif	// EPUB_TRANSLATOR_H
