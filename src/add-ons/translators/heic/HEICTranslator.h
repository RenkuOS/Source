/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * HEIC image translator for Haiku (reading only)
 */

#ifndef HEICTRANSLATOR_H
#define HEICTRANSLATOR_H

#include "BaseTranslator.h"
#include "TranslatorSettings.h"

#include <DataIO.h>
#include <Message.h>
#include <SupportDefs.h>
#include <TranslationDefs.h>


#define HEIC_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 1, 0)
#define HEIC_IMAGE_FORMAT 'HEIC'


class HEICTranslator : public BaseTranslator {
public:
							HEICTranslator();
	virtual					~HEICTranslator();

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

#endif	// HEICTRANSLATOR_H
