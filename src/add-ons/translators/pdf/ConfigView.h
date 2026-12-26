/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef CONFIG_VIEW_H
#define CONFIG_VIEW_H


#include <GroupView.h>


class BSpinner;
class TranslatorSettings;


class ConfigView : public BGroupView {
public:
								ConfigView(TranslatorSettings* settings);
	virtual						~ConfigView();

	virtual	void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage* message);

private:
			TranslatorSettings*	fSettings;
			BSpinner*			fDpiSpinner;
};


#endif	// CONFIG_VIEW_H
