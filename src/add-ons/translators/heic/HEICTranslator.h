/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * HEIC image translator for Haiku
 */

#ifndef HEICTRANSLATOR_H
#define HEICTRANSLATOR_H

#include "BaseTranslator.h"
#include "TranslatorSettings.h"

#include <DataIO.h>
#include <Message.h>
#include <SupportDefs.h>
#include <TranslationDefs.h>


#define HEIC_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 2, 0)
#define HEIC_IMAGE_FORMAT 'HEIC'

// the quality pictures are written at, 1 to 100
#define HEIC_SETTING_QUALITY "quality"
// whether pictures are written on every processor at once
#define HEIC_SETTING_ALL_CORES "all cores"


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

private:
			status_t		_Encode(BPositionIO* source, BPositionIO* target);
};

#endif	// HEICTRANSLATOR_H
