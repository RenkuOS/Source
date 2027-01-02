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
 * SPDX-License-Identifier: BSD-3-Clause AND HPND
 *
 * init_command_queue() below ports Volari_InitCmdQueue() from the
 * upstream XFree86/X.Org xf86-video-xgi reference driver
 * (https://gitlab.freedesktop.org/xorg/driver/xf86-video-xgi; not
 * vendored in this tree, nor in the haiku fork this driver was ported
 * from - see Ported-from trailers on the commit that introduced it),
 * xgi_accel.c:106-257, which is Copyright (C) 1998, 1999 by Alan
 * Hourihane, Wigan, England (parts Copyright (C) 2001-2004 Thomas
 * Winischhofer). Upstream's own comment calls this "the XFree86
 * license," but that line was added in 2006 - three years after
 * XFree86 introduced a materially different "License 1.1" with a
 * GPLv2-incompatible acknowledgment clause. The permission text
 * actually written in 1998-99, reproduced below, predates and lacks
 * that clause: it is the license SPDX catalogs as HPND, not
 * XFree86-1.1. The XGI_WAIT_VRETRACE ioctl ports
 * vWaitCRT1VerticalRetrace() (xgi_dac.c:633-657), and
 * VOLARI_CURSOR_SHAPE_SIZE/maxPixelClock reference xgi.h:453 and the
 * compute_vclk() range (xgi_dac.c:66-167); those are Copyright (C)
 * 2001-2004 Thomas Winischhofer and licensed BSD-3-Clause. Neither
 * license is MIT (an earlier commit in this module's history
 * mistakenly declared the whole module MIT-licensed; it is not).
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
 *
 * The HPND license notice governing xf86-video-xgi's xgi_accel.c (Copyright
 * (C) 1998, 1999 by Alan Hourihane, Wigan, England; parts Copyright (C)
 * 2001-2004 Thomas Winischhofer; written by Alan Hourihane, Mike
 * Chapman, Juanjo Santamarta, Mitani Hiroshi, David Thomas, Thomas
 * Winischhofer):
 *
 * Permission to use, copy, modify, distribute, and sell this software and
 * its documentation for any purpose is hereby granted without fee,
 * provided that the above copyright notice appears in all copies and that
 * both that copyright notice and this permission notice appear in
 * supporting documentation, and that the name of the copyright holder not
 * be used in advertising or publicity pertaining to distribution of the
 * software without specific, written prior permission. The copyright
 * holder makes no representations about the suitability of this software
 * for any purpose. It is provided "as is" without expressed or implied
 * warranty.
 *
 * THE COPYRIGHT HOLDER DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS
 * SOFTWARE, INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND
 * FITNESS. IN NO EVENT SHALL THE COPYRIGHT HOLDER BE LIABLE FOR ANY
 * SPECIAL, INDIRECT OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER
 * RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF
 * CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <boot_item.h>
#include <frame_buffer_console.h>
#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>
#include <driver_settings.h>
#include <graphic_driver.h>
#include <lock.h>
#include <util/AutoLock.h>
#include <malloc.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <vm/vm.h>
#include <vesa_info.h>

#include "DriverInterface.h"

#define MAX_DEVICES 8
#define XGI_TRACE(x...) dprintf("xgi.driver: " x)

int32 api_version = B_CUR_DRIVER_API_VERSION;

struct DeviceInfo {
	uint32		openCount;
	area_id		sharedArea;
	SharedInfo*	sharedInfo;
	vuint8*		regs;
	pci_info	pciInfo;
	char		name[B_PATH_NAME_LENGTH];
	/* Relocated I/O window (BAR2), kernel-private copy. The SharedInfo
	 * fields of the same name live in an area the accelerant clones
	 * B_READ_AREA | B_WRITE_AREA (see XGI_GET_PRIVATE_DATA) - any process
	 * that can open this device can clone that area and overwrite them,
	 * so xgi_pio_port_allowed() must check against this copy instead,
	 * never against device->sharedInfo->ioBase/ioSize. */
	uint16		ioBase;
	uint16		ioSize;
	/* Kernel-private copies of the area/semaphore IDs this driver itself
	 * created, for the kernel's own teardown (unmap_device(),
	 * uninit_device()) - same reasoning as ioBase/ioSize above: the
	 * same-named fields in SharedInfo live in a clone-writable area, so
	 * a program could overwrite them and make the kernel delete_area()/
	 * delete_sem() an id it doesn't own instead of its own resources. */
	area_id		regsArea;
	area_id		frameBufferArea;
	sem_id		engineLockSem;
};

static DeviceInfo		gDeviceInfo[MAX_DEVICES];
static const char*		gDeviceNames[MAX_DEVICES + 1];
static pci_module_info*	gPCI;

/* Serializes the "check openCount, init/uninit_device, update openCount"
 * sequence in device_open()/device_free() across all devices. Without it,
 * two concurrent opens/closes of the same device could race past the
 * openCount == 0 check together (double init_device()) or past the
 * decrement-to-zero check together (uninit_device() torn down under a
 * handle still relying on sharedInfo/regs/frameBuffer). */
static mutex gDeviceOpenLock = MUTEX_INITIALIZER("xgi device open/close");

static xgi_settings gSettings = {
	XGI_ACCELERANT_NAME,
	true,
	false
};

static struct {
	uint16 deviceID;
	uint32 chipType;
	const char* name;
} kSupportedChips[] = {
	{ PCI_CHIP_XGIXG20, XGI_XG20, "XGI Volari Z7/Z9" },
	{ PCI_CHIP_XGIXG21, XGI_XG21, "XGI Volari Z9s/Z9m" },
	{ PCI_CHIP_XGIXG27, XGI_XG27, "XGI Volari Z11/Z11M" },
	{ PCI_CHIP_XGIXG40, XGI_XG40, "XGI Volari V3XT/V5/V8" },
	{ PCI_CHIP_XGIXG41, XGI_XG41, "XGI Volari V3/V5" },
	{ PCI_CHIP_XGIXG42, XGI_XG42, "XGI Volari XG42" },
	{ PCI_CHIP_XGIXG47, XGI_XG47, "XGI Volari 8300 (XP10)" },
	{ 0, 0, NULL }
};

static status_t device_open(const char* name, uint32 flags, void** cookie);
static status_t device_close(void* cookie);
static status_t device_free(void* cookie);
static status_t device_ioctl(void* cookie, uint32 msg, void* buf, size_t len);
static status_t device_read(void* cookie, off_t pos, void* buf, size_t* len);
static status_t device_write(void* cookie, off_t pos, const void* buf, size_t* len);

static device_hooks sDeviceHooks = {
	device_open,
	device_close,
	device_free,
	device_ioctl,
	device_read,
	device_write,
	NULL,
	NULL,
	NULL,
	NULL
};

static void
load_settings(void)
{
	void* handle = load_driver_settings("xgi.settings");
	if (handle != NULL) {
		gSettings.hardcursor = get_driver_boolean_parameter(
			handle, "hardcursor", gSettings.hardcursor, gSettings.hardcursor);
		gSettings.turboqueue = get_driver_boolean_parameter(
			handle, "turboqueue", gSettings.turboqueue, gSettings.turboqueue);

		const char* accelerant = get_driver_parameter(
			handle, "accelerant", gSettings.accelerant, gSettings.accelerant);
		if (accelerant != NULL)
			strlcpy(gSettings.accelerant, accelerant, sizeof(gSettings.accelerant));

		unload_driver_settings(handle);
	}
}

static area_id
map_physical(const char* name, phys_addr_t address, size_t size,
	uint32 allocSpec, uint32 protection, void** virtualAddress)
{
	*virtualAddress = NULL;
	size = (size + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);
	return map_physical_memory(name, address, size, allocSpec, protection,
		virtualAddress);
}

static void
unlock_and_detect_vram(DeviceInfo& device, uint32& frameBufferSize)
{
	uint16 relIO = device.pciInfo.u.h0.base_registers[2] & 0xFFFC;
	uint16 srIndexPort = (relIO != 0) ? (relIO + 0x44) : 0x3C4;
	uint16 srDataPort = srIndexPort + 1;

	/* Unlock registers with key 0x86 in SR05 */
	out8(0x05, srIndexPort);
	out8(0x86, srDataPort);

	/* Enable 2D accelerator in SR1E */
	out8(0x1E, srIndexPort);
	uint8 sr1e = in8(srDataPort);
	out8(0x1E, srIndexPort);
	out8(sr1e | 0xDA, srDataPort);

	/* Read SR14 for memory configuration */
	out8(0x14, srIndexPort);
	uint8 memConfig = in8(srDataPort);

	uint32 detectedSize = 0;
	switch (memConfig >> 4) {
		case 8: detectedSize = 256 * 1024 * 1024; break;
		case 7: detectedSize = 128 * 1024 * 1024; break;
		case 6: detectedSize = 64 * 1024 * 1024; break;
		case 5: detectedSize = 32 * 1024 * 1024; break;
		case 4: detectedSize = 16 * 1024 * 1024; break;
		case 3: detectedSize = 8 * 1024 * 1024; break;
		default:
			detectedSize = 0;
			break;
	}

	if (detectedSize > 0)
		frameBufferSize = detectedSize;

	XGI_TRACE("SR14 memConfig=0x%02x -> detected VRAM: %" B_PRIu32 " MB\n",
		memConfig, frameBufferSize / (1024 * 1024));
}

#define VOLARI_CURSOR_SHAPE_SIZE	(64 * 64 * 4)	/* xf86-video-xgi's xgi.h:453 */

/*
 * Porting of Volari_InitCmdQueue (xf86-video-xgi's xgi_accel.c:106-257).
 * The Volari BitBlt engine is fed through a ring buffer in VRAM, not
 * direct MMIO register pokes - see the SharedInfo::cmdQueue comment in
 * DriverInterface.h for why this turned out to matter for the cursor too.
 *
 * xf86-video-xgi distinguishes PCI_CHIP_XGIXG20 (64-bit/2-word queue
 * entries) from every other chip (128-bit/4-word entries, with 2
 * GR_NIL_CMD padding words). That project's table only lists XG20 and
 * XG40 explicitly; XG21/XG27
 * are newer revisions of the same "Z" lineage as XG20 and are assumed to
 * share its entry format here, while XG40/41/42/47 ("V" lineage) use the
 * 4-word format - this assumption is verified on real hardware for XG20
 * only (18ca:0020).
 */
static void
init_command_queue(DeviceInfo& device, uint32 vramSize)
{
	SharedInfo& shared = *device.sharedInfo;
	uint16 relIO = device.pciInfo.u.h0.base_registers[2] & 0xFFFC;
	uint16 srIndex = (relIO != 0) ? (relIO + 0x44) : 0x3C4;
	uint16 srData = srIndex + 1;
	uint16 crIndex = (relIO != 0) ? (relIO + 0x54) : 0x3D4;
	uint16 crData = crIndex + 1;

	bool is64BitEntry = (shared.chipType == XGI_XG20
		|| shared.chipType == XGI_XG21 || shared.chipType == XGI_XG27);

	/* refcode's switch(cmdQueueSize) only hits its "case 128*1024:
	 * ulSR26=0x44" branch from a *second* call onward (cmdQueueSize
	 * starts at 0, so the first call always falls to "default:", which
	 * sets up 128KB/512KB but leaves ulSR26 at the literal 0x40 that
	 * only happens to be correct for the 512KB/V-series case). Xorg
	 * calls Volari_EnableAccelerator on every mode switch, so it never
	 * runs on the "wrong" first-call value in practice; we only call
	 * this once, so we use the size's real encoding directly instead of
	 * reproducing that first-call quirk. */
	uint32 queueSize = is64BitEntry ? (128 * 1024) : (512 * 1024);
	uint8 sr26Value = is64BitEntry ? 0x44 : 0x40;
	uint32 queueOffset = (vramSize > queueSize) ? (vramSize - queueSize) : 0;

	/* CR55 is saved/masked around the reset, then restored - refcode
	 * doesn't document what it gates here. */
	out8(0x55, crIndex);
	uint8 cr55 = in8(crData);
	out8(0x55, crIndex);
	out8(cr55 & 0x33, crData);

	/* Reset the command queue (SR26 bit 0) before reconfiguring it. */
	out8(0x26, srIndex);
	uint8 sr26Cur = in8(srData);
	out8(0x26, srIndex);
	out8(sr26Cur | 0x01, srData);

	/* Enable with size encoding. */
	out8(0x26, srIndex);
	out8(sr26Value, srData);

	/* MMIO 0x85C8 (hardware read pointer) reads back as 0xFFFFFFFF here
	 * too - same unreliable-read block as XGI_REG_CURSOR_CTRL. Seeding
	 * the write pointer from that ("initial WP = RP", as refcode does)
	 * produced swWP=0xFFFFFFFF & sizeMask = size-1, i.e. the *last*
	 * byte of the ring - not a multiple of the entry size, so the very
	 * first queued entry overran the ring (and the mapped framebuffer
	 * right behind it) by a few bytes and crashed app_server. Seed both
	 * sides at a known-good, aligned 0 instead of trusting that read. */
	if (device.regs != NULL) {
		*(vuint32*)(device.regs + 0x85C4) = 0;	/* initial WP = 0 */
		*(vuint32*)(device.regs + 0x85C0) = queueOffset;	/* ring base */
	}

	out8(0x55, crIndex);
	out8(cr55, crData);

	shared.cmdQueue.offset = queueOffset;
	shared.cmdQueue.size = queueSize;
	shared.cmdQueue.sizeMask = queueSize - 1;
	shared.cmdQueue.swWP = 0;

	/* refcode (Volari_InitCmdQueue, xgi_accel.c:248-254) issues one more
	 * command right after enabling the queue, but only for
	 * PCI_CHIP_XGIXG40: clear MMIO 0x8240 bit 10 ("Disable Dual Pipe").
	 * XG20/21/27/41/42/47 never get this from refcode either, so it's
	 * intentionally limited to XG40 here too - without it the dual
	 * rendering pipeline some V3XT/V5/V8 boards have stays active and
	 * the engine can produce incorrect/corrupted output. */
	if (shared.chipType == XGI_XG40 && shared.frameBuffer != NULL) {
		const uint32 kGrSkpcHeader = 0x16800000u;
		const uint32 kGrNilCmd = 0x168F0000u;
		uint32 entrySize = is64BitEntry ? 8 : 16;	/* 2 or 4 words */
		if (queueOffset + entrySize <= shared.frameBufferSize) {
			uint8* slot = shared.frameBuffer + queueOffset;
			*(vuint32*)(slot + 0) = kGrSkpcHeader + 0x8240;
			*(vuint32*)(slot + 4) = (1u << 10);	/* D[10] = 1 */
			if (!is64BitEntry) {
				*(vuint32*)(slot + 8) = kGrNilCmd;
				*(vuint32*)(slot + 12) = kGrNilCmd;
			}
			shared.cmdQueue.swWP = entrySize;
			if (device.regs != NULL)
				*(vuint32*)(device.regs + 0x85C4) = shared.cmdQueue.swWP;
		}
	}

	XGI_TRACE("init_command_queue: offset=0x%" B_PRIx32 " size=%" B_PRIu32
		" sr26=0x%02x entry64bit=%d\n", queueOffset, queueSize, sr26Value,
		is64BitEntry);
}

static status_t
map_device(DeviceInfo& device)
{
	SharedInfo& shared = *device.sharedInfo;
	const pci_info& pciInfo = device.pciInfo;

	phys_addr_t fbBase = pciInfo.u.h0.base_registers[0];
	size_t fbSize = pciInfo.u.h0.base_register_sizes[0];
	phys_addr_t regsBase = pciInfo.u.h0.base_registers[1];
	size_t regsSize = pciInfo.u.h0.base_register_sizes[1];

	if (fbSize == 0)
		fbSize = 32 * 1024 * 1024;
	if (regsSize == 0)
		regsSize = 128 * 1024;

	uint32 vramSize = fbSize;
	unlock_and_detect_vram(device, vramSize);

	/* SR14 can report more VRAM than BAR0 actually apertures (e.g. a board
	 * with less VRAM physically wired than the chip's memory-config field
	 * supports, or a BIOS/bridge that sized BAR0 down). Mapping more than
	 * the BAR's own size reads/writes physical memory beyond the aperture -
	 * whatever happens to be next in the PCI address space - instead of
	 * failing cleanly. */
	if (vramSize > fbSize) {
		XGI_TRACE("map_device: SR14 reports %" B_PRIu32 " MB but BAR0 is only "
			"%" B_PRIu32 " MB - capping to BAR0 size\n",
			(uint32)(vramSize / (1024 * 1024)), (uint32)(fbSize / (1024 * 1024)));
		vramSize = fbSize;
	}

	XGI_TRACE("map_device BAR0 fb=0x%" B_PRIxPHYSADDR " size=%" B_PRIu32
		" BAR1 regs=0x%" B_PRIxPHYSADDR " size=%" B_PRIu32 "\n",
		fbBase, (uint32)vramSize, regsBase, (uint32)regsSize);

	/* MMIO registers must be uncached, explicitly: B_ANY_KERNEL_ADDRESS
	 * alone already defaults to this, but relying on that silently meant
	 * a reader couldn't tell from this call alone why it's safe - without
	 * it (e.g. the default for B_ANY_KERNEL_BLOCK_ADDRESS below), this
	 * would map the same cacheable (write-back) type as normal RAM, so
	 * reads could return a stale CPU-cached snapshot instead of the live
	 * register value (writes still eventually reach the device via cache
	 * flush, which is why writes "worked" but reads never did). */
	shared.regsArea = map_physical("xgi regs", regsBase, regsSize,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA,
		(void**)&device.regs);
	if (shared.regsArea < B_OK)
		return shared.regsArea;
	device.regsArea = shared.regsArea;

	shared.regsPCI = regsBase;
	shared.regsSize = regsSize;

	shared.frameBufferArea = map_physical("xgi framebuffer", fbBase,
		vramSize, B_ANY_KERNEL_BLOCK_ADDRESS | B_WRITE_COMBINING_MEMORY,
		B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA,
		(void**)&shared.frameBuffer);
	if (shared.frameBufferArea < B_OK) {
		shared.frameBufferArea = map_physical("xgi framebuffer", fbBase,
			vramSize, B_ANY_KERNEL_BLOCK_ADDRESS,
			B_READ_AREA | B_WRITE_AREA | B_CLONEABLE_AREA,
			(void**)&shared.frameBuffer);
	}
	if (shared.frameBufferArea < B_OK) {
		delete_area(shared.regsArea);
		shared.regsArea = -1;
		device.regsArea = -1;
		device.regs = NULL;
		return shared.frameBufferArea;
	}
	device.frameBufferArea = shared.frameBufferArea;

	shared.frameBufferPCI = fbBase;
	shared.frameBufferSize = vramSize;
	device.ioBase = pciInfo.u.h0.base_registers[2] & 0xFFFC;
	device.ioSize = pciInfo.u.h0.base_register_sizes[2];
	shared.ioBase = device.ioBase;
	shared.ioSize = device.ioSize;

	init_command_queue(device, vramSize);

	/* On some boards (confirmed on an XG20 integrated into an OEM
	 * motherboard) BAR1 is enumerated correctly by the PCI bus manager but
	 * never actually responds - every register, across the whole
	 * aperture, reads back 0xFFFFFFFF regardless of chip state (PCI
	 * command/power-management state, SR1E engine-enable, writes
	 * immediately read back) - verified independently under another OS
	 * reading the identical physical address, so this is a hardware/BIOS
	 * POST limitation of that specific board, not something fixable here.
	 * XGI_REG_CURSOR_CTRL (0x8500) and the queue hardware read pointer
	 * (0x85C8) are both registers the refcode expects to read back as
	 * sane, bounded values on working hardware, never all-ones - so a
	 * passive read (no write, so this can't disturb a working chip) of
	 * both is enough to detect a dead aperture and gate hardware
	 * cursor/2D/overlay off cleanly instead of leaving them silently
	 * broken. Must run after init_command_queue(): that call is what
	 * enables the 0x85xx block in the first place (see the
	 * SharedInfo::cmdQueue comment in DriverInterface.h) - probing it any
	 * earlier reads 0xFFFFFFFF even on a perfectly healthy card and would
	 * misdiagnose it as dead. */
	shared.regsResponsive = (*(vuint32*)(device.regs + 0x8500) != 0xFFFFFFFF)
		|| (*(vuint32*)(device.regs + 0x85C8) != 0xFFFFFFFF);
	if (!shared.regsResponsive) {
		XGI_TRACE("map_device: BAR1 MMIO aperture is not responding - "
			"hardware cursor, 2D acceleration and overlay will be "
			"disabled\n");
	}

	/* refcode places the cursor shape buffer directly below the command
	 * queue (CursorOffset = cmdQueueOffset - VOLARI_CURSOR_SHAPE_SIZE,
	 * xgi_accel.c:218), not just "top of VRAM" on its own. */
	shared.cursorBufferSize = VOLARI_CURSOR_SHAPE_SIZE;
	shared.cursorOffset = (shared.cmdQueue.offset > shared.cursorBufferSize)
		? (shared.cmdQueue.offset - shared.cursorBufferSize) : 0;

	XGI_TRACE("map_device done: fbArea=%" B_PRId32 " regsArea=%" B_PRId32
		" cursorOffset=0x%" B_PRIx32 "\n",
		shared.frameBufferArea, shared.regsArea, shared.cursorOffset);

	return B_OK;
}

static void
unmap_device(DeviceInfo& device)
{
	SharedInfo& shared = *device.sharedInfo;
	XGI_TRACE("unmap_device %s\n", device.name);

	/* Delete by the kernel-private copies (device.regsArea/
	 * frameBufferArea), not the same-named SharedInfo fields: SharedInfo
	 * lives in an area the accelerant clones R/W, so a program could have
	 * overwritten those with an arbitrary area_id and made delete_area()
	 * tear down something this driver doesn't own. */
	if (device.regsArea >= B_OK)
		delete_area(device.regsArea);
	if (device.frameBufferArea >= B_OK)
		delete_area(device.frameBufferArea);

	device.regsArea = -1;
	device.frameBufferArea = -1;
	shared.regsArea = -1;
	shared.frameBufferArea = -1;
	shared.frameBuffer = NULL;
	device.regs = NULL;
}

static void
fill_boot_mode(SharedInfo& si)
{
	frame_buffer_boot_info* bootInfo = (frame_buffer_boot_info*)get_boot_item(
		FRAME_BUFFER_BOOT_INFO, NULL);
	if (bootInfo == NULL) {
		XGI_TRACE("fill_boot_mode: no FRAME_BUFFER_BOOT_INFO found\n");
		si.hasBootMode = false;
		return;
	}

	si.hasBootMode = true;
	si.bootWidth = bootInfo->width;
	si.bootHeight = bootInfo->height;
	si.bootDepth = bootInfo->depth;
	si.bootBytesPerRow = bootInfo->bytes_per_row;

	XGI_TRACE("fill_boot_mode: %" B_PRIu16 "x%" B_PRIu16 " depth=%" B_PRIu16
		" bpr=%" B_PRIu32 "\n",
		si.bootWidth, si.bootHeight, si.bootDepth, si.bootBytesPerRow);
}


static status_t
init_device(DeviceInfo& device)
{
	XGI_TRACE("init_device begin %s\n", device.name);

	char areaName[B_OS_NAME_LENGTH];
	snprintf(areaName, sizeof(areaName), "xgi_%04x_%04x_%02x%02x%02x shared",
		device.pciInfo.vendor_id, device.pciInfo.device_id, device.pciInfo.bus,
		device.pciInfo.device, device.pciInfo.function);

	device.sharedArea = create_area(areaName, (void**)&device.sharedInfo,
		B_ANY_KERNEL_ADDRESS,
		(sizeof(SharedInfo) + B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1),
		B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA | B_CLONEABLE_AREA);
	if (device.sharedArea < B_OK)
		return device.sharedArea;

	memset(device.sharedInfo, 0, sizeof(SharedInfo));
	device.sharedInfo->regsArea = -1;
	device.sharedInfo->frameBufferArea = -1;
	device.sharedInfo->modeArea = -1;
	device.sharedInfo->vendorID = device.pciInfo.vendor_id;
	device.sharedInfo->deviceID = device.pciInfo.device_id;
	device.sharedInfo->revision = device.pciInfo.revision;
	device.sharedInfo->bus = device.pciInfo.bus;
	device.sharedInfo->device = device.pciInfo.device;
	device.sharedInfo->function = device.pciInfo.function;
	/* Limit intrinsic to the PLL divider search (compute_vclk range,
	 * xf86-video-xgi's xgi_dac.c:66-167); not chip-family dependent. */
	device.sharedInfo->maxPixelClock = 250000;

	device.sharedInfo->colorSpaceCount = 3;
	device.sharedInfo->colorSpaces[0] = B_RGB32;
	device.sharedInfo->colorSpaces[1] = B_RGB16;
	device.sharedInfo->colorSpaces[2] = B_CMAP8;

	strlcpy(device.sharedInfo->deviceName, device.name,
		sizeof(device.sharedInfo->deviceName));

	/* Identify chip */
	device.sharedInfo->chipType = XGI_UNKNOWN;
	strlcpy(device.sharedInfo->chipName, "XGI Unknown",
		sizeof(device.sharedInfo->chipName));

	for (int i = 0; kSupportedChips[i].name != NULL; i++) {
		if (kSupportedChips[i].deviceID == device.pciInfo.device_id) {
			device.sharedInfo->chipType = kSupportedChips[i].chipType;
			strlcpy(device.sharedInfo->chipName, kSupportedChips[i].name,
				sizeof(device.sharedInfo->chipName));
			break;
		}
	}

	load_settings();
	memcpy(&device.sharedInfo->settings, &gSettings, sizeof(xgi_settings));

	/* Initialize 2D engine synchronization lock */
	device.sharedInfo->engine.lock.Init("xgi engine lock");
	device.sharedInfo->engine.count = 0;
	device.engineLockSem = device.sharedInfo->engine.lock.sem;

	status_t status = map_device(device);
	if (status != B_OK) {
		delete_area(device.sharedArea);
		device.sharedArea = -1;
		device.sharedInfo = NULL;
		return status;
	}

	fill_boot_mode(*device.sharedInfo);

	/* Check for bootloader EDID */
	edid1_info* bootEdid = (edid1_info*)get_boot_item(VESA_EDID_BOOT_INFO, NULL);
	if (bootEdid != NULL) {
		memcpy(&device.sharedInfo->edidInfo, bootEdid, sizeof(edid1_info));
		device.sharedInfo->hasEdid = true;
		XGI_TRACE("init_device: bootloader EDID found\n");
	} else {
		device.sharedInfo->hasEdid = false;
		XGI_TRACE("init_device: no bootloader EDID available\n");
	}
	return B_OK;
}

static void
uninit_device(DeviceInfo& device)
{
	XGI_TRACE("uninit_device %s\n", device.name);
	/* Delete by the kernel-private copy (device.engineLockSem), not
	 * device.sharedInfo->engine.lock.sem: that field lives in the same
	 * accelerant-clonable SharedInfo area as regsArea/frameBufferArea
	 * above, so it's subject to the same tampering. */
	if (device.engineLockSem >= B_OK) {
		delete_sem(device.engineLockSem);
		device.engineLockSem = -1;
	}
	if (device.sharedInfo != NULL)
		device.sharedInfo->engine.lock.sem = -1;
	unmap_device(device);
	if (device.sharedArea >= B_OK)
		delete_area(device.sharedArea);

	device.sharedArea = -1;
	device.sharedInfo = NULL;
}

status_t
init_hardware(void)
{
	XGI_TRACE("init_hardware begin\n");
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&gPCI) != B_OK)
		return B_ERROR;

	bool found = false;
	pci_info pciInfo;
	for (int32 index = 0; gPCI->get_nth_pci_info(index, &pciInfo) == B_OK; index++) {
		if (pciInfo.vendor_id != PCI_VENDOR_XGI)
			continue;

		for (int i = 0; kSupportedChips[i].name != NULL; i++) {
			if (kSupportedChips[i].deviceID == pciInfo.device_id) {
				found = true;
				XGI_TRACE("init_hardware: found %s (0x%04x:0x%04x)\n",
					kSupportedChips[i].name, pciInfo.vendor_id, pciInfo.device_id);
				break;
			}
		}
		if (found)
			break;
	}

	put_module(B_PCI_MODULE_NAME);
	XGI_TRACE("init_hardware result=%d\n", found);
	return found ? B_OK : ENODEV;
}

status_t
init_driver(void)
{
	XGI_TRACE("init_driver begin\n");
	if (get_module(B_PCI_MODULE_NAME, (module_info**)&gPCI) != B_OK)
		return B_ERROR;

	load_settings();

	/* gDeviceInfo is a static array, zero-initialized at load - that
	 * leaves sharedArea at 0 for every slot, which satisfies
	 * uninit_driver()'s "sharedArea >= B_OK" check (B_OK == 0) even for
	 * slots the probe below never finds a device for. uninit_driver()
	 * would then call uninit_device() on such a slot, whose sharedInfo
	 * is still NULL, and unmap_device() dereferences it unconditionally.
	 * Mark every slot "not initialized" up front so only the ones a
	 * device is actually found for below become eligible. */
	for (uint32 i = 0; i < MAX_DEVICES; i++)
		gDeviceInfo[i].sharedArea = -1;

	uint32 count = 0;
	pci_info pciInfo;
	for (int32 index = 0; count < MAX_DEVICES
			&& gPCI->get_nth_pci_info(index, &pciInfo) == B_OK; index++) {
		if (pciInfo.vendor_id != PCI_VENDOR_XGI)
			continue;

		bool supported = false;
		for (int i = 0; kSupportedChips[i].name != NULL; i++) {
			if (kSupportedChips[i].deviceID == pciInfo.device_id) {
				supported = true;
				break;
			}
		}
		if (!supported)
			continue;

		DeviceInfo& device = gDeviceInfo[count];
		memset(&device, 0, sizeof(DeviceInfo));
		device.sharedArea = -1;
		device.sharedInfo = NULL;
		device.regs = NULL;
		device.pciInfo = pciInfo;

		snprintf(device.name, sizeof(device.name), "graphics/%04x_%04x_%02x%02x%02x",
			pciInfo.vendor_id, pciInfo.device_id, pciInfo.bus, pciInfo.device,
			pciInfo.function);

		XGI_TRACE("init_driver found device[%u]=%s rev=0x%02x\n",
			(unsigned int)count, device.name, pciInfo.revision);

		gDeviceNames[count] = device.name;
		count++;
	}

	gDeviceNames[count] = NULL;
	if (count == 0) {
		XGI_TRACE("init_driver: no supported XGI devices found\n");
		put_module(B_PCI_MODULE_NAME);
		return ENODEV;
	}

	XGI_TRACE("init_driver done count=%u\n", (unsigned int)count);
	return B_OK;
}

void
uninit_driver(void)
{
	XGI_TRACE("uninit_driver\n");
	for (uint32 index = 0; index < MAX_DEVICES; index++) {
		if (gDeviceInfo[index].sharedArea >= B_OK)
			uninit_device(gDeviceInfo[index]);
	}
	put_module(B_PCI_MODULE_NAME);
}

const char**
publish_devices(void)
{
	return gDeviceNames;
}

device_hooks*
find_device(const char* name)
{
	for (uint32 index = 0; gDeviceNames[index] != NULL; index++) {
		if (strcmp(name, gDeviceNames[index]) == 0)
			return &sDeviceHooks;
	}
	return NULL;
}

static status_t
device_open(const char* name, uint32 flags, void** cookie)
{
	(void)flags;
	DeviceInfo* device = NULL;
	for (uint32 index = 0; gDeviceNames[index] != NULL; index++) {
		if (strcmp(name, gDeviceInfo[index].name) == 0) {
			device = &gDeviceInfo[index];
			break;
		}
	}
	if (device == NULL)
		return B_ENTRY_NOT_FOUND;

	MutexLocker locker(gDeviceOpenLock);

	if (device->openCount == 0) {
		/* Enable PCI Bus Mastering, Memory Space, and I/O Space */
		uint16 command = gPCI->read_pci_config(device->pciInfo.bus,
			device->pciInfo.device, device->pciInfo.function, PCI_command, 2);
		command |= (PCI_command_io | PCI_command_memory | PCI_command_master);
		gPCI->write_pci_config(device->pciInfo.bus, device->pciInfo.device,
			device->pciInfo.function, PCI_command, 2, command);

		status_t status = init_device(*device);
		if (status != B_OK)
			return status;
	}

	device->openCount++;
	*cookie = device;
	XGI_TRACE("device_open: %s (openCount=%u)\n", name, (unsigned int)device->openCount);
	return B_OK;
}

static status_t
device_close(void* cookie)
{
	(void)cookie;
	return B_OK;
}

static status_t
device_free(void* cookie)
{
	DeviceInfo* device = (DeviceInfo*)cookie;
	if (device == NULL)
		return B_BAD_VALUE;

	MutexLocker locker(gDeviceOpenLock);

	if (device->openCount > 0)
		device->openCount--;

	XGI_TRACE("device_free: %s (openCount=%u)\n", device->name,
		(unsigned int)device->openCount);

	if (device->openCount == 0)
		uninit_device(*device);

	return B_OK;
}

/* XGI_GET_PIO/XGI_SET_PIO let userland poke an arbitrary x86 I/O port by
 * number, guarded only by a magic-number check - that would otherwise let
 * any process that can open this device reach ports far outside the
 * graphics hardware (PCI config 0xCF8/0xCFC, disk controllers, etc). Limit
 * them to the standard VGA range and this device's own relocated I/O
 * window (BAR2). */
static bool
xgi_pio_port_allowed(DeviceInfo* device, uint16 port)
{
	if (port >= 0x3B0 && port <= 0x3DF)
		return true;

	uint16 ioBase = device->ioBase;
	uint16 ioSize = device->ioSize;
	if (ioSize != 0 && port >= ioBase && port < (uint32)ioBase + ioSize)
		return true;

	return false;
}

static status_t
device_ioctl(void* cookie, uint32 msg, void* buf, size_t len)
{
	DeviceInfo* device = (DeviceInfo*)cookie;
	if (device == NULL)
		return B_BAD_VALUE;

	switch (msg) {
		case XGI_GET_PRIVATE_DATA: {
			XgiGetPrivateData gpd;
			if (user_memcpy(&gpd, buf, sizeof(gpd)) != B_OK)
				return B_BAD_ADDRESS;
			if (gpd.magic != XGI_PRIVATE_DATA_MAGIC)
				return B_BAD_VALUE;
			gpd.sharedInfoArea = device->sharedArea;
			return user_memcpy(buf, &gpd, sizeof(gpd));
		}

		case B_GET_ACCELERANT_SIGNATURE: {
			if (user_strlcpy((char*)buf, device->sharedInfo->settings.accelerant, len) < B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}

		case XGI_DEVICE_NAME: {
			if (user_strlcpy((char*)buf, device->name, len) < B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}

		case XGI_GET_EDID: {
			if (!device->sharedInfo->hasEdid)
				return B_NAME_NOT_FOUND;
			if (len < sizeof(edid1_info))
				return B_BUFFER_OVERFLOW;
			return user_memcpy(buf, &device->sharedInfo->edidInfo, sizeof(edid1_info));
		}

		case XGI_GET_PIO: {
			XgiGetSetPIO pio;
			if (user_memcpy(&pio, buf, sizeof(pio)) != B_OK)
				return B_BAD_ADDRESS;
			if (pio.magic != XGI_PRIVATE_DATA_MAGIC)
				return B_BAD_VALUE;
			if (!xgi_pio_port_allowed(device, pio.port))
				return B_NOT_ALLOWED;
			pio.value = in8(pio.port);
			return user_memcpy(buf, &pio, sizeof(pio));
		}

		case XGI_SET_PIO: {
			XgiGetSetPIO pio;
			if (user_memcpy(&pio, buf, sizeof(pio)) != B_OK)
				return B_BAD_ADDRESS;
			if (pio.magic != XGI_PRIVATE_DATA_MAGIC)
				return B_BAD_VALUE;
			if (!xgi_pio_port_allowed(device, pio.port))
				return B_NOT_ALLOWED;
			out8(pio.value, pio.port);
			return B_OK;
		}

		case XGI_WAIT_VRETRACE: {
			XgiWaitVretrace wv;
			if (user_memcpy(&wv, buf, sizeof(wv)) != B_OK)
				return B_BAD_ADDRESS;
			if (wv.magic != XGI_PRIVATE_DATA_MAGIC)
				return B_BAD_VALUE;

			/* Porting of vWaitCRT1VerticalRetrace() (xf86-video-xgi's
			 * xgi_dac.c:633-657): wait for a full retrace cycle (not yet in retrace
			 * -> enters retrace -> exits retrace) via the standard VGA
			 * Input Status 1 register, bit 3 (IS_BIT_VERT_ACTIVE). Done
			 * here in-kernel, with a single direct in8() per poll, instead
			 * of one GET_PIO ioctl round-trip per poll (up to ~131000 of
			 * them from the accelerant side) and bounded by wall-clock
			 * time rather than a raw iteration count, so it costs the
			 * same regardless of CPU speed. */
			uint16 relIO = device->ioBase;
			uint16 pStat = (relIO != 0) ? (relIO + 0x5A) : 0x3DA;

			bigtime_t deadline = system_time() + 50000;	/* 50ms: >1 frame
				even at a 20Hz refresh, which is already far below any
				real display mode */
			while (!(in8(pStat) & 0x08)) {
				if (system_time() >= deadline)
					break;
			}
			deadline = system_time() + 50000;
			while (in8(pStat) & 0x08) {
				if (system_time() >= deadline)
					break;
			}
			return B_OK;
		}

		default:
			return B_DEV_INVALID_IOCTL;
	}
}

static status_t
device_read(void* cookie, off_t pos, void* buf, size_t* len)
{
	(void)cookie;
	(void)pos;
	(void)buf;
	*len = 0;
	return B_NOT_ALLOWED;
}

static status_t
device_write(void* cookie, off_t pos, const void* buf, size_t* len)
{
	(void)cookie;
	(void)pos;
	(void)buf;
	*len = 0;
	return B_NOT_ALLOWED;
}
