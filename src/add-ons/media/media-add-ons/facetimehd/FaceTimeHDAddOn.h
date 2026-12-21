/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _FACETIMEHD_ADDON_H
#define _FACETIMEHD_ADDON_H


#include <MediaAddOn.h>


class FaceTimeHDAddOn : public BMediaAddOn {
public:
							FaceTimeHDAddOn(image_id image);
	virtual					~FaceTimeHDAddOn();

	virtual	status_t		InitCheck(const char** outFailureText);
	virtual	int32			CountFlavors();
	virtual	status_t		GetFlavorAt(int32 n, const flavor_info** outInfo);
	virtual	BMediaNode*		InstantiateNodeFor(const flavor_info* info,
								BMessage* config, status_t* outError);

private:
			bool			_DevicePresent() const;

			status_t		fInitStatus;
			flavor_info		fFlavorInfo;
			media_format	fMediaFormat;
};


extern "C" _EXPORT BMediaAddOn* make_media_addon(image_id image);


#endif /* _FACETIMEHD_ADDON_H */
