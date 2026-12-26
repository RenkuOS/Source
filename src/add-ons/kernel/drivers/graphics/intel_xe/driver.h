/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_DRIVER_H
#define INTEL_XE_DRIVER_H


#include <Drivers.h>
#include <KernelExport.h>
#include <PCI.h>

#include <lock.h>

#include "intel_xe.h"


#define DRIVER_NAME	"intel_xe"
#define TRACE(x...)	dprintf(DRIVER_NAME ": " x)


//!	Bump allocator over the usable part of stolen memory (GSM-relative).
class StolenAllocator {
public:
			void		Init(uint64 start, uint64 end);
			status_t	Allocate(uint64 size, uint64 alignment,
							uint64* _offset);
			void		Reset();

private:
			uint64		fStart;
			uint64		fEnd;
			uint64		fNext;
};


struct intel_xe_info {
	pci_info		pci;
	char			name[64];
	int32			open_count;

	// BAR0, uncached: registers at 0, GGTT entries at 8 MiB
	area_id			mmio_area;
	uint8*			mmio;
	uint64			bar2_base;
	uint64			bar2_size;

	area_id			shared_area;
	intel_xe_shared_info* shared;

	// what the firmware left running on pipe A, captured at open
	uint32			gop_plane_ctl;
	uint32			gop_plane_surf;		//!< PLANE_SURF value incl. low bits
	uint32			gop_ggtt;
	uint32			gop_pages;
	uint64			gop_stolen;			//!< GSM-relative address
	uint64			gop_pte_flags;		//!< PTE bits other than the address

	// INTEL_XE_SCANOUT_*; in adopt mode no fb_* GGTT range exists and
	// neither PLANE_SURF nor any GGTT entry is ever written
	uint32			scanout_mode;
	uint64			free_pte;			//!< value of unused GGTT entries

	// our scanout buffer (takeover mode)
	StolenAllocator	stolen;
	uint64			fb_stolen;			//!< GSM-relative address
	uint32			fb_ggtt;
	uint32			fb_pages;
	//! Own mode: the GGTT range was claimed by policy, not by content; the
	//! entries found there are kept here and written back on release.
	bool			policy_range;
	uint64*			saved_ptes;
	//! Own mode: our buffer is twice the panel's width, for a combined
	//! (extended) desktop with the HDMI monitor right of the panel.
	bool			fb_wide;
	area_id			fb_area;			//!< ours, or the firmware's in adopt
	uint8*			fb;
	bool			taken_over;

	bool			has_backlight;
	uint32			pwm_frequency;

	// scaled modes (own mode): index into the modes in the shared info
	uint32			mode_index;
	uint32			mode_count;
	uint32			combined_index;		//!< the combined mode, or 0 if none
	display_mode	modes[INTEL_XE_MAX_MODES];

	// soft blank (DPMS off): backlight duty 0, plane 1 off in own mode
	bool			blanked;
	bool			plane_blanked;
	uint32			unblank_duty;		//!< duty to restore on unblank

	// external monitor on DDI B (hotplug.cpp)
	thread_id		external_thread;
	sem_id			external_quit;		//!< deleted to stop the thread
	bigtime_t		external_next_read;	//!< next EDID attempt while connected
	status_t		external_last_error;	//!< of the last EDID attempt

	//! Port B / pipe B writes are admitted by write_register() only while
	//! one of their operations runs; clone_debug logs every such write.
	bool			port_b_writes;
	bool			clone_debug;

	// HDMI clone (clone.cpp); clone_lock nests inside gLock
	mutex			clone_lock;
	int				clone_stage;		//!< 0: off
	uint32			clone_surface;		//!< plane 1A's surface it follows
	//! Combined desktop: plane 1B shows the right half of the double-wide
	//! buffer instead of the panel's picture.
	bool			clone_extend;
	uint32			clone_source_width;	//!< pixels, plane 1A's width
	bool			clone_blocked;		//!< no new try until a replug
	bool			clone_trial;		//!< on in trial, not confirmed yet
	bigtime_t		clone_trial_end;	//!< then it is rolled back
	bool			clone_trial_dialog;	//!< or kept (INTEL_XE_CLONE_DIALOG)
};


//! C10 PLL register values for one port clock (from the bring-up plan).
struct xe_c10_state {
	uint8			pll[20];
	uint8			cmn;
	uint8			tx;
	uint32			port_clock;		//!< kHz, DDI_CLK_VALFREQ
};


extern device_hooks gDeviceHooks;
extern intel_xe_info* gInfo;
extern mutex gLock;

//! What the arm file asked for.
enum arm_request {
	ARM_AUTO,
	ARM_ADOPT,
	ARM_TAKEOVER,
	ARM_OWN,
};

extern const char* const kArmRequestNames[];

//! The "hdmi" setting: what happens when an HDMI monitor is connected.
enum hdmi_policy {
	HDMI_OFF,		//!< nothing written (default)
	HDMI_TRIAL,		//!< clone for 15 s unless confirmed; needs the HDMI arm
					//!< file, consumed before the first write of a boot
	HDMI_CLONE,		//!< clone, stays on
};

extern hdmi_policy gHdmiPolicy;
extern bool gHdmiDebug;

//! One-shot gate of "hdmi trial", renamed before the first port B write.
#define INTEL_XE_HDMI_ARM_FILE	"/boot/home/config/settings/intel_xe_hdmi_arm"
#define INTEL_XE_HDMI_ARM_FILE_USED \
	"/boot/home/config/settings/intel_xe_hdmi_arm.used"

//! Set by init_hardware() when the settings file enables the driver; the
//! arm file is then neither required nor consumed.
extern bool gEnabledBySettings;
//! Scanout mode requested by the settings file (default: adopt).
extern arm_request gSettingsRequest;

status_t	intel_xe_init(intel_xe_info& info, arm_request request);
void		intel_xe_uninit(intel_xe_info& info);
status_t	intel_xe_takeover(intel_xe_info& info);
status_t	intel_xe_set_brightness(intel_xe_info& info, uint32 perMille);
status_t	intel_xe_get_brightness(intel_xe_info& info, uint32* _perMille);
status_t	intel_xe_draw_test_pattern(intel_xe_info& info, uint32 target);
status_t	intel_xe_set_dpms(intel_xe_info& info, uint32 mode);

// register access shared by intel_xe.cpp and scaler.cpp
static inline uint32
read32(const intel_xe_info& info, uint32 offset)
{
	return *(volatile uint32*)(info.mmio + offset);
}

status_t	write_register(intel_xe_info& info, uint32 offset, uint32 value);
void		wait_for_vblank(const intel_xe_info& info);

// scaler.cpp
void		intel_xe_build_modes(intel_xe_info& info);
status_t	intel_xe_set_mode(intel_xe_info& info, uint32 index);
status_t	intel_xe_restore_native_mode(intel_xe_info& info);
uint32		intel_xe_dpms_capabilities(const intel_xe_info& info);

// hotplug.cpp
void		intel_xe_start_external_display(intel_xe_info& info);
void		intel_xe_stop_external_display(intel_xe_info& info);
status_t	intel_xe_clone_control(intel_xe_info& info, uint32 operation);

// cx0.cpp: the C10 PHY of port B over its message bus
bool		xe_phy_b_register(uint32 offset);
status_t	xe_wait_register(const intel_xe_info& info, uint32 offset,
				uint32 mask, uint32 value, bigtime_t timeout);
status_t	xe_phy_b_pll_enable(intel_xe_info& info, const xe_c10_state& pll);
status_t	xe_phy_b_pll_disable(intel_xe_info& info);
status_t	xe_phy_b_set_hdmi_levels(intel_xe_info& info);

// clone.cpp: the HDMI monitor as a scaled clone of the panel
bool		xe_clone_register(uint32 offset);
bool		xe_clone_mode_allowed(const intel_xe_info& info);
status_t	xe_clone_start(intel_xe_info& info);
status_t	xe_clone_enable(intel_xe_info& info);
void		xe_clone_disable(intel_xe_info& info);
void		xe_clone_follow(intel_xe_info& info);


#endif	/* INTEL_XE_DRIVER_H */
