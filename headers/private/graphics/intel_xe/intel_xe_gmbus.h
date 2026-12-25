/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INTEL_XE_GMBUS_H
#define INTEL_XE_GMBUS_H


/*!	EDID over GMBUS (I2C on the DDC pins), shared by the intel_xe driver and
	the intel_xe_probe driver. Each caller supplies its own register access,
	so the driver's write allow-list and the probe's GMBUS-only mapping stay
	in force. Only GMBUS0 and GMBUS1 are written.
*/


#include <SupportDefs.h>


#define XE_EDID_BLOCK_SIZE	128
#define XE_EDID_MAX_BLOCKS	2	//!< base block and one extension


typedef struct {
	//! Reads a register; \a offset is a BAR0 offset (XE_GMBUS0 ...).
	uint32	(*read)(void* cookie, uint32 offset);
	//! Writes GMBUS0 or GMBUS1; never called for anything else.
	void	(*write)(void* cookie, uint32 offset, uint32 value);
	void*	cookie;
} xe_gmbus_access;


#ifdef __cplusplus
extern "C" {
#endif

/*!	Reads the EDID base block, and the first extension block if the base
	block announces one, from DDC address 0x50 on GMBUS pin \a pin into
	\a edid (XE_EDID_MAX_BLOCKS * XE_EDID_BLOCK_SIZE bytes). On return
	\a _blocks is the number of blocks read and \a _gmbus2 the last GMBUS2
	value. Returns B_BUSY if the controller is active, B_DEV_NOT_READY if
	nothing answers (NAK), B_TIMED_OUT on a time-out; B_OK if at least the
	base block was read. The caller ensures power well 1 is on and DC states
	are off.
*/
status_t	xe_gmbus_read_edid(const xe_gmbus_access* access, uint32 pin,
				uint8* edid, uint32* _blocks, uint32* _gmbus2);

#ifdef __cplusplus
}
#endif


#endif	/* INTEL_XE_GMBUS_H */
