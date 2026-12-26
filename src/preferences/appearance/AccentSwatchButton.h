/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef ACCENT_SWATCH_BUTTON_H_
#define ACCENT_SWATCH_BUTTON_H_


#include <Control.h>


class AccentSwatchButton : public BControl {
public:
								AccentSwatchButton(const char* name,
									const char* label, rgb_color color,
									BMessage* message);
	virtual						~AccentSwatchButton();

	virtual	void				AttachedToWindow();
	virtual	void				Draw(BRect updateRect);
	virtual	void				MouseDown(BPoint where);
	virtual	void				MouseUp(BPoint where);
	virtual	void				MouseMoved(BPoint where, uint32 transit,
									const BMessage* dragMessage);
	virtual	void				KeyDown(const char* bytes, int32 numBytes);

	virtual	BSize				MinSize();
	virtual	BSize				MaxSize();
	virtual	BSize				PreferredSize();

			rgb_color			SwatchColor() const { return fColor; }

private:
			float				_SwatchDimension() const;

			rgb_color			fColor;
			bool				fHover;
			bool				fTracking;
};


#endif	// ACCENT_SWATCH_BUTTON_H_
