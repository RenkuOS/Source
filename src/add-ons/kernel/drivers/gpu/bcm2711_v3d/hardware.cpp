/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The V3D hardware layer: power, bus bridges and MMU, written from this
	driver's own spec ("BCM2711 V3D: power, bus bridges and MMU", sections
	2 and 3, kept with the driver's pull requests).
*/


#include <string.h>

#include "v3d_mmu.h"
#include "v3d_private.h"


// firmware mailbox property tags and the V3D clock's id
static const uint32 kTagSetClockState = 0x00038001;
static const uint32 kTagGetClockRate = 0x00030002;
static const uint32 kTagSetClockRate = 0x00038002;
static const uint32 kTagGetMaxClockRate = 0x00030004;
static const uint32 kFirmwareClockV3d = 5;
static const uint32 kClockStateOn = 1 << 0;
static const uint32 kClockStateMissing = 1 << 1;
static const uint32 kTagGetDomainState = 0x00030030;
static const uint32 kFirmwareDomainV3d = 10;

static const bigtime_t kBridgeTimeout = 10000;
static const bigtime_t kMmuTimeout = 100000;


// #pragma mark - power (spec section 2)


static status_t
firmware_set_clock(bool on)
{
	uint32 values[2] = { kFirmwareClockV3d, on ? kClockStateOn : 0 };
	status_t status = gMailbox->property(kTagSetClockState, values, 2);
	if (status == B_OK && (values[1] & kClockStateMissing) != 0)
		status = B_DEVICE_NOT_FOUND;
	if (status == B_OK && on && (values[1] & kClockStateOn) == 0)
		status = B_ERROR;
	return status;
}


static uint32
firmware_clock_rate(uint32 tag)
{
	uint32 values[2] = { kFirmwareClockV3d, 0 };
	if (gMailbox->property(tag, values, 2) != B_OK)
		return 0;
	return values[1];
}


/*!	Changes one bit of the power manager's graphics register, keeping the
	others as the firmware set them (spec 2.1, fact 5).
*/
static void
pm_set_v3d_running(v3d_info* info, bool running)
{
	uint32 value = v3d_read(info->pm, kPmGraphics) & ~kPmPasswordMask;
	if (running)
		value |= kPmGraphicsV3dRun;
	else
		value &= ~kPmGraphicsV3dRun;
	v3d_write(info->pm, kPmGraphics, kPmPassword | value);
}


/*!	Asks a bridge to stop or to run, and waits until its "stopped" bit
	says it does.
*/
static status_t
bridge_set_stopped(v3d_info* info, uint32 bridge, bool stop)
{
	uint32 value = v3d_read(info->bridge, bridge) & ~kPmPasswordMask;
	if (stop)
		value |= kBridgeStopRequest;
	else
		value &= ~kBridgeStopRequest;
	v3d_write(info->bridge, bridge, kPmPassword | value);

	bigtime_t deadline = system_time() + kBridgeTimeout;
	while (true) {
		value = v3d_read(info->bridge, bridge);
		if (((value & kBridgeStopped) != 0) == stop)
			return B_OK;
		if (system_time() > deadline)
			break;
		spin(5);
	}

	V3D_TRACE("bridge %#" B_PRIx32 " does not %s: %#" B_PRIx32 "\n", bridge,
		stop ? "stop" : "start", value);
	return B_TIMED_OUT;
}


/*!	Spec 2.2. On failure the bridges stay stopped (or were never opened)
	and V3D must not be touched.
*/
status_t
v3d_power_up(v3d_info* info)
{
	uint32 maximumRate = firmware_clock_rate(kTagGetMaxClockRate);

	// Let the reset take hold with the clock running, then change the reset
	// line with the clock stopped.
	status_t status = firmware_set_clock(true);
	if (status != B_OK) {
		V3D_TRACE("the firmware does not switch the clock on: %s\n",
			strerror(status));
		return status;
	}
	spin(1);
	firmware_set_clock(false);
	pm_set_v3d_running(info, true);

	status = firmware_set_clock(true);
	if (status != B_OK) {
		V3D_TRACE("the firmware does not switch the clock on again: %s\n",
			strerror(status));
		pm_set_v3d_running(info, false);
		return status;
	}
	if (maximumRate != 0) {
		uint32 values[3] = { kFirmwareClockV3d, maximumRate, 0 };
		gMailbox->property(kTagSetClockRate, values, 3);
	}
	info->clockRate = firmware_clock_rate(kTagGetClockRate);

	// memory side first, then the CPU's way in
	status = bridge_set_stopped(info, kBridgeV3dMaster, false);
	if (status == B_OK)
		status = bridge_set_stopped(info, kBridgeV3dSlave, false);
	if (status != B_OK) {
		v3d_power_down(info);
		return status;
	}

	info->powered = true;
	return B_OK;
}


/*!	Spec 2.3. No job may run and the interrupts must be masked. If a
	bridge does not stop, V3D may still be on the bus: its clock and reset
	are left alone, and it is marked wedged (spec 2.5).
*/
status_t
v3d_power_down(v3d_info* info)
{
	info->powered = false;

	// the CPU's way in first, then let V3D's memory traffic drain; the
	// master bridge is asked to stop even when the slave one did not
	status_t slave = bridge_set_stopped(info, kBridgeV3dSlave, true);
	status_t master = bridge_set_stopped(info, kBridgeV3dMaster, true);
	if (slave != B_OK || master != B_OK) {
		info->wedged = true;
		V3D_TRACE("V3D is wedged: its %s bridge does not stop; its clock and "
			"reset stay as they are, and no memory it can reach is freed\n",
			slave != B_OK ? "slave" : "master");
		return B_TIMED_OUT;
	}

	firmware_set_clock(false);
	pm_set_v3d_running(info, false);
	return B_OK;
}


/*!	At attach: checks that a V3D 4.2 answers, and reads the MMU's address
	widths.
*/
status_t
v3d_identify(v3d_info* info)
{
	// Spec 2.6: the firmware's V3D power domain is not used on the BCM2711;
	// what the firmware says about it is logged for the record.
	uint32 domain[2] = { kFirmwareDomainV3d, ~(uint32)0 };
	if (gMailbox->property(kTagGetDomainState, domain, 2) == B_OK) {
		V3D_TRACE("firmware V3D power domain state %#" B_PRIx32 " (not "
			"used)\n", domain[1]);
	} else
		V3D_TRACE("the firmware does not answer for a V3D power domain\n");

	uint32 hubIdent0 = v3d_read(info->hub, kHubIdent0);
	uint32 hubIdent1 = v3d_read(info->hub, kHubIdent1);
	uint32 hubIdent2 = v3d_read(info->hub, kHubIdent2);
	uint32 hubIdent3 = v3d_read(info->hub, kHubIdent3);
	uint32 coreIdent0 = v3d_read(info->core, kCoreIdent0);

	const uint32 kVhub = 'V' | 'H' << 8 | 'U' << 16 | (uint32)'B' << 24;
	const uint32 kV3d = 'V' | '3' << 8 | 'D' << 16;
	if (hubIdent0 != kVhub || (coreIdent0 & 0x00ffffff) != kV3d) {
		V3D_TRACE("no V3D behind the registers: hub %#" B_PRIx32 ", core %#"
			B_PRIx32 "\n", hubIdent0, coreIdent0);
		return B_DEVICE_NOT_FOUND;
	}

	info->version = hub_ident1_version(hubIdent1) * 10
		+ hub_ident1_revision(hubIdent1);
	uint32 widths = v3d_read(info->hub, kMmuWidths);
	info->virtualWidth = mmu_virtual_width(widths);
	info->physicalWidth = mmu_physical_width(widths);

	V3D_TRACE("V3D %" B_PRIu32 ".%" B_PRIu32 " (IP %" B_PRIu32 ".%" B_PRIu32
		"), %" B_PRIu32 " core(s)%s%s, clock %" B_PRIu32 " Hz; MMU %" B_PRIu32
		" bit virtual, %" B_PRIu32 " bit physical\n", info->version / 10,
		info->version % 10, (hubIdent3 >> 8) & 0xff, hubIdent3 & 0xff,
		hub_ident1_cores(hubIdent1),
		(hubIdent1 & kHubIdent1HasTfu) != 0 ? ", TFU" : "",
		(hubIdent2 & kHubIdent2HasMmu) != 0 ? ", MMU" : "", info->clockRate,
		info->virtualWidth, info->physicalWidth);

	if (info->version != 42) {
		V3D_TRACE("only V3D 4.2 is supported\n");
		return B_NOT_SUPPORTED;
	}
	return B_OK;
}


// #pragma mark - MMU (spec section 3)


static bool
wait_for_clear(volatile uint8* base, uint32 offset, uint32 bits,
	bigtime_t deadline)
{
	while ((v3d_read(base, offset) & bits) != 0) {
		if (system_time() > deadline)
			return false;
		spin(10);
	}
	return true;
}


/*!	Spec 3.4: after page table entries changed. */
status_t
v3d_mmu_flush(v3d_info* info)
{
	// an unpowered core must not be touched (spec 2.1, fact 1); it reads
	// the page table again once it is powered up and enabled
	if (!info->powered)
		return B_NOT_INITIALIZED;

	bigtime_t deadline = system_time() + kMmuTimeout;

	if (wait_for_clear(info->hub, kMmuCacheControl, kMmuCacheFlushBusy,
			deadline)) {
		v3d_write(info->hub, kMmuCacheControl,
			kMmuCacheEnable | kMmuCacheFlush);
		if (wait_for_clear(info->hub, kMmuCacheControl, kMmuCacheFlushBusy,
				deadline)) {
			v3d_write(info->hub, kMmuControl,
				v3d_read(info->hub, kMmuControl) | kMmuTlbClear);
			if (wait_for_clear(info->hub, kMmuControl, kMmuTlbClearBusy,
					deadline)) {
				return B_OK;
			}
		}
	}

	V3D_TRACE("MMU flush did not finish: cache %#" B_PRIx32 ", control %#"
		B_PRIx32 "\n", v3d_read(info->hub, kMmuCacheControl),
		v3d_read(info->hub, kMmuControl));
	return B_TIMED_OUT;
}


/*!	Spec 3.2: everything the MMU needs is set before it is enabled. */
void
v3d_mmu_enable(v3d_info* info)
{
	v3d_write(info->hub, kMmuPageTableBase,
		(uint32)(info->pageTableAddress >> kV3dPageShift));
	v3d_write(info->hub, kMmuFaultRedirect, kMmuFaultRedirectEnable
		| (uint32)(info->scratchAddress >> kV3dPageShift));
	v3d_write(info->hub, kMmuControl, kMmuEnable
		| kMmuWriteViolationInterrupt | kMmuWriteViolationAbort
		| kMmuInvalidEntryDetect | kMmuInvalidEntryInterrupt
		| kMmuInvalidEntryAbort | kMmuOutOfRangeInterrupt
		| kMmuOutOfRangeAbort);
	v3d_write(info->hub, kMmuCacheControl, kMmuCacheEnable);
	v3d_mmu_flush(info);
}
