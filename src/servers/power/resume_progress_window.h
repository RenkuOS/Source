/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _RESUME_PROGRESS_WINDOW_H
#define _RESUME_PROGRESS_WINDOW_H


#include <String.h>
#include <Window.h>


class ResumeProgressView;


class ResumeProgressWindow : public BWindow {
public:
	static	ResumeProgressWindow*	ShowOverlay();

			void					UpdateProgress(uint32 percent,
										const char* stage);
			void					Dismiss();

private:
									ResumeProgressWindow(BRect frame,
										int32 screenWidth, int32 screenHeight);

			ResumeProgressView*		fView;
			int32					fScreenWidth;
			int32					fScreenHeight;
};


#endif	// _RESUME_PROGRESS_WINDOW_H
