/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef V3D_REGISTERS_H
#define V3D_REGISTERS_H


/*!	Registers of the BCM2711's V3D 4.2 and of the two blocks that power it.

	The names are this driver's own. Offsets and bits are hardware facts;
	no public register manual exists for V3D 4.x, and they were taken from
	the Linux and AirOS drivers and checked against Mesa's simulator
	interface where it covers them (see the spec named in driver.cpp).
	Offsets are relative to the base of their block:
	- hub:    the V3D hub (identity, interrupts, TFU, MMU)
	- core:   V3D core 0 (control lists, caches, interrupts, compute)
	- pm:     the power manager, shared with the firmware and the watchdog
	- bridge: the bus bridges between V3D and the rest of the chip
	All are 32 bits wide.
*/


#include <SupportDefs.h>


// #pragma mark - hub

static const uint32 kHubUifConfig = 0x0004;
static const uint32 kHubIdent0 = 0x0008;
	// "VHUB" in ASCII, first letter in the low byte
static const uint32 kHubIdent1 = 0x000c;
static const uint32 kHubIdent2 = 0x0010;
static const uint32 kHubIdent3 = 0x0014;

static inline uint32 hub_ident1_version(uint32 value) { return value & 0xf; }
static inline uint32 hub_ident1_revision(uint32 value)
	{ return (value >> 4) & 0xf; }
static inline uint32 hub_ident1_cores(uint32 value)
	{ return (value >> 8) & 0xf; }
static const uint32 kHubIdent1HasTfu = 1 << 17;
static const uint32 kHubIdent2HasMmu = 1 << 8;

static const uint32 kHubIntStatus = 0x0050;
static const uint32 kHubIntClear = 0x0058;
static const uint32 kHubIntMaskSet = 0x0060;
static const uint32 kHubIntMaskClear = 0x0064;
static const uint32 kHubIntTfuDone = 1 << 1;
static const uint32 kHubIntMmuOutOfRange = 1 << 3;
static const uint32 kHubIntMmuInvalidEntry = 1 << 4;
static const uint32 kHubIntMmuWriteViolation = 1 << 5;
static const uint32 kHubIntMmuFaults = kHubIntMmuOutOfRange
	| kHubIntMmuInvalidEntry | kHubIntMmuWriteViolation;

// texture formatting unit
static const uint32 kTfuConfig = 0x0408;
static const uint32 kTfuConfigInterruptWhenDone = 1 << 0;
static const uint32 kTfuInputImage = 0x040c;
static const uint32 kTfuInputChroma = 0x0410;
static const uint32 kTfuInputStride = 0x0414;
static const uint32 kTfuInputUPlane = 0x0418;
static const uint32 kTfuOutputAddress = 0x041c;
static const uint32 kTfuOutputSize = 0x0420;
static const uint32 kTfuCoefficient0 = 0x0424;
static const uint32 kTfuCoefficient1 = 0x0428;
static const uint32 kTfuCoefficient2 = 0x042c;
static const uint32 kTfuCoefficient3 = 0x0430;

// MMU: its cache (of page table entries), control and fault reporting
static const uint32 kMmuCacheControl = 0x1000;
static const uint32 kMmuCacheEnable = 1 << 0;
static const uint32 kMmuCacheFlush = 1 << 1;
static const uint32 kMmuCacheFlushBusy = 1 << 2;

static const uint32 kMmuControl = 0x1200;
static const uint32 kMmuEnable = 1 << 0;
static const uint32 kMmuTlbClear = 1 << 2;
static const uint32 kMmuTlbClearBusy = 1 << 7;
static const uint32 kMmuWriteViolationInterrupt = 1 << 10;
static const uint32 kMmuWriteViolationAbort = 1 << 11;
static const uint32 kMmuInvalidEntryDetect = 1 << 16;
static const uint32 kMmuInvalidEntryInterrupt = 1 << 18;
static const uint32 kMmuInvalidEntryAbort = 1 << 19;
static const uint32 kMmuOutOfRangeInterrupt = 1 << 25;
static const uint32 kMmuOutOfRangeAbort = 1 << 26;
static const uint32 kMmuFaultLatched = 1 << 12 | 1 << 20 | 1 << 27;
	// write violation, invalid entry, out of range: latched until the
	// register is written back (spec 1.4, 3.5)

static const uint32 kMmuPageTableBase = 0x1204;
	// physical address >> 12
static const uint32 kMmuFaultClient = 0x122c;
static const uint32 kMmuFaultRedirect = 0x1230;
static const uint32 kMmuFaultRedirectEnable = 1u << 31;
	// | physical page number of the page faulting accesses go to
static const uint32 kMmuFaultAddress = 0x1234;
	// virtual address >> (virtual address width - 32)
static const uint32 kMmuWidths = 0x1238;

static inline uint32 mmu_virtual_width(uint32 widths)
	{ return 30 + ((widths >> 4) & 0xf); }
static inline uint32 mmu_physical_width(uint32 widths)
	{ return 30 + ((widths >> 8) & 0xf); }

// page table entries
static const uint32 kPteValid = 1 << 28;
static const uint32 kPteWriteable = 1 << 29;
static const uint32 kPtePageMask = (1 << 28) - 1;


// #pragma mark - core

static const uint32 kCoreIdent0 = 0x0000;
	// "V3D" in ASCII, then the technology version in the top byte
static const uint32 kCoreIdent1 = 0x0004;
static const uint32 kCoreIdent2 = 0x0008;

// caches
static const uint32 kCoreSliceCacheControl = 0x0024;
	// a 1 in a bit invalidates that part of the slices' caches
static const uint32 kCoreTextureCacheControl = 0x0030;
static const uint32 kTextureCacheFlushBusy = 1 << 0;
	// written: start the operation that the mode bits select
static const uint32 kTextureCacheModeInvalidate = 0 << 1;
static const uint32 kTextureCacheModeClean = 2 << 1;
static const uint32 kTextureCacheWriteCombinerFlush = 1 << 8;
	// write back the texture units' write combiner; reads 1 while busy
static const uint32 kCoreTextureFlushStart = 0x0034;
static const uint32 kCoreTextureFlushEnd = 0x0038;

static const uint32 kCoreIntStatus = 0x0050;
static const uint32 kCoreIntClear = 0x0058;
static const uint32 kCoreIntMaskSet = 0x0060;
static const uint32 kCoreIntMaskClear = 0x0064;
static const uint32 kCoreIntRenderDone = 1 << 0;
static const uint32 kCoreIntBinDone = 1 << 1;
static const uint32 kCoreIntBinnerOutOfMemory = 1 << 2;
static const uint32 kCoreIntProtectionViolation = 1 << 5;
static const uint32 kCoreIntComputeDone = 1 << 7;

// control list executors: 0 bins, 1 renders
static const uint32 kBinListStatus = 0x0100;
static const uint32 kRenderListStatus = 0x0104;
static const uint32 kBinListCurrent = 0x0110;
static const uint32 kRenderListCurrent = 0x0114;
static const uint32 kBinTileState = 0x015c;
static const uint32 kBinTileStateEnable = 1 << 1;
static const uint32 kBinListStart = 0x0160;
static const uint32 kRenderListStart = 0x0164;
static const uint32 kBinListEnd = 0x0168;
	// writing the end address starts the list
static const uint32 kRenderListEnd = 0x016c;
static const uint32 kBinTileMemory = 0x0170;
static const uint32 kBinTileMemorySize = 0x0174;

// memory for the binner's tile lists once the job's own is used up
static const uint32 kBinnerOverflowAddress = 0x0308;
static const uint32 kBinnerOverflowSize = 0x030c;

// the core's general memory port (GMP), its way to the bus (spec 1.4); its
// status register also holds the protection status
static const uint32 kGmpStatus = 0x0800;
static const uint32 kGmpStatusConfigBusy = 1 << 3;
static inline uint32 gmp_status_reads(uint32 value)
	{ return (value >> 16) & 0x7f; }
static inline uint32 gmp_status_writes(uint32 value)
	{ return (value >> 24) & 0x7f; }
static inline bool gmp_status_busy(uint32 value)
{
	// reads or writes outstanding, or a configuration change pending
	return gmp_status_reads(value) != 0 || gmp_status_writes(value) != 0
		|| (value & kGmpStatusConfigBusy) != 0;
}
static const uint32 kGmpConfig = 0x0804;
static const uint32 kGmpConfigStopRequest = 1 << 1;

// compute shader dispatch: seven configuration words, the first starts it
static const uint32 kComputeStatus = 0x0900;
static const uint32 kComputeConfig0 = 0x0904;

static const uint32 kCoreErrorStatus = 0x0f20;


// #pragma mark - power manager and bridges

static const uint32 kPmPassword = 0x5a000000;
	// in bits 31:24 of every write to the power manager and the bridges
static const uint32 kPmPasswordMask = 0xff000000;
static const uint32 kPmGraphics = 0x010c;
static const uint32 kPmGraphicsV3dRun = 1 << 6;
	// 0 holds V3D in reset

static const uint32 kBridgeV3dSlave = 0x0008;
	// the CPU's accesses into V3D
static const uint32 kBridgeV3dMaster = 0x000c;
	// V3D's accesses to memory
static const uint32 kBridgeStopRequest = 1 << 0;
static const uint32 kBridgeStopped = 1 << 1;


#endif	// V3D_REGISTERS_H
