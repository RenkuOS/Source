/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef MARKDOWN_TRANSLATOR_H
#define MARKDOWN_TRANSLATOR_H

#include <DataIO.h>
#include <InterfaceDefs.h>
#include <TranslationDefs.h>
#include <Translator.h>
#include <TranslatorFormats.h>

#define MARKDOWN_TRANSLATOR_VERSION B_TRANSLATION_MAKE_VERSION(0, 1, 0)
#define MARKDOWN_FILE_FORMAT 'MDWN'
#define HTML_TEXT_FORMAT 'HTML'

class MarkdownTranslator : public BTranslator {
public:
								MarkdownTranslator();

	virtual const char*			TranslatorName() const;
	virtual const char*			TranslatorInfo() const;
	virtual int32				TranslatorVersion() const;

	virtual const translation_format* InputFormats(int32* _outCount) const;
	virtual const translation_format* OutputFormats(int32* _outCount) const;

	virtual status_t			Identify(BPositionIO* inSource,
									const translation_format* inFormat,
									BMessage* ioExtension,
									translator_info* outInfo, uint32 outType);

	virtual status_t			Translate(BPositionIO* inSource,
									const translator_info* inInfo,
									BMessage* ioExtension, uint32 outType,
									BPositionIO* outDestination);

	virtual status_t			MakeConfigurationView(BMessage* ioExtension,
									BView** _view, BRect* _extent);

protected:
	virtual						~MarkdownTranslator();

private:
			char*				fInfo;
};

#endif // MARKDOWN_TRANSLATOR_H
