/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef COMPOSITOR_SETTINGS_VIEW_H
#define COMPOSITOR_SETTINGS_VIEW_H


#include <View.h>


class BCheckBox;


class BSlider;


class CompositorSettingsView : public BView {
public:
								CompositorSettingsView(const char* name);
	virtual						~CompositorSettingsView();

	virtual	void				AttachedToWindow();
	virtual	void				MessageReceived(BMessage* message);

			bool				IsDefaultable();
			void				SetDefaults();

			bool				IsRevertable();
			void				Revert();

private:
			void				_OfferRestart();
			void				_SetComposited(bool composited);
			void				_SetOption(BCheckBox* checkBox, int32 code,
									bool value);
			void				_SetWobbliness(int32 wobbliness);
			void				_UpdateWobbliness();

	static	bool				_Get(int32 code, bool defaultValue);
	static	void				_Set(int32 code, bool value);
	static	uint8				_GetWobbliness();

private:
			BCheckBox*			fCompositedCheckBox;
			BCheckBox*			fShadowsCheckBox;
			BCheckBox*			fRoundedCornersCheckBox;
			BCheckBox*			fDragTransparencyCheckBox;
			BCheckBox*			fWobblyCheckBox;
			BSlider*			fWobblinessSlider;
			BCheckBox*			fLampCheckBox;

			bool				fSavedComposited;
			bool				fSavedShadows;
			bool				fSavedRoundedCorners;
			bool				fSavedDragTransparency;
			bool				fSavedWobbly;
			int32				fSavedWobbliness;
			bool				fSavedLamp;
};


#endif // COMPOSITOR_SETTINGS_VIEW_H
