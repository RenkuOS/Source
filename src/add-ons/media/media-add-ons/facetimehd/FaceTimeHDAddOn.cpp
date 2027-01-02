/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "FaceTimeHDAddOn.h"
#include "FaceTimeHDProducer.h"

#include <facetimehd.h>

#include <new>
#include <string.h>
#include <sys/stat.h>


FaceTimeHDAddOn::FaceTimeHDAddOn(image_id image)
	:
	BMediaAddOn(image),
	fInitStatus(B_OK)
{
	fFlavorInfo.name = "Apple FaceTime HD Camera";
	fFlavorInfo.info = "Broadcom BCM1570 PCIe FaceTime HD webcam";
	fFlavorInfo.kinds = B_BUFFER_PRODUCER | B_CONTROLLABLE
		| B_PHYSICAL_INPUT;
	fFlavorInfo.flavor_flags = 0;
	fFlavorInfo.internal_id = 0;
	fFlavorInfo.possible_count = 1;
	fFlavorInfo.in_format_count = 0;
	fFlavorInfo.in_format_flags = 0;
	fFlavorInfo.in_formats = NULL;
	fFlavorInfo.out_format_count = 1;
	fFlavorInfo.out_format_flags = 0;

	fMediaFormat.type = B_MEDIA_RAW_VIDEO;
	fMediaFormat.u.raw_video = media_raw_video_format::wildcard;
	fMediaFormat.u.raw_video.interlace = 1;
	fMediaFormat.u.raw_video.display.format = B_RGB32;
	fFlavorInfo.out_formats = &fMediaFormat;
}


FaceTimeHDAddOn::~FaceTimeHDAddOn()
{
}


bool
FaceTimeHDAddOn::_DevicePresent() const
{
	struct stat st;
	return stat(FACETIMEHD_DEVICE_DIR "/0", &st) == 0;
}


status_t
FaceTimeHDAddOn::InitCheck(const char** outFailureText)
{
	if (fInitStatus != B_OK) {
		if (outFailureText != NULL)
			*outFailureText = "FaceTime HD add-on initialization failed";
		return fInitStatus;
	}
	return B_OK;
}


int32
FaceTimeHDAddOn::CountFlavors()
{
	if (fInitStatus != B_OK)
		return fInitStatus;
	return _DevicePresent() ? 1 : 0;
}


status_t
FaceTimeHDAddOn::GetFlavorAt(int32 n, const flavor_info** outInfo)
{
	if (fInitStatus != B_OK)
		return fInitStatus;
	if (n != 0 || !_DevicePresent())
		return B_BAD_INDEX;

	*outInfo = &fFlavorInfo;
	return B_OK;
}


BMediaNode*
FaceTimeHDAddOn::InstantiateNodeFor(const flavor_info* info,
	BMessage* config, status_t* outError)
{
	(void)config;
	if (fInitStatus != B_OK || info == NULL
		|| info->internal_id != fFlavorInfo.internal_id) {
		if (outError != NULL)
			*outError = B_BAD_VALUE;
		return NULL;
	}

	FaceTimeHDProducer* node = new (std::nothrow) FaceTimeHDProducer(this,
		fFlavorInfo.name, fFlavorInfo.internal_id,
		FACETIMEHD_DEVICE_DIR "/0");
	if (node == NULL) {
		if (outError != NULL)
			*outError = B_NO_MEMORY;
		return NULL;
	}
	if (node->InitCheck() != B_OK) {
		if (outError != NULL)
			*outError = node->InitCheck();
		delete node;
		return NULL;
	}

	if (outError != NULL)
		*outError = B_OK;
	return node;
}


BMediaAddOn*
make_media_addon(image_id image)
{
	return new (std::nothrow) FaceTimeHDAddOn(image);
}
