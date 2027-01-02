/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "Arm64AssemblyLanguage.h"


Arm64AssemblyLanguage::Arm64AssemblyLanguage()
{
}


Arm64AssemblyLanguage::~Arm64AssemblyLanguage()
{
}


const char*
Arm64AssemblyLanguage::Name() const
{
	return "ARM64 assembly";
}


SyntaxHighlighter*
Arm64AssemblyLanguage::GetSyntaxHighlighter() const
{
	// none available yet
	return NULL;
}
