/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef ARM64_ASSEMBLY_LANGUAGE_H
#define ARM64_ASSEMBLY_LANGUAGE_H


#include "SourceLanguage.h"


class Arm64AssemblyLanguage : public SourceLanguage {
public:
								Arm64AssemblyLanguage();
	virtual						~Arm64AssemblyLanguage();

	virtual	const char*			Name() const;

	virtual	SyntaxHighlighter*	GetSyntaxHighlighter() const;
};


#endif	// ARM64_ASSEMBLY_LANGUAGE_H
