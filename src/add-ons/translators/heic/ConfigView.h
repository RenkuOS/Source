/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * ConfigView.h
 */

#ifndef CONFIGVIEW_H
#define CONFIGVIEW_H

#include <View.h>


class ConfigView : public BView {
public:
				ConfigView(uint32 flags = B_WILL_DRAW);
	virtual		~ConfigView();
};

#endif	// CONFIGVIEW_H
