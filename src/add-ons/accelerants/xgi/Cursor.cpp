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
 * xgi_wait_vertical_retrace() below ports vWaitCRT1VerticalRetrace()
 * (xf86-video-xgi's xgi_dac.c:633-657), called from the same places
 * Volari_ShowCursor()/Volari_HideCursor() (xf86-video-xgi's xgi_cursor.c)
 * call it. xf86-video-xgi (https://gitlab.freedesktop.org/xorg/driver/
 * xf86-video-xgi; not vendored in this tree, nor in the haiku fork this
 * driver was ported from - see Ported-from trailers on the commit that
 * introduced it) is, per xgi_dac.c's and xgi_cursor.c's own headers,
 * copyright Thomas Winischhofer and licensed BSD-3-Clause. (An earlier
 * commit in this module's history mistakenly declared the whole module
 * MIT-licensed; it is not.)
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

#include <string.h>

/*
 * Porting of vWaitCRT1VerticalRetrace() (xf86-video-xgi's
 * xgi_dac.c:633-657): wait for a full retrace cycle (not yet in retrace
 * -> enters retrace -> exits retrace) via the standard VGA Input Status 1
 * register, bit 3 (IS_BIT_VERT_ACTIVE).
 *
 * xf86-video-xgi calls this from Volari_ShowCursor()/Volari_HideCursor()
 * (not from LoadCursorImage) - i.e. right after flipping the cursor
 * enable bit, matching xgi_show_cursor() here. If the hardware only
 * latches the enable/address bits at the next vblank, writing them
 * without ever waiting for one (as this code did before) could explain
 * why the cursor only shows up intermittently.
 *
 * Every in8()/out8() here is a GET_PIO/SET_PIO ioctl round-trip (see
 * accelerant.h), so polling this bit directly from here - up to 0x10000
 * times per phase, twice - cost up to ~131000 ioctl calls per show/hide.
 * The actual poll loop now runs in the kernel driver (XGI_WAIT_VRETRACE,
 * driver.cpp), bounded by wall-clock time instead of an iteration count;
 * this is a single ioctl regardless of how long the wait takes.
 */
static void
xgi_wait_vertical_retrace(void)
{
	XgiWaitVretrace wv;
	wv.magic = XGI_PRIVATE_DATA_MAGIC;
	ioctl(gInfo.deviceFD, XGI_WAIT_VRETRACE, &wv, sizeof(wv));
}

/*
 * XGI's hardware cursor does not accept BeOS' native (AND, XOR) mono
 * planes directly: the Xorg reference driver declares
 * HARDWARE_CURSOR_INVERT_MASK | HARDWARE_CURSOR_AND_SOURCE_WITH_MASK |
 * HARDWARE_CURSOR_SWAP_SOURCE_AND_MASK for this chip
 * (xf86-video-xgi's xgi_cursor.c:198-204), which describe a transform relative to
 * X11's own (source, mask) cursor convention - not BeOS' AND/XOR one.
 * Traced against the actual transform code (Xorg xf86HWCurs.c,
 * RealizeCursorInterleave0(), formerly xf86Cursor.c) to derive the
 * equivalent directly from BeOS' andMask/xorMask:
 *
 *   hw mask   = andMask            (1 = invisible, matches BeOS "and=1
 *                                    transparent" - no inversion needed:
 *                                    the flag inverts X11's opposite
 *                                    convention, which we never go
 *                                    through here)
 *   hw source = (~andMask) & (~xorMask)   (1 only at opaque+foreground
 *                                           pixels; 0 elsewhere, zeroed
 *                                           by the mask anywhere
 *                                           invisible, like
 *                                           AND_SOURCE_WITH_MASK asks)
 *
 * and SWAP_SOURCE_AND_MASK puts the mask plane first in each 16-byte row
 * (bytes 0-7), source second (bytes 8-15).
 */
static void
xgi_build_cursor_bitmap(uint16 width, uint16 height, const uint8* andMask,
	const uint8* xorMask, uint8* dst /* 1024 bytes: 64 rows * 16 bytes */)
{
	uint32 byteWidth = (width + 7) / 8;
	for (uint32 y = 0; y < 64; y++) {
		uint8* row = dst + y * 16;
		for (uint32 b = 0; b < 8; b++) {
			uint8 andByte = (y < height && b < byteWidth)
				? andMask[y * byteWidth + b] : 0xFF;
			uint8 xorByte = (y < height && b < byteWidth)
				? xorMask[y * byteWidth + b] : 0x00;
			uint8 mask = andByte;
			uint8 src = (uint8)(~andByte) & (uint8)(~xorByte);
#if XGI_CURSOR_SWAP_PLANES
			row[b] = mask;
			row[8 + b] = src;
#else
			row[b] = src;
			row[8 + b] = mask;
#endif
		}
	}
}

status_t
xgi_set_cursor_shape(uint16 width, uint16 height, uint16 hotX, uint16 hotY,
	uint8* andMask, uint8* xorMask)
{
	if (!gInfo.sharedInfo->settings.hardcursor) {
		debug_printf("xgi.accelerant: set_cursor_shape: REFUSED,"
			" hardcursor setting is off\n");
		return B_NOT_ALLOWED;
	}

	if (width > 64 || height > 64 || andMask == NULL || xorMask == NULL) {
		debug_printf("xgi.accelerant: set_cursor_shape: REFUSED, bad args"
			" %" B_PRIu16 "x%" B_PRIu16 " andMask=%p xorMask=%p\n",
			width, height, andMask, xorMask);
		return B_BAD_VALUE;
	}

	if (gInfo.frameBuffer == NULL) {
		debug_printf("xgi.accelerant: set_cursor_shape: REFUSED,"
			" frameBuffer is NULL\n");
		return B_NO_INIT;
	}

	uint8* cursorBuffer = gInfo.frameBuffer + gInfo.sharedInfo->cursorOffset;
	uint32 cursorBase = gInfo.sharedInfo->cursorOffset / 1024;

	gInfo.sharedInfo->cursor.hotX = hotX;
	gInfo.sharedInfo->cursor.hotY = hotY;
	gInfo.sharedInfo->cursor.width = width;
	gInfo.sharedInfo->cursor.height = height;

	/* Local copy, so a concurrent caller touching the original andMask/
	 * xorMask buffer (e.g. app_server reusing/freeing it from another
	 * thread) can't change what we convert mid-read. */
	uint8 localAnd[64 * 8];
	uint8 localXor[64 * 8];
	uint32 maskBytes = ((uint32)width + 7) / 8 * height;
	if (maskBytes > sizeof(localAnd))
		maskBytes = sizeof(localAnd);
	memcpy(localAnd, andMask, maskBytes);
	memcpy(localXor, xorMask, maskBytes);

	/*
	 * XGI 64x64 cursor image is 1024 bytes: 64 lines of 16 bytes each,
	 * as a (mask, source) pair per line - see xgi_build_cursor_bitmap().
	 */
	xgi_build_cursor_bitmap(width, height, localAnd, localXor, cursorBuffer);

	/* Program cursor address in MMIO 0x8500 */
	uint32 ctrl = read32(XGI_REG_CURSOR_CTRL);
	ctrl &= 0xF0FE0000;
	ctrl |= (cursorBase & 0x1FFFF);
	write32(XGI_REG_CURSOR_CTRL, ctrl);

	/* Set standard cursor colors: White BG, Black FG */
	write32(XGI_REG_CURSOR_BG, 0x00FFFFFF);
	write32(XGI_REG_CURSOR_FG, 0x00000000);

	/* Update position with hot spot applied */
	xgi_move_cursor(gInfo.sharedInfo->cursor.x, gInfo.sharedInfo->cursor.y);

	debug_printf("xgi.accelerant: set_cursor_shape: done, %" B_PRIu16 "x%"
		B_PRIu16 " hot=(%" B_PRIu16 ",%" B_PRIu16 ") cursorBase=0x%" B_PRIx32
		" ctrl_after=0x%08" B_PRIx32 " visible=%d\n",
		width, height, hotX, hotY, cursorBase,
		read32(XGI_REG_CURSOR_CTRL), gInfo.sharedInfo->cursor.visible);

	return B_OK;
}

void
xgi_move_cursor(uint16 x, uint16 y)
{
	if (!gInfo.sharedInfo->settings.hardcursor) {
		debug_printf("xgi.accelerant: move_cursor: REFUSED,"
			" hardcursor setting is off\n");
		return;
	}

	gInfo.sharedInfo->cursor.x = x;
	gInfo.sharedInfo->cursor.y = y;

	int32 posX = (int32)x - (int32)gInfo.sharedInfo->cursor.hotX;
	int32 posY = (int32)y - (int32)gInfo.sharedInfo->cursor.hotY;

	uint8 presetX = 0;
	uint8 presetY = 0;

	if (posX < 0) {
		presetX = (uint8)(-posX);
		posX = 0;
	}
	if (posY < 0) {
		presetY = (uint8)(-posY);
		posY = 0;
	}

	write32(XGI_REG_CURSOR_X, ((uint32)posX & 0xFFFF) | ((uint32)presetX << 16));
	write32(XGI_REG_CURSOR_Y, ((uint32)posY & 0xFFFF) | ((uint32)presetY << 16));
}

void
xgi_show_cursor(bool isVisible)
{
	if (!gInfo.sharedInfo->settings.hardcursor) {
		debug_printf("xgi.accelerant: show_cursor: REFUSED,"
			" hardcursor setting is off (isVisible=%d)\n", isVisible);
		return;
	}

	uint32 ctrlBefore = read32(XGI_REG_CURSOR_CTRL);
	uint32 ctrl = ctrlBefore;
	uint32 cursorBase = gInfo.sharedInfo->cursorOffset / 1024;

	if (isVisible) {
		ctrl &= 0x00FE0000;
		ctrl |= XGI_CURSOR_ENABLE | (cursorBase & 0x1FFFF);
		write32(XGI_REG_CURSOR_CTRL, ctrl);
		xgi_move_cursor(gInfo.sharedInfo->cursor.x, gInfo.sharedInfo->cursor.y);
	} else {
		ctrl &= ~XGI_CURSOR_ENABLE;
		write32(XGI_REG_CURSOR_CTRL, ctrl);
	}

	gInfo.sharedInfo->cursor.visible = isVisible;

	/* xf86-video-xgi's xgi_cursor.c:68,82 - Volari_ShowCursor/HideCursor both wait
	 * for a full retrace cycle right after flipping the enable bit. */
	xgi_wait_vertical_retrace();

	debug_printf("xgi.accelerant: show_cursor: isVisible=%d ctrl_before=0x%08"
		B_PRIx32 " ctrl_after=0x%08" B_PRIx32 "\n", isVisible, ctrlBefore,
		read32(XGI_REG_CURSOR_CTRL));
}

#if 0
/* Disabled for now: RenkuOS does not enable the color-bitmap hardware
 * cursor (B_SET_CURSOR_BITMAP) on these older cards. Kept here, out of
 * the build, in case it is revisited later. */
status_t
xgi_set_cursor_bitmap(uint16 width, uint16 height, uint16 hotX, uint16 hotY,
	color_space space, uint16 bytesPerRow, const uint8* bitmapData)
{
	if (!gInfo.sharedInfo->settings.hardcursor) {
		debug_printf("xgi.accelerant: set_cursor_bitmap: REFUSED,"
			" hardcursor setting is off\n");
		return B_NOT_ALLOWED;
	}

	uint32 opaqueCount = 0, sampleAlpha = 0, sampleB = 0, sampleG = 0,
		sampleR = 0;
	if (bitmapData != NULL && width > 0 && height > 0) {
		/* Sample the pixel at (width/2, height/2) for the log line below,
		 * regardless of what the full conversion decides. */
		const uint8* p = bitmapData + (height / 2) * bytesPerRow
			+ (width / 2) * 4;
		sampleB = p[0];
		sampleG = p[1];
		sampleR = p[2];
		sampleAlpha = p[3];
	}
	debug_printf("xgi.accelerant: set_cursor_bitmap: %" B_PRIu16 "x%" B_PRIu16
		" hot=(%" B_PRIu16 ",%" B_PRIu16 ") space=0x%" B_PRIx32
		" bpr=%" B_PRIu16 " centerPixel(BGRA)=%" B_PRIu32 ",%" B_PRIu32
		",%" B_PRIu32 ",%" B_PRIu32 "\n",
		width, height, hotX, hotY, (uint32)space, bytesPerRow,
		sampleB, sampleG, sampleR, sampleAlpha);

	if (width > 64 || height > 64 || bitmapData == NULL) {
		debug_printf("xgi.accelerant: set_cursor_bitmap: REFUSED, bad args"
			" %" B_PRIu16 "x%" B_PRIu16 " bitmapData=%p\n",
			width, height, bitmapData);
		return B_BAD_VALUE;
	}

	/* Only B_RGBA32/B_RGB32 (memory order BGRA, GraphicsDefs.h) are
	 * converted below. Anything else must fail rather than silently hand
	 * xgi_set_cursor_shape() an all-transparent mask (the previous
	 * behaviour here: unhandled formats left andMask at its all-0xFF
	 * default, making the cursor fully invisible) - returning B_BAD_VALUE
	 * makes app_server fall back to its software cursor instead. */
	if (space != B_RGBA32 && space != B_RGB32) {
		debug_printf("xgi.accelerant: set_cursor_bitmap: unsupported"
			" color_space 0x%" B_PRIx32 " (%" B_PRIu16 "x%" B_PRIu16
			"), falling back to SW cursor\n",
			(uint32)space, width, height);
		return B_BAD_VALUE;
	}

	uint8 andMask[64 * 8];
	uint8 xorMask[64 * 8];
	memset(andMask, 0xFF, sizeof(andMask));
	memset(xorMask, 0x00, sizeof(xorMask));

	uint32 byteWidth = (width + 7) / 8;

	for (uint16 y = 0; y < height; y++) {
		const uint8* srcRow = bitmapData + y * bytesPerRow;
		uint8* andRow = andMask + y * byteWidth;
		uint8* xorRow = xorMask + y * byteWidth;

		for (uint16 x = 0; x < width; x++) {
			uint8 byteIdx = x / 8;
			uint8 bitMask = 0x80 >> (x % 8);

			/* B_RGBA32/B_RGB32 memory order is B,G,R,A (BGRA) - see
			 * GraphicsDefs.h. p[0]=Blue, p[1]=Green, p[2]=Red, p[3]=Alpha. */
			const uint8* p = srcRow + x * 4;
			uint8 alpha = (space == B_RGBA32) ? p[3] : 0xFF;
			if (alpha < 128) {
				/* Transparent: AND=1, XOR=0 */
				andRow[byteIdx] |= bitMask;
				xorRow[byteIdx] &= ~bitMask;
			} else {
				/* Opaque: AND=0 */
				opaqueCount++;
				andRow[byteIdx] &= ~bitMask;
				/* Luminance (Rec. 601, BGRA order: p[0]=B,p[1]=G,p[2]=R) */
				uint32 luma = (uint32)p[2] * 299 + (uint32)p[1] * 587
					+ (uint32)p[0] * 114;
				if (luma > 128000)
					xorRow[byteIdx] &= ~bitMask; /* White (BG) */
				else
					xorRow[byteIdx] |= bitMask;  /* Black (FG) */
			}
		}
	}

	debug_printf("xgi.accelerant: set_cursor_bitmap: %" B_PRIu32
		" opaque px out of %" B_PRIu32 "\n", opaqueCount,
		(uint32)width * height);

	return xgi_set_cursor_shape(width, height, hotX, hotY, andMask, xorMask);
}
#endif /* 0 */
