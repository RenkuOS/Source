/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 *
 * JPEG XL image translator for Haiku
 */

#ifndef JXLTRANSLATOR_H
#define JXLTRANSLATOR_H

#include "BaseTranslator.h"
#include "TranslatorSettings.h"

#include <DataIO.h>
#include <Message.h>
#include <SupportDefs.h>
#include <TranslationDefs.h>


#define JXL_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 1, 0)
#define JXL_IMAGE_FORMAT 'JXL '


class JXLTranslator : public BaseTranslator {
public:
							JXLTranslator();
	virtual					~JXLTranslator();

	virtual status_t		DerivedIdentify(BPositionIO* source,
								const translation_format* inFormat,
								BMessage* ioExtension, translator_info* info,
								uint32 outType);
	virtual status_t		DerivedTranslate(BPositionIO* source,
								const translator_info* info,
								BMessage* ioExtension, uint32 outType,
								BPositionIO* target, int32 baseType);

	virtual BView*			NewConfigView(TranslatorSettings* settings);
};

#endif	// JXLTRANSLATOR_H
