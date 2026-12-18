/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * ConfigView.h
 */

#ifndef CONFIGVIEW_H
#define CONFIGVIEW_H

#include <GroupView.h>

class BCheckBox;
class BSlider;
class TranslatorSettings;


class ConfigView : public BGroupView {
public:
							ConfigView(TranslatorSettings* settings);
	virtual					~ConfigView();

	virtual void			AttachedToWindow();
	virtual void			MessageReceived(BMessage* message);

private:
			TranslatorSettings*	fSettings;
			BSlider*		fQualitySlider;
			BCheckBox*		fAllCoresCheckBox;
};

#endif	// CONFIGVIEW_H
