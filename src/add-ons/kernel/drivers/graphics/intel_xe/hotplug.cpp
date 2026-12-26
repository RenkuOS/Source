/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The external monitor on DDI B (the HDMI connector on Wildcat Lake),
	tracked without showing anything on it.

	A kernel thread polls once a second while the device is open: the live
	hotplug level of DDI B (SDEISR bit 17; it is meaningful only while the
	firmware's HPD detection enable in SHOTPLUG_CTL_DDI is set, which is not
	changed here), and the monitor's EDID over GMBUS (gmbus.cpp) when one is
	connected. The result is kept in the shared info. Its own register
	writes are GMBUS0 and GMBUS1, through write_register(); with the "hdmi"
	setting it also turns the clone (clone.cpp) on and off. Polling in the
	driver works with any app_server; the B_UPDATE_CONNECTED_DISPLAYS hook
	is for when the displays shown change, which comes with lighting the
	output.

	shortcut: DDI B and GMBUS pin 2 are taken as the HDMI port, as on the
	test machine's VBT (child 2: HDMI, DDI B, DDC pin 2); a board with
	another port layout only gets NAKs on pin 2. Taking the port from the VBT
	is due when the output is lit (M2c.4).
*/


#include "driver.h"

#include <fcntl.h>
#include <string.h>

#include <debug.h>
#include <syscalls.h>

#include "intel_xe_gmbus.h"
#include "intel_xe_regs.h"


#define HDMI_DDI				1		// DDI B
#define POLL_INTERVAL			1000000
#define EDID_RETRY_INTERVAL		5000000	// a monitor that is off NAKs
#define TRIAL_DURATION			15000000
#define DIALOG_TRIAL_DURATION	20000000
	// longer than the Screen preferences' 12 s countdown and its delay


static uint32
gmbus_read_register(void* cookie, uint32 offset)
{
	return read32(*(intel_xe_info*)cookie, offset);
}


static void
gmbus_write_register(void* cookie, uint32 offset, uint32 value)
{
	// GMBUS0/GMBUS1 are on write_register()'s allow-list
	write_register(*(intel_xe_info*)cookie, offset, value);
}


//! Header and checksum of every block read.
static bool
edid_valid(const uint8* edid, uint32 blocks)
{
	static const uint8 kHeader[8] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0 };
	if (blocks == 0 || memcmp(edid, kHeader, sizeof(kHeader)) != 0)
		return false;
	for (uint32 b = 0; b < blocks; b++) {
		uint8 sum = 0;
		for (uint32 i = 0; i < XE_EDID_BLOCK_SIZE; i++)
			sum += edid[b * XE_EDID_BLOCK_SIZE + i];
		if (sum != 0)
			return false;
	}
	return true;
}


static void
trace_edid(const uint8* edid, uint32 blocks)
{
	uint16 id = (edid[8] << 8) | edid[9];
	const uint8* dtd = edid + 54;
	uint32 width = dtd[2] | ((dtd[4] >> 4) << 8);
	uint32 height = dtd[5] | ((dtd[7] >> 4) << 8);
	TRACE("external monitor on DDI B: %c%c%c product 0x%04x, preferred %"
		B_PRIu32 "x%" B_PRIu32 " at %u kHz, %" B_PRIu32 " EDID blocks\n",
		'@' + ((id >> 10) & 0x1f), '@' + ((id >> 5) & 0x1f), '@' + (id & 0x1f),
		edid[10] | (edid[11] << 8), width, height,
		(dtd[0] | (dtd[1] << 8)) * 10, blocks);
	// The raw EDID, to compare with what other systems read.
	for (uint32 line = 0; line < blocks * XE_EDID_BLOCK_SIZE / 16; line++) {
		const uint8* p = edid + line * 16;
		TRACE("edid %03" B_PRIx32 ": %02x %02x %02x %02x %02x %02x %02x %02x "
			"%02x %02x %02x %02x %02x %02x %02x %02x\n", line * 16, p[0], p[1],
			p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11],
			p[12], p[13], p[14], p[15]);
	}
}


static void
update_external_display(intel_xe_info& info)
{
	intel_xe_shared_info& shared = *info.shared;

	// The south display registers need power well 1; GMBUS also needs DC
	// states off (Linux holds a wakeref that blocks them while it reads).
	uint32 wells = read32(info, XE_PWR_WELL_CTL1)
		| read32(info, XE_PWR_WELL_CTL2);
	if ((wells & XE_PWR_WELL_CTL_STATE(XE_PW_IDX_PW_1)) == 0
		|| (read32(info, XE_DC_STATE_EN) & XE_DC_STATE_EN_UPTO_MASK) != 0)
		return;

	uint8 hpd;
	if ((read32(info, XE_SHOTPLUG_CTL_DDI)
			& XE_SHOTPLUG_HPD_ENABLE(HDMI_DDI)) == 0) {
		hpd = INTEL_XE_HPD_DETECTION_OFF;
	} else {
		hpd = (read32(info, XE_SDEISR) & XE_SDE_DDI_HOTPLUG(HDMI_DDI)) != 0
			? INTEL_XE_HPD_CONNECTED : INTEL_XE_HPD_DISCONNECTED;
	}

	if (hpd != shared.external_hpd) {
		static const char* const kNames[] = { "disconnected", "connected",
			"not detected (HPD detection off)", "unknown" };
		TRACE("DDI B: %s\n", kNames[hpd]);
		shared.external_hpd = hpd;
		shared.external_generation++;
		info.external_next_read = 0;
		info.external_last_error = B_OK;
		if (hpd != INTEL_XE_HPD_CONNECTED && shared.external_edid_blocks > 0) {
			shared.external_edid_blocks = 0;
			memset(shared.external_edid, 0, sizeof(shared.external_edid));
		}
	}

	// Read the EDID once per connection; retry while the monitor does not
	// answer (switched off, or still powering up).
	if (hpd != INTEL_XE_HPD_CONNECTED || shared.external_edid_blocks > 0
		|| system_time() < info.external_next_read)
		return;

	STATIC_ASSERT(INTEL_XE_EXTERNAL_EDID_SIZE
		== XE_EDID_MAX_BLOCKS * XE_EDID_BLOCK_SIZE);
	uint8 edid[INTEL_XE_EXTERNAL_EDID_SIZE];
	uint32 blocks = 0, gmbus2 = 0;
	xe_gmbus_access access = { gmbus_read_register, gmbus_write_register,
		&info };
	status_t status = xe_gmbus_read_edid(&access, XE_GMBUS_PIN_DDI_B, edid,
		&blocks, &gmbus2);
	if (status == B_OK && !edid_valid(edid, blocks))
		status = B_BAD_DATA;
	if (status != B_OK) {
		if (status != info.external_last_error) {
			TRACE("DDI B: no EDID: %s (GMBUS2 0x%08" B_PRIx32 "), retrying "
				"every %d s\n", strerror(status), gmbus2,
				EDID_RETRY_INTERVAL / 1000000);
		}
		info.external_last_error = status;
		info.external_next_read = system_time() + EDID_RETRY_INTERVAL;
		return;
	}

	memset(shared.external_edid, 0, sizeof(shared.external_edid));
	memcpy(shared.external_edid, edid, blocks * XE_EDID_BLOCK_SIZE);
	shared.external_edid_blocks = blocks;
	shared.external_generation++;
	info.external_last_error = B_OK;
	trace_edid(edid, blocks);
}


//	#pragma mark - clone policy


//! The arm file was consumed this boot and not spent on a failed lighting.
static bool sArmed;


/*!	"hdmi trial" needs the HDMI arm file; it is renamed and synced before
	the first port B write of a boot, so a hang leaves the next boot alone.
	It then covers every lighting of the boot (replugs, the combined
	desktop) until one fails; after a failure a new arm file is needed.
*/
static bool
consume_hdmi_arm(void)
{
	if (sArmed)
		return true;
	status_t status = _kern_rename(-1, INTEL_XE_HDMI_ARM_FILE, -1,
		INTEL_XE_HDMI_ARM_FILE_USED);
	if (status != B_OK) {
		TRACE("clone: trial not armed (%s: %s)\n", INTEL_XE_HDMI_ARM_FILE,
			strerror(status));
		return false;
	}
	_kern_sync();
	sArmed = true;
	TRACE("clone: HDMI arm file consumed, the next boot will not try\n");
	return true;
}


/*!	Lights the monitor (clone.cpp) as the "hdmi" setting allows: with
	"trial" only once the arm file was consumed, and rolled back after
	TRIAL_DURATION unless confirmed. Also used for the combined desktop
	(scaler.cpp), so that a combined mode app_server sets at every boot
	needs the arm file like the clone. clone_lock must be held.
*/
status_t
xe_clone_start(intel_xe_info& info)
{
	if (gHdmiPolicy == HDMI_OFF
		|| (gHdmiPolicy == HDMI_TRIAL && !consume_hdmi_arm()))
		return B_NOT_ALLOWED;
	status_t status = xe_clone_enable(info);
	if (status == B_OK && gHdmiPolicy == HDMI_TRIAL) {
		info.clone_trial = true;
		info.clone_trial_dialog = false;
		info.clone_trial_end = system_time() + TRIAL_DURATION;
		TRACE("clone: %" B_PRId64 " ms: trial, rolled back in %d s unless "
			"confirmed (xe_hdmi_probe --confirm)\n", system_time() / 1000,
			TRIAL_DURATION / 1000000);
	} else if (status != B_OK && status != B_NOT_ALLOWED
		&& gHdmiPolicy == HDMI_TRIAL) {
		// B_NOT_ALLOWED: refused before the first write
		sArmed = false;
		TRACE("clone: lighting failed, the next try needs a new arm file\n");
	}
	return status;
}


/*!	The clone follows the monitor: on when one with an EDID is connected
	(and the panel shows its native mode, or the combined desktop, lit), off
	when it goes away. A failed enable, a trial that is not armed or has
	expired, and INTEL_XE_CLONE_OFF block new tries until the monitor is
	plugged in again. Takes clone_lock only.
*/
static void
update_clone(intel_xe_info& info)
{
	if (gHdmiPolicy == HDMI_OFF)
		return;

	mutex_lock(&info.clone_lock);
	const intel_xe_shared_info& shared = *info.shared;
	bool connected = shared.external_hpd == INTEL_XE_HPD_CONNECTED
		&& shared.external_edid_blocks > 0;
	if (!connected) {
		if (info.clone_stage != 0) {
			TRACE("clone: monitor gone\n");
			xe_clone_disable(info);
		}
		info.clone_blocked = false;
		info.clone_trial = false;
	} else if (info.clone_stage == 0) {
		if (!info.clone_blocked && xe_clone_mode_allowed(info)
			&& xe_clone_start(info) != B_OK)
			info.clone_blocked = true;
				// failed or not armed: not again until a replug
	} else {
		if (info.clone_trial && system_time() >= info.clone_trial_end) {
			if (info.clone_trial_dialog && info.clone_extend
				&& info.mode_index == info.combined_index) {
				// the dialog would have set another mode by now
				TRACE("clone: %" B_PRId64 " ms: the Screen preferences kept "
					"the combined desktop: the trial is confirmed\n",
					system_time() / 1000);
				info.clone_trial = false;
			} else {
				TRACE("clone: %" B_PRId64 " ms: trial over, not confirmed: "
					"rolling back\n", system_time() / 1000);
				xe_clone_disable(info);
				info.clone_trial = false;
				info.clone_blocked = true;
			}
		} else
			xe_clone_follow(info);
	}
	mutex_unlock(&info.clone_lock);
}


/*!	INTEL_XE_CLONE_CONTROL: confirm a trial, turn the clone off, or let the
	Screen preferences' dialog decide the trial of the combined desktop
	(the accelerant sends this after a combined mode the Screen preferences
	set; app_server's own mode sets come without the dialog and keep the
	plain trial). With the dialog, its Undo or countdown sets another mode,
	which turns the monitor off; if the combined desktop is still set after
	DIALOG_TRIAL_DURATION, Keep was chosen and the trial is confirmed.
*/
status_t
intel_xe_clone_control(intel_xe_info& info, uint32 operation)
{
	status_t status = B_BAD_VALUE;
	mutex_lock(&info.clone_lock);
	if (operation == INTEL_XE_CLONE_CONFIRM && info.clone_stage != 0
		&& info.clone_trial) {
		info.clone_trial = false;
		TRACE("clone: trial confirmed, the clone stays on\n");
		status = B_OK;
	} else if (operation == INTEL_XE_CLONE_DIALOG && info.clone_stage != 0
		&& info.clone_trial && info.clone_extend
		&& info.mode_index == info.combined_index) {
		info.clone_trial_dialog = true;
		info.clone_trial_end = system_time() + DIALOG_TRIAL_DURATION;
		TRACE("clone: %" B_PRId64 " ms: the Screen preferences' dialog "
			"decides (kept unless another mode is set within %d s)\n",
			system_time() / 1000, DIALOG_TRIAL_DURATION / 1000000);
		status = B_OK;
	} else if (operation == INTEL_XE_CLONE_OFF && info.clone_stage != 0) {
		TRACE("clone: turned off on request\n");
		xe_clone_disable(info);
		info.clone_trial = false;
		info.clone_blocked = true;
		status = B_OK;
	}
	mutex_unlock(&info.clone_lock);
	return status;
}


/*!	Polls once a second until external_quit is deleted. The external_*
	state has this thread as its only writer and needs no lock; the clone
	takes clone_lock, never gLock (which is held while the thread is
	stopped).
*/
static status_t
external_display_thread(void* data)
{
	intel_xe_info& info = *(intel_xe_info*)data;
	while (acquire_sem_etc(info.external_quit, 1, B_RELATIVE_TIMEOUT,
			POLL_INTERVAL) == B_TIMED_OUT) {
		update_external_display(info);
		update_clone(info);
	}
	return B_OK;
}


void
intel_xe_start_external_display(intel_xe_info& info)
{
	info.external_next_read = 0;
	info.external_last_error = B_OK;
	info.shared->external_hpd = INTEL_XE_HPD_UNKNOWN;
	info.shared->external_edid_blocks = 0;
	info.shared->external_generation = 0;
	update_external_display(info);
		// now, so that the accelerant's first mode list already knows the
		// monitor (an app_server without B_UPDATE_CONNECTED_DISPLAYS asks
		// for it only once)

	info.external_quit = create_sem(0, "intel_xe external display");
	if (info.external_quit < 0)
		return;
	info.external_thread = spawn_kernel_thread(external_display_thread,
		"intel_xe external display", B_LOW_PRIORITY, &info);
	if (info.external_thread < 0) {
		delete_sem(info.external_quit);
		info.external_quit = -1;
		return;
	}
	resume_thread(info.external_thread);
}


//! Stops the polling thread; safe to call when it was never started.
void
intel_xe_stop_external_display(intel_xe_info& info)
{
	if (info.external_quit >= 0) {
		delete_sem(info.external_quit);
		info.external_quit = -1;
	}
	if (info.external_thread >= 0) {
		status_t result;
		wait_for_thread(info.external_thread, &result);
		info.external_thread = -1;
	}
}
