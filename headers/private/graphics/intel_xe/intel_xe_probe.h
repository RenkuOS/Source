/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_PROBE_H
#define INTEL_XE_PROBE_H


/*!	Interface between the read-only intel_xe_probe driver and xe_dump.

	The driver does not write to the device, except in READ_DDC_EDID, which
	drives the GMBUS controller (and nothing else) to read an EDID. Every
	ioctl maps what it needs, reads a fixed, driver-side allow-list and
	unmaps again; user space can not choose register offsets.
*/


#include <Drivers.h>


#define INTEL_XE_PROBE_DEVICE_NAME	"misc/intel_xe_probe"
#define INTEL_XE_PROBE_ABI_VERSION	2

enum {
	//! PCI identity, PCI config space values, EFI frame buffer; no MMIO.
	INTEL_XE_PROBE_GET_INFO = B_DEVICE_OP_CODES_END + 0x7e00,
	//! Identification, stolen memory, power well and DC state registers.
	INTEL_XE_PROBE_READ_BASE,
	//! Display engine registers, each read only if its power well is on.
	INTEL_XE_PROBE_READ_DISPLAY,
	//! GGTT entries covering a range of the GGTT address space.
	INTEL_XE_PROBE_READ_GGTT,
	//! ACPI OpRegion (8 KiB) and the VBT it points at.
	INTEL_XE_PROBE_READ_OPREGION,
	//! GGTT entries of the fixed sample windows (kXeGgttSampleWindows).
	INTEL_XE_PROBE_READ_GGTT_WINDOWS,
	//! EDID of the monitor on a DDC pin, over GMBUS. The only ioctl that
	//! writes: GMBUS0 and GMBUS1, nothing else.
	INTEL_XE_PROBE_READ_DDC_EDID,
};


//! Which power well must be reported on before a register is read.
enum intel_xe_probe_gate {
	XE_GATE_NONE = 0,	//!< always-on, identification, SoC registers
	XE_GATE_PW1,
	XE_GATE_PW2,
	XE_GATE_PW_A,
	XE_GATE_PW_B,
	XE_GATE_PW_C,		//!< pipe C needs PW_2 and PW_C
};

//! Result flags of one register read.
enum {
	XE_REG_READ = 0x1,			//!< value is valid
	XE_REG_SKIPPED_POWER = 0x2,	//!< not read: its power well is off
	XE_REG_SKIPPED_DC = 0x4,	//!< not read: DC5/DC6 are enabled
};

#define INTEL_XE_PROBE_MAX_REGS	256

typedef struct {
	uint32	offset;
	uint32	value;
	uint16	gate;
	uint16	flags;
} intel_xe_probe_reg;

typedef struct {
	uint32				abi_version;
	uint32				count;
	//! Set by READ_DISPLAY: frame counter of pipe A/B/C 50 ms later.
	uint32				frame_count_later[3];
	uint32				_reserved;
	intel_xe_probe_reg	regs[INTEL_XE_PROBE_MAX_REGS];
} intel_xe_probe_regs;


typedef struct {
	uint32	abi_version;
	uint16	vendor_id;
	uint16	device_id;
	uint16	subsystem_vendor_id;
	uint16	subsystem_id;
	uint8	revision;
	uint8	bus;
	uint8	device;
	uint8	function;

	uint64	bar0_base;
	uint64	bar0_size;
	uint64	bar2_base;
	uint64	bar2_size;

	uint16	pci_command;
	uint16	_reserved0;
	uint32	pci_mggc;		//!< config 0x50 (graphics control, GGC mirror)
	uint64	pci_bdsm;		//!< config 0xc0/0xc4 (base of data stolen memory)
	uint32	pci_asls;		//!< config 0xfc (ACPI OpRegion address)
	uint32	_reserved1;

	//! FRAME_BUFFER_BOOT_INFO, as passed by the EFI loader.
	uint32	boot_fb_valid;
	int32	boot_fb_width;
	int32	boot_fb_height;
	int32	boot_fb_depth;
	int32	boot_fb_bytes_per_row;
	uint32	_reserved2;
	uint64	boot_fb_physical;
} intel_xe_probe_info;


#define INTEL_XE_PROBE_MAX_PTES	4096
	// 16 MiB of GGTT address space

typedef struct {
	uint32	abi_version;
	uint32	ggtt_offset;	//!< in: GGTT address, 4 KiB aligned
	uint32	count;			//!< in: number of PTEs, out: number read
	uint32	_reserved;
	uint64	ptes[INTEL_XE_PROBE_MAX_PTES];
} intel_xe_probe_ggtt;


#define INTEL_XE_PROBE_MAX_WINDOWS	8
#define INTEL_XE_PROBE_WINDOW_PTES	512

typedef struct {
	uint32	abi_version;
	uint32	window_count;
	uint32	windows[INTEL_XE_PROBE_MAX_WINDOWS];	//!< GGTT addresses
	uint64	ptes[INTEL_XE_PROBE_MAX_WINDOWS][INTEL_XE_PROBE_WINDOW_PTES];
} intel_xe_probe_ggtt_windows;


#define INTEL_XE_OPREGION_SIZE	(8 * 1024)
#define INTEL_XE_VBT_MAX_SIZE	(64 * 1024)

typedef struct {
	uint32	abi_version;
	uint32	opregion_valid;
	uint32	vbt_source;		//!< 0 none, 1 mailbox 4, 2 RVDA
	uint32	vbt_size;
	uint64	rvda_physical;
	uint8	opregion[INTEL_XE_OPREGION_SIZE];
	uint8	vbt[INTEL_XE_VBT_MAX_SIZE];
} intel_xe_probe_opregion;


#define INTEL_XE_EDID_BLOCK_SIZE	128
#define INTEL_XE_EDID_MAX_BLOCKS	2	//!< base block and one extension

typedef struct {
	uint32	abi_version;
	uint32	pin;		//!< in: GMBUS pin; only XE_GMBUS_PIN_DDI_B is allowed
	uint32	blocks;		//!< out: 128 byte blocks read (1, or 2 if the base
						//!< block announces an extension)
	uint32	gmbus2;		//!< out: GMBUS2 when the transfer ended
	uint8	edid[INTEL_XE_EDID_BLOCK_SIZE * INTEL_XE_EDID_MAX_BLOCKS];
} intel_xe_probe_edid;


#endif	/* INTEL_XE_PROBE_H */
