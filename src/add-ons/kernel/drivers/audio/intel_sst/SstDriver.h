/*
 * SPDX-License-Identifier: MIT
 * Copyright 2026, Jason K. Firth <jkfirth@gmail.com>
 * RenkuOS Intel SST, SstDriver.h
 * Kernel contract for acquiring a private firmware image from the ACPI
 * owner. The interface exposes neither live mappings nor DSP commands.
 */
#ifndef INTEL_SST_DRIVER_H
#define INTEL_SST_DRIVER_H

#include <device_manager.h>

#include "SstProtocol.h"


namespace IntelSst {


struct Driver {
	driver_module_info	info;

	// A client holds the parent driver while calling these functions.
	// The returned image belongs to the caller until releaseImage().
	status_t	(*prepareImage)(void* cookie, Image** image) = NULL;
	void		(*releaseImage)(Image* image) = NULL;
};


status_t ReadImage(Image& image);


} // namespace IntelSst

#endif // INTEL_SST_DRIVER_H
