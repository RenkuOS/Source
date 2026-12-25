/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef V3D_BOARD_H
#define V3D_BOARD_H


/*!	Which board this is, from the board revision the VideoCore firmware
	reports (mailbox tag 0x00010002), decoded as Raspberry Pi Ltd documents
	the revision codes ("Raspberry Pi revision codes"): bit 23 set marks the
	new-style code, bits 15:12 are the processor, 3 is the BCM2711. Header
	only, so that the host test (src/tests/add-ons/kernel/drivers/
	bcm2711_v3d) runs the same code.
*/


#include <SupportDefs.h>


static const uint32 kRevisionNewStyle = 1 << 23;
static const uint32 kRevisionProcessorBcm2711 = 3;


static inline bool
v3d_board_is_bcm2711(uint32 revision)
{
	return (revision & kRevisionNewStyle) != 0
		&& ((revision >> 12) & 0xf) == kRevisionProcessorBcm2711;
}


#endif	// V3D_BOARD_H
