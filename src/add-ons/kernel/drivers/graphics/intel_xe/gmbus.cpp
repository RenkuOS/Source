/*
 * Copyright (c) 2006 Dave Airlie <airlied@linux.ie>
 * Copyright © 2006-2008,2010 Intel Corporation
 * Copyright 2026, The RenkuOS authors.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	EDID over GMBUS. The sequences follow Linux v7.4 intel_gmbus.c:
	do_gmbus_xfer(), gmbus_index_xfer() with a one byte index,
	gmbus_xfer_read_chunk(), gmbus_wait() and gmbus_wait_idle(), without
	interrupts (GMBUS4 is not written) and without the bit-banging fallback.
*/


#include "intel_xe_gmbus.h"

#include <OS.h>

#include "intel_xe_regs.h"


//! Polls GMBUS2 for \a bits for up to 50 ms; a NAK ends the wait early.
static status_t
gmbus_wait(const xe_gmbus_access& io, uint32 bits, uint32& _status)
{
	bigtime_t timeout = system_time() + 50000;
	while (true) {
		_status = io.read(io.cookie, XE_GMBUS2);
		if ((_status & XE_GMBUS_SATOER) != 0)
			return B_DEV_NOT_READY;
		if ((_status & bits) != 0)
			return B_OK;
		if (system_time() > timeout)
			return B_TIMED_OUT;
		snooze(50);
	}
}


//! Waits up to 10 ms for the controller to leave the active state.
static status_t
gmbus_wait_idle(const xe_gmbus_access& io)
{
	bigtime_t timeout = system_time() + 10000;
	while (true) {
		if ((io.read(io.cookie, XE_GMBUS2) & XE_GMBUS_ACTIVE) == 0)
			return B_OK;
		if (system_time() > timeout)
			return B_TIMED_OUT;
		snooze(50);
	}
}


/*!	Reads \a length (at most 256) bytes from DDC address 0x50 at \a index:
	an index cycle, as i2c_transfer() of { write index, read } would do.
	Returns B_DEV_NOT_READY if nothing answers (NAK).
*/
static status_t
gmbus_read(const xe_gmbus_access& io, uint32 pin, uint8 index, uint8* buffer,
	uint32 length, uint32& _status)
{
	status_t status = B_OK;
	// Linux retries once when the first message is not acknowledged:
	// passive adapters sometimes NAK the first try.
	for (int attempt = 0; attempt < 2; attempt++) {
		io.write(io.cookie, XE_GMBUS0, pin | XE_GMBUS_RATE_100KHZ);
		io.write(io.cookie, XE_GMBUS1, XE_GMBUS_SW_RDY | XE_GMBUS_CYCLE_INDEX
			| XE_GMBUS_CYCLE_WAIT | (length << XE_GMBUS_BYTE_COUNT_SHIFT)
			| ((uint32)index << XE_GMBUS_INDEX_SHIFT)
			| (XE_DDC_EDID_ADDRESS << XE_GMBUS_ADDRESS_SHIFT)
			| XE_GMBUS_READ);

		status = B_OK;
		for (uint32 done = 0; done < length;) {
			status = gmbus_wait(io, XE_GMBUS_HW_RDY, _status);
			if (status != B_OK)
				break;
			uint32 value = io.read(io.cookie, XE_GMBUS3);
			for (int i = 0; i < 4 && done < length; i++, value >>= 8)
				buffer[done++] = value & 0xff;
		}
		if (status == B_OK)
			status = gmbus_wait(io, XE_GMBUS_HW_WAIT_PHASE, _status);

		if (status == B_OK) {
			// A STOP cycle, then leave the controller idle and unselected.
			io.write(io.cookie, XE_GMBUS1,
				XE_GMBUS_CYCLE_STOP | XE_GMBUS_SW_RDY);
			if (gmbus_wait_idle(io) != B_OK)
				status = B_TIMED_OUT;
			io.write(io.cookie, XE_GMBUS0, 0);
			return status;
		}

		// NAK or timeout: wait for idle before clearing the error, then
		// reset the controller with the software clear interrupt bit.
		// (On a timeout Linux only deselects the pin and bit-bangs; the
		// reset leaves the controller in a known state instead.)
		if (gmbus_wait_idle(io) != B_OK)
			status = B_TIMED_OUT;
		io.write(io.cookie, XE_GMBUS1, XE_GMBUS_SW_CLR_INT);
		io.write(io.cookie, XE_GMBUS1, 0);
		io.write(io.cookie, XE_GMBUS0, 0);
		if (status != B_DEV_NOT_READY)
			break;
	}
	return status;
}


extern "C" status_t
xe_gmbus_read_edid(const xe_gmbus_access* access, uint32 pin, uint8* edid,
	uint32* _blocks, uint32* _gmbus2)
{
	const xe_gmbus_access& io = *access;
	*_blocks = 0;
	*_gmbus2 = io.read(io.cookie, XE_GMBUS2);
	if ((*_gmbus2 & XE_GMBUS_ACTIVE) != 0)
		return B_BUSY;

	status_t status = gmbus_read(io, pin, 0, edid, XE_EDID_BLOCK_SIZE,
		*_gmbus2);
	if (status != B_OK)
		return status;
	*_blocks = 1;

	// byte 126: number of extension blocks
	if (edid[126] > 0
		&& gmbus_read(io, pin, XE_EDID_BLOCK_SIZE, edid + XE_EDID_BLOCK_SIZE,
			XE_EDID_BLOCK_SIZE, *_gmbus2) == B_OK) {
		*_blocks = 2;
	}
	// what was read is reported even if the extension block failed
	return B_OK;
}
