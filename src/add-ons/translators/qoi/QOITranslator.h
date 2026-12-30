/*
 * QOITranslator.h - QOI image translator for Haiku
 *
 * Copyright (c) 2026 Johan Wagenheim <johan@dospuntos.no>
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#ifndef QOITRANSLATOR_H
#define QOITRANSLATOR_H

#include "BaseTranslator.h"
#include "TranslatorSettings.h"

#include <DataIO.h>
#include <Message.h>
#include <SupportDefs.h>
#include <TranslationDefs.h>


#define QOI_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 2, 0)
#define QOI_IMAGE_FORMAT 'QOI '


class QOITranslator : public BaseTranslator {
public:
							QOITranslator();
	virtual					~QOITranslator();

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

#endif	// QOITRANSLATOR_H
