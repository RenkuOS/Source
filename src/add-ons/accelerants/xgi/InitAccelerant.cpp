/*
 * Copyright (C) 2001-2004 by Thomas Winischhofer, Vienna, Austria
 * Copyright (C) 1998-2000 by Alan Hourihane, Wigan, England
 * Copyright (C) 2000 Mike Chapman <mike@paranoia.com>
 * Copyright (C) 2000 Juanjo Santamarta <santamarta@ctv.es>
 * Copyright (C) 2000 Mitani Hiroshi <hmitani@drl.mei.co.jp>
 * Copyright (C) 2000 David Thomas <davtom@dream.org.uk>
 * Copyright (C) 2003-2004 Sung-Ching Lin, Ademar Reis
 * Copyright (C) 2003-2004 Eric Anholt <anholt@FreeBSD.org>
 * Copyright (C) 2004-2009 Nan-Hsing Chang <nan_chang@xgitech.com>
 * Copyright (C) 2004-2009 Jong Lin (XGI Technology Inc.)
 * Copyright (C) 2004-2009 Can-Ru Yeou (XGI Technology Inc.)
 * Copyright (C) 2004-2009 Hsuan, Vicent, kuku (XGI Technology Inc.)
 * Copyright (C) 2000 Mark Vojkovich
 * Copyright (C) 2000 Jonathan Bian <jonathan.bian@intel.com>
 * Copyright (C) 2005-2024 Adam Jackson <ajax@redhat.com>
 * Copyright (C) 2005-2024 Alan Barrett <apb@NetBSD.org>
 * Copyright (C) 2005-2024 Alan Coopersmith <alan.coopersmith@oracle.com>
 * Copyright (C) 2005-2024 Alberto Bursi <starshipeleven@outlook.com>
 * Copyright (C) 2005-2024 Chris Ball <cjb@laptop.org>
 * Copyright (C) 2005-2024 Connor Behan <connor.behan@gmail.com>
 * Copyright (C) 2005-2024 Dave Airlie <airlied@redhat.com>
 * Copyright (C) 2005-2024 Egbert Eich <eich@freedesktop.org>
 * Copyright (C) 2005-2024 Emil Velikov <emil.velikov@collabora.com>
 * Copyright (C) 2005-2024 Enrico Weigelt <info@metux.net>
 * Copyright (C) 2005-2024 Fernando Carrijo <fcarrijo@yahoo.com.br>
 * Copyright (C) 2005-2024 Gaetan Nadon <memsize@videotron.ca>
 * Copyright (C) 2005-2024 Ian Romanick <idr@us.ibm.com>
 * Copyright (C) 2005-2024 Jakub Bogusz <qboosh@pld-linux.org>
 * Copyright (C) 2005-2024 James Cloos <cloos@jhcloos.com>
 * Copyright (C) 2005-2024 Jeremy Huddleston <jeremyhu@apple.com>
 * Copyright (C) 2005-2024 Jesse Adkins <jesserayadkins@gmail.com>
 * Copyright (C) 2005-2024 Johannes Obermayr <johannesobermayr@gmx.de>
 * Copyright (C) 2005-2024 Peter Hutterer <peter.hutterer@who-t.net>
 * Copyright (C) 2005-2024 Rémi Cardona <remi@gentoo.org>
 * Copyright (C) 2005-2024 Stefan Dirsch <sndirsch@novell.com>
 * Copyright (C) 2005-2024 Thomas Klausner <wiz@NetBSD.org>
 * Copyright (C) 2005-2024 Trevor Woerner <twoerner@gmail.com>
 * Copyright (C) 2005-2024 Tristan Plumb <freedesktop@trstn.net>
 * Copyright (C) 2004-2009 eXtreme Graphics Innovation Corp, Inc.
 * Copyright (C) 1999-2004 The XFree86 Project, Inc.
 * Copyright (C) 2000-2003 ATI Technologies Inc.
 * Copyright 2026, Fabio Tomat <f.t.public@gmail.com>
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * This file is original to this driver/accelerant port, not ported from
 * the upstream xf86-video-xgi reference driver. It is licensed
 * BSD-3-Clause along with the rest of this
 * module; see DriverInterface.h for this module's full provenance notes
 * (an earlier commit in this module's history mistakenly declared the
 * whole module MIT-licensed; it is not).
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1) Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2) Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3) The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESSED OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "accelerant.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

AccelerantInfo gInfo;

static void
release_common(void)
{
	if (gInfo.modeListArea >= B_OK)
		delete_area(gInfo.modeListArea);
	if (gInfo.frameBufferArea >= B_OK)
		delete_area(gInfo.frameBufferArea);
	if (gInfo.regsArea >= B_OK)
		delete_area(gInfo.regsArea);
	if (gInfo.sharedInfoArea >= B_OK)
		delete_area(gInfo.sharedInfoArea);

	gInfo.modeListArea = -1;
	gInfo.modeList = NULL;
	gInfo.modeCount = 0;
	gInfo.frameBufferArea = -1;
	gInfo.frameBuffer = NULL;
	gInfo.regsArea = -1;
	gInfo.regs = NULL;
	gInfo.sharedInfoArea = -1;
	gInfo.sharedInfo = NULL;
}

static status_t
init_common(int fd, bool isClone)
{
	gInfo.deviceFD = fd;
	gInfo.isClone = isClone;
	gInfo.sharedInfoArea = -1;
	gInfo.sharedInfo = NULL;
	gInfo.regsArea = -1;
	gInfo.regs = NULL;
	gInfo.frameBufferArea = -1;
	gInfo.frameBuffer = NULL;
	gInfo.modeListArea = -1;
	gInfo.modeList = NULL;
	gInfo.modeCount = 0;

	XgiGetPrivateData gpd;
	gpd.magic = XGI_PRIVATE_DATA_MAGIC;
	if (ioctl(fd, XGI_GET_PRIVATE_DATA, &gpd, sizeof(gpd)) != B_OK)
		return B_ERROR;

	gInfo.sharedInfoArea = clone_area("xgi shared info clone",
		(void**)&gInfo.sharedInfo, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, gpd.sharedInfoArea);
	if (gInfo.sharedInfoArea < B_OK)
		return gInfo.sharedInfoArea;

	gInfo.regsArea = clone_area("xgi regs clone",
		(void**)&gInfo.regs, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, gInfo.sharedInfo->regsArea);
	if (gInfo.regsArea < B_OK) {
		delete_area(gInfo.sharedInfoArea);
		gInfo.sharedInfoArea = -1;
		gInfo.sharedInfo = NULL;
		return gInfo.regsArea;
	}

	gInfo.frameBufferArea = clone_area("xgi framebuffer clone",
		(void**)&gInfo.frameBuffer, B_ANY_ADDRESS,
		B_READ_AREA | B_WRITE_AREA, gInfo.sharedInfo->frameBufferArea);
	if (gInfo.frameBufferArea < B_OK) {
		delete_area(gInfo.regsArea);
		delete_area(gInfo.sharedInfoArea);
		gInfo.regsArea = -1;
		gInfo.regs = NULL;
		gInfo.sharedInfoArea = -1;
		gInfo.sharedInfo = NULL;
		return gInfo.frameBufferArea;
	}

	gInfo.sharedInfo->frameBuffer = gInfo.frameBuffer;

	/* Setup 2D Engine Token */
	gInfo.engineToken.engine_id = 1;
	gInfo.engineToken.capability_mask = 0;
	gInfo.engineToken.opaque = NULL;

	/* Initialize display modes */
	status_t status = xgi_create_mode_list();
	if (status != B_OK) {
		/* Not yet the owner of accelerantInUse (that's only claimed by
		 * xgi_init_accelerant after init_common succeeds) - release our
		 * own cloned resources without touching another instance's
		 * ownership flag. */
		release_common();
		return status;
	}

	return B_OK;
}

status_t
xgi_init_accelerant(int fd)
{
	status_t status = init_common(fd, false);
	if (status != B_OK)
		return status;

	if (gInfo.sharedInfo->accelerantInUse) {
		/* Another instance already owns this device - back out without
		 * touching its accelerantInUse flag or the display mode it set
		 * up. */
		release_common();
		return B_NOT_ALLOWED;
	}
	gInfo.sharedInfo->accelerantInUse = true;

	/* engine.lock's semaphore is created kernel-side, in the driver's
	 * init_device() - Benaphore::Acquire()/Release() call acquire_sem()/
	 * release_sem() on it from here (userland) instead. Haiku refuses
	 * acquire_sem()/release_sem() only when the semaphore is still owned
	 * by the *kernel* team; any userland owner is fine for every other
	 * userland team to acquire/release, so this only needs to run once,
	 * here in the single owning instance - never in
	 * xgi_clone_accelerant()'s path through init_common(). A clone (e.g.
	 * a BWindowScreen user) becoming the owner instead would be actively
	 * harmful: when that team exits, the kernel deletes every semaphore
	 * it still owns, pulling engine.lock out from under every other
	 * instance (app_server included) from then on. */
	status_t semOwnerStatus = set_sem_owner(gInfo.sharedInfo->engine.lock.sem,
		B_CURRENT_TEAM);
	if (semOwnerStatus != B_OK) {
		XGI_ACCEL_TRACE("xgi_init_accelerant: set_sem_owner(engine.lock) "
			"failed: %s\n", strerror(semOwnerStatus));
	}

	/* Initial display mode setup, now that we know we're the owner */
	display_mode targetMode;
	memset(&targetMode, 0, sizeof(targetMode));

	if (gInfo.sharedInfo->hasBootMode && gInfo.sharedInfo->bootWidth > 0
		&& gInfo.sharedInfo->bootHeight > 0) {
		/* Construct display mode from bootloader mode */
		targetMode.timing.pixel_clock = (gInfo.sharedInfo->bootWidth
			* gInfo.sharedInfo->bootHeight * 60) / 1000;
		targetMode.timing.h_display = gInfo.sharedInfo->bootWidth;
		targetMode.timing.h_sync_start = targetMode.timing.h_display + 16;
		targetMode.timing.h_sync_end = targetMode.timing.h_sync_start + 96;
		targetMode.timing.h_total = targetMode.timing.h_sync_end + 48;
		targetMode.timing.v_display = gInfo.sharedInfo->bootHeight;
		targetMode.timing.v_sync_start = targetMode.timing.v_display + 1;
		targetMode.timing.v_sync_end = targetMode.timing.v_sync_start + 3;
		targetMode.timing.v_total = targetMode.timing.v_sync_end + 32;
		targetMode.timing.flags = 0;

		targetMode.space = (gInfo.sharedInfo->bootDepth == 16)
			? B_RGB16 : B_RGB32;
		targetMode.virtual_width = targetMode.timing.h_display;
		targetMode.virtual_height = targetMode.timing.v_display;
		targetMode.h_display_start = 0;
		targetMode.v_display_start = 0;
		targetMode.flags = 0;
		if (gInfo.sharedInfo->settings.hardcursor)
			targetMode.flags |= B_HARDWARE_CURSOR;
	} else if (gInfo.modeCount > 0) {
		targetMode = gInfo.modeList[0];
	}

	if (targetMode.timing.h_display > 0)
		xgi_set_display_mode(&targetMode);

	return B_OK;
}

void
xgi_uninit_accelerant(void)
{
	if (gInfo.sharedInfo != NULL && !gInfo.isClone)
		gInfo.sharedInfo->accelerantInUse = false;

	release_common();

	/* The owning instance's deviceFD belongs to whoever called
	 * xgi_init_accelerant() (app_server passes its own fd in) - not ours
	 * to close. A clone opened it itself in xgi_clone_accelerant(), so
	 * it's ours to close here, same as radeon_hd/intel_extreme's
	 * uninit_common(). Not done in release_common() itself: that helper
	 * is also called from init_common()'s own failure path, where
	 * xgi_clone_accelerant() already closes the fd on a non-B_OK return -
	 * closing it twice there would be a double-close. */
	if (gInfo.isClone) {
		close(gInfo.deviceFD);
		gInfo.deviceFD = -1;
	}
}

status_t
xgi_clone_accelerant(void* data)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "/dev/%s", (const char*)data);

	int fd = open(path, O_RDWR);
	if (fd < 0)
		return errno;

	status_t status = init_common(fd, true);
	if (status != B_OK) {
		close(fd);
		return status;
	}

	return B_OK;
}

ssize_t
xgi_accelerant_clone_info_size(void)
{
	return B_PATH_NAME_LENGTH;
}

void
xgi_get_accelerant_clone_info(void* data)
{
	strlcpy((char*)data, gInfo.sharedInfo->deviceName, B_PATH_NAME_LENGTH);
}

status_t
xgi_get_accelerant_device_info(accelerant_device_info* adi)
{
	adi->version = B_ACCELERANT_VERSION;
	strlcpy(adi->name, gInfo.sharedInfo->chipName, sizeof(adi->name));
	strlcpy(adi->chipset, "XGI Volari", sizeof(adi->chipset));
	snprintf(adi->serial_no, sizeof(adi->serial_no), "Rev 0x%02x",
		gInfo.sharedInfo->revision);
	adi->memory = gInfo.sharedInfo->frameBufferSize;
	adi->dac_speed = gInfo.sharedInfo->maxPixelClock;
	return B_OK;
}

sem_id
xgi_accelerant_retrace_semaphore(void)
{
	return B_ERROR;
}

extern "C" void*
get_accelerant_hook(uint32 feature, void* data)
{
	(void)data;

	/* On some boards BAR1 (the MMIO aperture behind hardware cursor, the
	 * 2D engine and overlay) is enumerated correctly but never actually
	 * responds - see the SharedInfo::regsResponsive comment in
	 * DriverInterface.h. When that happens these hooks are left
	 * unimplemented (NULL) rather than handed out broken, so app_server
	 * falls back to its generic software cursor/blit paths instead of
	 * silently doing nothing. Modesetting is unaffected: it goes through
	 * BAR2 I/O ports, not this aperture. */
	bool mmioOk = gInfo.sharedInfo != NULL && gInfo.sharedInfo->regsResponsive;

	switch (feature) {
		/* Accelerant Initialization */
		case B_INIT_ACCELERANT:
			return (void*)xgi_init_accelerant;
		case B_UNINIT_ACCELERANT:
			return (void*)xgi_uninit_accelerant;
		case B_CLONE_ACCELERANT:
			return (void*)xgi_clone_accelerant;
		case B_ACCELERANT_CLONE_INFO_SIZE:
			return (void*)xgi_accelerant_clone_info_size;
		case B_GET_ACCELERANT_CLONE_INFO:
			return (void*)xgi_get_accelerant_clone_info;
		case B_GET_ACCELERANT_DEVICE_INFO:
			return (void*)xgi_get_accelerant_device_info;
		case B_ACCELERANT_RETRACE_SEMAPHORE:
			return (void*)xgi_accelerant_retrace_semaphore;

		/* Display Modes */
		case B_ACCELERANT_MODE_COUNT:
			return (void*)xgi_accelerant_mode_count;
		case B_GET_MODE_LIST:
			return (void*)xgi_get_mode_list;
		case B_PROPOSE_DISPLAY_MODE:
			return (void*)xgi_propose_display_mode;
		case B_SET_DISPLAY_MODE:
			return (void*)xgi_set_display_mode;
		case B_GET_DISPLAY_MODE:
			return (void*)xgi_get_display_mode;
		case B_GET_FRAME_BUFFER_CONFIG:
			return (void*)xgi_get_frame_buffer_config;
		case B_GET_PIXEL_CLOCK_LIMITS:
			return (void*)xgi_get_pixel_clock_limits;
		case B_MOVE_DISPLAY:
			return (void*)xgi_move_display_area;
		case B_GET_TIMING_CONSTRAINTS:
			return (void*)xgi_get_timing_constraints;
		case B_SET_INDEXED_COLORS:
			return (void*)xgi_set_indexed_colors;
		case B_DPMS_CAPABILITIES:
			return (void*)xgi_dpms_capabilities;
		case B_DPMS_MODE:
			return (void*)xgi_dpms_mode;
		case B_SET_DPMS_MODE:
			return (void*)xgi_set_dpms_mode;
		case B_GET_PREFERRED_DISPLAY_MODE:
			return (void*)xgi_get_preferred_mode;
		case B_GET_EDID_INFO:
			return (void*)xgi_get_edid_info;

		/* Hardware Cursor */
		case B_MOVE_CURSOR:
			return mmioOk ? (void*)xgi_move_cursor : NULL;
		case B_SET_CURSOR_SHAPE:
			return mmioOk ? (void*)xgi_set_cursor_shape : NULL;
		case B_SHOW_CURSOR:
			return mmioOk ? (void*)xgi_show_cursor : NULL;
		case B_SET_CURSOR_BITMAP:
			/* Disabled for now, see Cursor.cpp. */
			return NULL;

		/* 2D Acceleration Engine */
		case B_ACCELERANT_ENGINE_COUNT:
			return mmioOk ? (void*)xgi_accelerant_engine_count : NULL;
		case B_ACQUIRE_ENGINE:
			return mmioOk ? (void*)xgi_acquire_engine : NULL;
		case B_RELEASE_ENGINE:
			return mmioOk ? (void*)xgi_release_engine : NULL;
		case B_WAIT_ENGINE_IDLE:
			return mmioOk ? (void*)xgi_wait_engine_idle : NULL;
		case B_GET_SYNC_TOKEN:
			return mmioOk ? (void*)xgi_get_sync_token : NULL;
		case B_SYNC_TO_TOKEN:
			return mmioOk ? (void*)xgi_sync_to_token : NULL;
		case B_SCREEN_TO_SCREEN_BLIT:
			return mmioOk ? (void*)xgi_screen_to_screen_blit : NULL;
		case B_FILL_RECTANGLE:
			return mmioOk ? (void*)xgi_fill_rectangle : NULL;
		case B_INVERT_RECTANGLE:
			return mmioOk ? (void*)xgi_invert_rectangle : NULL;
		case B_FILL_SPAN:
			return mmioOk ? (void*)xgi_fill_span : NULL;

		/* Video Overlay */
		case B_OVERLAY_COUNT:
			return mmioOk ? (void*)xgi_overlay_count : NULL;
		case B_OVERLAY_SUPPORTED_SPACES:
			return mmioOk ? (void*)xgi_overlay_supported_spaces : NULL;
		case B_OVERLAY_SUPPORTED_FEATURES:
			return mmioOk ? (void*)xgi_overlay_supported_features : NULL;
		case B_ALLOCATE_OVERLAY_BUFFER:
			return mmioOk ? (void*)xgi_allocate_overlay_buffer : NULL;
		case B_RELEASE_OVERLAY_BUFFER:
			return mmioOk ? (void*)xgi_release_overlay_buffer : NULL;
		case B_GET_OVERLAY_CONSTRAINTS:
			return mmioOk ? (void*)xgi_get_overlay_constraints : NULL;
		case B_ALLOCATE_OVERLAY:
			return mmioOk ? (void*)xgi_allocate_overlay : NULL;
		case B_RELEASE_OVERLAY:
			return mmioOk ? (void*)xgi_release_overlay : NULL;
		case B_CONFIGURE_OVERLAY:
			return mmioOk ? (void*)xgi_configure_overlay : NULL;

		default:
			return NULL;
	}
}
