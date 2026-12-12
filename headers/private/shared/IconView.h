/*
 * Copyright 2004-2020, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 *		Michael Wilber
 */
#ifndef ICONVIEW_H
#define ICONVIEW_H


#include <Bitmap.h>
#include <Mime.h>
#include <Path.h>
#include <View.h>


class IconView : public BView {
public:
							IconView(icon_size iconSize = B_LARGE_ICON);

							~IconView();

			status_t		InitCheck() const;
	virtual	void			Draw(BRect area);
	virtual	void			MessageReceived(BMessage* message);

			void			DrawIcon(bool draw);
			status_t		SetIcon(const BPath& path,
								icon_size iconSize = B_LARGE_ICON);
			status_t		SetIcon(const uint8_t* hvifData, size_t size,
								icon_size iconSize = B_LARGE_ICON);
			status_t		SetIcon(const BBitmap* icon);

private:
			status_t		_AllocateBitmap(icon_size iconSize);
			void			_SetSize();

			icon_size		fIconSize;
			BBitmap*		fIconBitmap;
			bool			fDrawIcon;
			BPath			fIconPath;
			uint8*			fIconData;
			size_t			fIconDataSize;
};

#endif // #ifndef ICONVIEW_H
