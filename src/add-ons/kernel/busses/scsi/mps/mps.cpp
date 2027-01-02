/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2009 Yahoo! Inc.
 * Copyright (c) 2011-2015 LSI Corp.
 * Copyright (c) 2013-2015 Avago Technologies
 * Copyright 2026, Alan Shearer, sakison@gmail.com.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*!	SCSI bus module for LSI (Avago) SAS2 host adapters with MPI 2.0
	firmware: SAS2004, SAS2008 (such as the Dell PERC H200), SAS2108,
	SAS2116, SAS2208 and SAS2308.

	The controller logic comes from FreeBSD's sys/dev/mps: the reset and
	doorbell handshake, IOC Facts and IOC Init, the request, reply free and
	reply post queues, scatter/gather lists with chain frames, events, port
	enable, device removal and the completion status mapping. FreeBSD
	attaches it to CAM, which RenkuOS does not have; here it is a SIM for
	the SCSI bus manager instead.

	Each end device and each RAID volume is one target on LUN 0, numbered in
	the order the firmware reports them. Physical disks of a RAID volume
	(IR firmware) stay hidden, as in FreeBSD. Not ported: the persistent
	target mapping (mps_mapping.c), the management ioctls (mps_user.c),
	WarpDrive, EEDP, transport layer retries, MSI-X multi-queue, timeouts
	of SCSI commands with abort and reset recovery, and diag reset recovery.
*/


#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ByteOrder.h>
#include <KernelExport.h>
#include <bus/PCI.h>
#include <bus/SCSI.h>
#include <device_manager.h>
#include <scsi_cmds.h>

#include "mps_haiku.h"


#if B_HOST_IS_BENDIAN
#	error "the MPI structures are used in little endian order"
#endif


//#define TRACE_MPS
#ifdef TRACE_MPS
#	define TRACE(x...) dprintf("mps: " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...) dprintf("mps: " x)


#define MPS_DEVICE_MODULE_NAME		"busses/scsi/mps/driver_v1"
#define MPS_SIM_MODULE_NAME			"busses/scsi/mps/sim/driver_v1"
#define MPS_ID_GENERATOR			"mps/id"
#define MPS_ID_ITEM					"mps/id"
#define MPS_PRETTY_NAME				"LSI SAS2 Host Adapter"

// RenkuOS limits: target IDs are a uchar, and one more is the initiator.
#define MPS_MAX_TARGETS				127
// Request message IDs (SMIDs) in use, SMID 0 included, which is never used.
#define MPS_MAX_REQUESTS			256
// High priority requests, for task management.
#define MPS_HIPRI_REQUESTS			4
// Requests kept back from the SCSI bus manager, for device lookups.
#define MPS_CONFIG_REQUESTS			2
// Reply frames kept for events, on top of one per request.
#define MPS_EVENT_REPLIES			32
// The largest scatter/gather list: 512 KiB in pages, and one for an
// unaligned start.
#define MPS_MAX_SG					129
#define MPS_SENSE_LEN				SCSI_MAX_SENSE_SIZE
#define MPS_SGE_SIZE				12
#define MPS_SGL_OFFSET				96
// FreeBSD's maxio: one page less than the list, for a partial page. Read
// in the disk's blocks (4 MiB on a 4Kn disk), so a segment always stays
// far below the 24-bit element length.
#define MPS_MAX_BLOCKS				((MPS_MAX_SG - 1) * B_PAGE_SIZE / 512)

// As in FreeBSD's mpsvar.h.
#define MPS_DB_MAX_WAIT				2500

#define MPS_PORT_ENABLE_TIMEOUT		(300 * 1000)	// milliseconds
#define MPS_DISCOVERY_TIMEOUT		(60 * 1000)		// milliseconds
#define MPS_INTERNAL_TIMEOUT		(30 * 1000)		// milliseconds
#define MPS_READY_TIMEOUT			(300 * 1000)	// milliseconds
// How often the adapter's state is checked, in tenths of a second.
#define MPS_CHECK_RATE				50


static const struct {
	uint16		device;
	const char*	desc;
} kMpsDevices[] = {
	{ MPI2_MFGPAGE_DEVID_SAS2004, "LSI SAS2004" },
	{ MPI2_MFGPAGE_DEVID_SAS2008, "LSI SAS2008" },
	{ MPI2_MFGPAGE_DEVID_SAS2108_1, "LSI SAS2108" },
	{ MPI2_MFGPAGE_DEVID_SAS2108_2, "LSI SAS2108" },
	{ MPI2_MFGPAGE_DEVID_SAS2108_3, "LSI SAS2108" },
	{ MPI2_MFGPAGE_DEVID_SAS2116_1, "LSI SAS2116" },
	{ MPI2_MFGPAGE_DEVID_SAS2116_2, "LSI SAS2116" },
	{ MPI2_MFGPAGE_DEVID_SAS2208_1, "LSI SAS2208" },
	{ MPI2_MFGPAGE_DEVID_SAS2208_2, "LSI SAS2208" },
	{ MPI2_MFGPAGE_DEVID_SAS2208_3, "LSI SAS2208" },
	{ MPI2_MFGPAGE_DEVID_SAS2208_4, "LSI SAS2208" },
	{ MPI2_MFGPAGE_DEVID_SAS2208_5, "LSI SAS2208" },
	{ MPI2_MFGPAGE_DEVID_SAS2208_6, "LSI SAS2208" },
	{ MPI2_MFGPAGE_DEVID_SAS2308_1, "LSI SAS2308" },
	{ MPI2_MFGPAGE_DEVID_SAS2308_2, "LSI SAS2308" },
	{ MPI2_MFGPAGE_DEVID_SAS2308_3, "LSI SAS2308" },
	{ 0, NULL }
};

static const uint8 kResetMagic[] = { 0x00, 0x0f, 0x04, 0x0b, 0x02, 0x07, 0x0d };


struct mps_softc;

struct mps_request {
	struct mps_softc*	sc;
	uint16				smid;
	uint8				type;
	uint8				flags;
	uint8				target;
	uint16				handle;		// device of a removal or lookup
	uint32				sync_mark;	// the target's writes when a flush went
	uint8*				frame;
	uint8*				chain;
	uint32				chain_phys;
	uint8*				sense;
	uint32				sense_phys;
	uint8*				reply;		// address reply frame, or NULL
	uint32				reply_phys;
	scsi_ccb*			ccb;
	struct mps_request*	next;
};

// Request types
#define MPS_REQ_INTERNAL	0	// polled at attach and detach
#define MPS_REQ_SCSI		1	// a SCSI I/O for the bus manager
#define MPS_REQ_REMOVE		2	// target reset, then remove device
#define MPS_REQ_CONFIG		3	// SAS device page 0 of a new device

// Request flags
#define MPS_REQ_BUSY		(1 << 0)	// the adapter owns it
#define MPS_REQ_DONE		(1 << 1)	// completed, not yet handled
#define MPS_REQ_LOST		(1 << 2)	// given up on; never reused
#define MPS_REQ_RELEASE		(1 << 3)	// a removal's remove device step
#define MPS_REQ_PAGE		(1 << 4)	// a lookup's page read step

struct mps_target {
	uint16				handle;		// 0: no device
	uint16				flags;
	uint16				outstanding;
	struct mps_request*	remove;		// waits for the outstanding I/O
	uint64				identity;	// WWN or SAS address; 0: unknown
	uint32				written;	// writes completed
	uint32				synced;		// of those, flushed to the medium
};

// Target flags
#define MPS_TARGET_HIDDEN		(1 << 0)	// physical disk of a volume
#define MPS_TARGET_VOLUME		(1 << 1)
#define MPS_TARGET_REMOVING		(1 << 2)
#define MPS_TARGET_REMOVE_WAIT	(1 << 3)	// no task management request yet
#define MPS_TARGET_RETIRED		(1 << 4)	// device gone; ID kept for it
#define MPS_TARGET_PROBING		(1 << 5)	// identity being looked up
#define MPS_TARGET_HELD			(1 << 6)	// waits for its old ID to free
#define MPS_TARGET_LOOKUP_WAIT	(1 << 7)	// no request for the lookup yet
#define MPS_TARGET_LOST_IO		(1 << 8)	// I/O failed while it was gone

// Shared by the driver and its rescan thread, which may outlive it.
struct mps_rescan {
	int32					refs;
	int32					state;		// MPS_RESCAN_*
	device_node*			device;		// our device node, for the thread
};

#define MPS_RESCAN_IDLE			0
#define MPS_RESCAN_RUNNING		1
#define MPS_RESCAN_AGAIN		2	// running, and wanted once more

struct mps_softc {
	device_node*			node;
	pci_device_module_info*	pci;
	pci_device*				device;
	int						unit;
	const char*				desc;

	scsi_bus				bus;
	scsi_dpc_cookie			dpc;

	area_id					regs_area;
	volatile uint8*			regs;
	uint32					irq;
	bool					use_msi;
	bool					handler_installed;
	bool					running;	// the bus manager may get DPCs
	bool					failed;		// faulted and given up on
	bool					ir_firmware;
	bool					discovering;
	uint32					probing;		// targets with PROBING set
	uint32					config_busy;	// lookups with a request
	uint32					lookup_wait;	// targets with LOOKUP_WAIT set

	// Rescans for devices that come after the boot-time bus scan.
	bool					rescan_ok;		// from the first scan to uninit
	bool					rescan_wanted;
	struct mps_rescan*		rescan;

	MPI2_IOC_FACTS_REPLY	facts;
	uint32					reqframesz;
	uint32					replyframesz;
	uint32					num_reqs;	// SMIDs, 0 included
	uint32					num_hipri;
	uint32					num_replies;
	uint32					fqdepth;
	uint32					pqdepth;
	uint32					chain_frames;	// per request

	area_id					dma_area;
	uint8*					req_frames;
	uint32					req_phys;
	uint8*					reply_frames;
	uint32					reply_phys;
	volatile uint32*		free_queue;
	uint32					free_phys;
	volatile uint64*		post_queue;
	uint32					post_phys;
	uint32					replyfreeindex;
	uint32					replypostindex;

	struct mps_request*		requests;
	struct mps_request*		free_list;
	struct mps_request*		hipri_list;
	struct mps_request*		done_head;
	struct mps_request*		done_tail;
	struct mps_target		targets[MPS_MAX_TARGETS];
	spinlock				lock;
};


static device_manager_info* gDeviceManager;
static scsi_for_sim_interface* gSCSI;


static void mps_complete(struct mps_softc* sc, struct mps_request* req);


//	#pragma mark - registers and the doorbell


static inline uint32
mps_read(struct mps_softc* sc, uint32 offset)
{
	return *(volatile uint32*)(sc->regs + offset);
}


static inline void
mps_write(struct mps_softc* sc, uint32 offset, uint32 value)
{
	*(volatile uint32*)(sc->regs + offset) = value;
}


static int
mps_lookup(uint16 vendor, uint16 device)
{
	if (vendor != MPI2_MFGPAGE_VENDORID_LSI)
		return -1;
	for (int i = 0; kMpsDevices[i].desc != NULL; i++) {
		if (kMpsDevices[i].device == device)
			return i;
	}
	return -1;
}


/*!	Masks the reply and doorbell interrupts. The handshakes poll the status
	register, which is set whatever the mask.
*/
static void
mps_mask_interrupts(struct mps_softc* sc)
{
	mps_write(sc, MPI2_HOST_INTERRUPT_MASK_OFFSET,
		mps_read(sc, MPI2_HOST_INTERRUPT_MASK_OFFSET)
			| MPI2_HIM_REPLY_INT_MASK | MPI2_HIM_DIM);
}


static void
mps_unmask_reply_interrupt(struct mps_softc* sc)
{
	mps_write(sc, MPI2_HOST_INTERRUPT_MASK_OFFSET,
		mps_read(sc, MPI2_HOST_INTERRUPT_MASK_OFFSET)
			& ~MPI2_HIM_REPLY_INT_MASK);
}


static status_t
mps_diag_reset(struct mps_softc* sc)
{
	mps_write(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);

	// Push the magic sequence until the diagnostic register is writable.
	uint32 reg = 0;
	bool enabled = false;
	for (int tries = 0; tries < 20 && !enabled; tries++) {
		for (size_t i = 0; i < sizeof(kResetMagic); i++)
			mps_write(sc, MPI2_WRITE_SEQUENCE_OFFSET, kResetMagic[i]);
		snooze(100000);
		reg = mps_read(sc, MPI2_HOST_DIAGNOSTIC_OFFSET);
		enabled = (reg & MPI2_DIAG_DIAG_WRITE_ENABLE) != 0;
	}
	if (!enabled) {
		ERROR("diag reset: the diagnostic register stays locked\n");
		return B_TIMED_OUT;
	}

	mps_write(sc, MPI2_HOST_DIAGNOSTIC_OFFSET, reg | MPI2_DIAG_RESET_ADAPTER);

	// Wait up to 300 seconds, as FreeBSD does: 256 ms first for the reset
	// timing, then in steps of 50 ms.
	status_t status = B_TIMED_OUT;
	snooze(256000);
	for (int i = 0; i < 6000; i++) {
		if ((mps_read(sc, MPI2_HOST_DIAGNOSTIC_OFFSET)
				& MPI2_DIAG_RESET_ADAPTER) == 0
			&& (mps_read(sc, MPI2_DOORBELL_OFFSET) & MPI2_IOC_STATE_MASK)
				!= MPI2_IOC_STATE_RESET) {
			status = B_OK;
			break;
		}
		snooze(50000);
	}

	mps_write(sc, MPI2_WRITE_SEQUENCE_OFFSET, 0);
	if (status != B_OK)
		ERROR("diag reset: the adapter stays in reset\n");
	// The reset may have changed the interrupt mask.
	mps_mask_interrupts(sc);
	return status;
}


/*!	Waits for the adapter to take a doorbell word: up to <timeout>
	seconds.
*/
static status_t
mps_wait_db_ack(struct mps_softc* sc, int timeout)
{
	for (int count = 2000 * timeout; count > 0; count--) {
		uint32 status = mps_read(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET);
		if (status == 0xffffffff)
			break;
		if ((status & MPI2_HIS_SYS2IOC_DB_STATUS) == 0)
			return B_OK;
		if ((status & MPI2_HIS_IOC2SYS_DB_STATUS) != 0
			&& (mps_read(sc, MPI2_DOORBELL_OFFSET) & MPI2_IOC_STATE_MASK)
				== MPI2_IOC_STATE_FAULT) {
			ERROR("adapter fault during the handshake\n");
			return B_ERROR;
		}
		spin(500);
	}
	return B_TIMED_OUT;
}


/*!	Waits for the adapter to offer the next doorbell word. */
static status_t
mps_wait_db_int(struct mps_softc* sc)
{
	for (int retry = 0; retry < MPS_DB_MAX_WAIT; retry++) {
		if ((mps_read(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET)
				& MPI2_HIS_IOC2SYS_DB_STATUS) != 0)
			return B_OK;
		snooze(2000);
	}
	return B_TIMED_OUT;
}


/*!	Sends a request and reads its reply through the doorbell, before the
	queues are set up. A reply longer than <replySize> is read and dropped,
	so that the adapter does not hang.
*/
static status_t
mps_request_sync(struct mps_softc* sc, void* request, size_t requestSize,
	void* reply, size_t replySize)
{
	mps_write(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
	if ((mps_read(sc, MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_USED) != 0)
		return B_BUSY;

	uint32 count = (requestSize + 3) / 4;
	mps_write(sc, MPI2_DOORBELL_OFFSET,
		(MPI2_FUNCTION_HANDSHAKE << MPI2_DOORBELL_FUNCTION_SHIFT)
			| (count << MPI2_DOORBELL_ADD_DWORDS_SHIFT));

	if (mps_wait_db_int(sc) != B_OK
		|| (mps_read(sc, MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_USED) == 0) {
		ERROR("the doorbell does not activate\n");
		return B_IO_ERROR;
	}
	mps_write(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
	if (mps_wait_db_ack(sc, 5) != B_OK) {
		ERROR("doorbell handshake failed\n");
		return B_IO_ERROR;
	}

	// Clock out the request in 32-bit words.
	const uint32* data32 = (const uint32*)request;
	for (uint32 i = 0; i < count; i++) {
		mps_write(sc, MPI2_DOORBELL_OFFSET, data32[i]);
		if (mps_wait_db_ack(sc, 5) != B_OK) {
			ERROR("timeout while writing the doorbell\n");
			return B_IO_ERROR;
		}
	}

	// Clock in the reply in 16-bit words. Its length, in 32-bit words, is
	// in the 3rd byte (MsgLength): read the first two words, then the rest.
	uint16* data16 = (uint16*)reply;
	memset(reply, 0, replySize);
	for (uint32 i = 0; i < 2; i++) {
		if (mps_wait_db_int(sc) != B_OK) {
			ERROR("timeout reading doorbell word %" B_PRIu32 "\n", i);
			return B_IO_ERROR;
		}
		data16[i] = mps_read(sc, MPI2_DOORBELL_OFFSET)
			& MPI2_DOORBELL_DATA_MASK;
		mps_write(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
	}

	uint32 iocWords = ((MPI2_DEFAULT_REPLY*)reply)->MsgLength * 2;
	uint32 fit = replySize / 4 * 2;
	for (uint32 i = 2; i < iocWords; i++) {
		if (mps_wait_db_int(sc) != B_OK) {
			ERROR("timeout reading doorbell word %" B_PRIu32 "\n", i);
			return B_IO_ERROR;
		}
		uint16 word = mps_read(sc, MPI2_DOORBELL_OFFSET)
			& MPI2_DOORBELL_DATA_MASK;
		if (i < fit)
			data16[i] = word;
		mps_write(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
	}
	if (iocWords > fit) {
		ERROR("dropped %" B_PRIu32 " words of a doorbell reply\n",
			iocWords - fit);
	}

	if (mps_wait_db_int(sc) != B_OK) {
		ERROR("timeout waiting to leave the doorbell\n");
		return B_IO_ERROR;
	}
	if ((mps_read(sc, MPI2_DOORBELL_OFFSET) & MPI2_DOORBELL_USED) != 0)
		ERROR("warning: the doorbell is still active\n");
	mps_write(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET, 0);
	return B_OK;
}


static status_t
mps_message_unit_reset(struct mps_softc* sc)
{
	mps_write(sc, MPI2_DOORBELL_OFFSET,
		MPI2_FUNCTION_IOC_MESSAGE_UNIT_RESET << MPI2_DOORBELL_FUNCTION_SHIFT);
	if (mps_wait_db_ack(sc, 5) != B_OK) {
		ERROR("message unit reset: doorbell handshake failed\n");
		return B_TIMED_OUT;
	}
	return B_OK;
}


/*!	Brings the adapter to the READY state, resetting it as needed, as
	mps_transition_ready() does.
*/
static status_t
mps_transition_ready(struct mps_softc* sc)
{
	// FreeBSD tries 1200 times, but one diag reset can take 300 seconds:
	// bound the total time too (300 seconds, plus the reset under way),
	// as this runs in the boot thread. A failed reset is retried, as
	// FreeBSD does: its unlock step can fail for a moment.
	bigtime_t deadline = system_time() + MPS_READY_TIMEOUT * 1000LL;
	for (int tries = 0; tries < 1200 && system_time() < deadline; tries++) {
		uint32 reg = mps_read(sc, MPI2_DOORBELL_OFFSET);

		if ((reg & MPI2_DOORBELL_USED) != 0) {
			// Not ready to talk: reset it.
			mps_diag_reset(sc);
			snooze(50000);
			continue;
		}

		if ((reg & MPI2_DOORBELL_WHO_INIT_MASK)
				== (MPI2_WHOINIT_PCI_PEER << MPI2_DOORBELL_WHO_INIT_SHIFT)) {
			ERROR("the adapter is under the control of another host\n");
			return B_NOT_ALLOWED;
		}

		uint32 state = reg & MPI2_IOC_STATE_MASK;
		if (state == MPI2_IOC_STATE_READY)
			return B_OK;
		if (state == MPI2_IOC_STATE_FAULT) {
			ERROR("adapter fault %#" B_PRIx32 ", resetting\n",
				reg & MPI2_DOORBELL_FAULT_CODE_MASK);
			mps_diag_reset(sc);
		} else if (state == MPI2_IOC_STATE_OPERATIONAL) {
			// Take it over.
			mps_message_unit_reset(sc);
		} else if (state != MPI2_IOC_STATE_RESET) {
			ERROR("unknown adapter state %#" B_PRIx32 "\n", state);
			return B_ERROR;
		}

		snooze(50000);
	}

	// A reset may have finished just at the deadline.
	if ((mps_read(sc, MPI2_DOORBELL_OFFSET) & (MPI2_DOORBELL_USED
			| MPI2_IOC_STATE_MASK)) == MPI2_IOC_STATE_READY)
		return B_OK;

	ERROR("the adapter does not become ready\n");
	return B_TIMED_OUT;
}


static status_t
mps_get_iocfacts(struct mps_softc* sc)
{
	MPI2_IOC_FACTS_REQUEST request;
	memset(&request, 0, sizeof(request));
	request.Function = MPI2_FUNCTION_IOC_FACTS;

	// Older firmware sometimes needs retries, as FreeBSD notes.
	status_t status = B_ERROR;
	for (int retry = 0; retry < 5; retry++) {
		status = mps_request_sync(sc, &request, sizeof(request), &sc->facts,
			sizeof(sc->facts));
		if (status == B_OK)
			break;
		snooze(1000);
	}
	return status;
}


static status_t
mps_send_iocinit(struct mps_softc* sc)
{
	MPI2_IOC_INIT_REQUEST init;
	memset(&init, 0, sizeof(init));
	init.Function = MPI2_FUNCTION_IOC_INIT;
	init.WhoInit = MPI2_WHOINIT_HOST_DRIVER;
	init.MsgVersion = MPI2_VERSION;
	init.HeaderVersion = MPI2_HEADER_VERSION;
	init.SystemRequestFrameSize = sc->reqframesz / 4;
	init.ReplyDescriptorPostQueueDepth = sc->pqdepth;
	init.ReplyFreeQueueDepth = sc->fqdepth;
	// All of the DMA memory is below 4 GiB: the high halves stay 0.
	init.SystemRequestFrameBaseAddress.Low = sc->req_phys;
	init.ReplyDescriptorPostQueueAddress.Low = sc->post_phys;
	init.ReplyFreeQueueAddress.Low = sc->free_phys;
	uint64 now = real_time_clock_usecs() / 1000;
	init.TimeStamp.High = (uint32)(now >> 32);
	init.TimeStamp.Low = (uint32)now;

	status_t status = B_ERROR;
	for (int retry = 0; retry < 5; retry++) {
		MPI2_IOC_INIT_REPLY reply;
		status = mps_request_sync(sc, &init, sizeof(init), &reply,
			sizeof(reply));
		if (status == B_OK && (reply.IOCStatus & MPI2_IOCSTATUS_MASK)
				!= MPI2_IOCSTATUS_SUCCESS) {
			ERROR("IOC Init status %#x\n", reply.IOCStatus);
			status = B_IO_ERROR;
		}
		if (status == B_OK)
			break;
		snooze(1000);
	}
	return status;
}


//	#pragma mark - queues and requests


/*!	The chain frames a list of <count> scatter/gather elements needs, as
	mps_build_sgl() lays it out.
*/
static uint32
mps_chain_frames_needed(struct mps_softc* sc, uint32 count)
{
	uint32 mainSlots = (sc->reqframesz - MPS_SGL_OFFSET) / MPS_SGE_SIZE;
	uint32 chainSlots = sc->reqframesz / MPS_SGE_SIZE;
	if (count <= mainSlots)
		return 0;

	// Each full frame ends with a chain element; the last one need not.
	uint32 left = count - (mainSlots - 1);
	uint32 frames = 1;
	while (left > chainSlots) {
		left -= chainSlots - 1;
		frames++;
	}
	return frames;
}


/*!	Sizes the queues from the IOC Facts, as mps_resize_queues() does, but
	for a fixed number of requests, and with a reply post queue deep enough
	for every request and every reply frame at once.
*/
static status_t
mps_size_queues(struct mps_softc* sc)
{
	const MPI2_IOC_FACTS_REPLY& facts = sc->facts;

	sc->reqframesz = facts.IOCRequestFrameSize * 4;
	sc->replyframesz = facts.ReplyFrameSize * 4;
	if (sc->reqframesz < MPS_SGL_OFFSET + 2 * MPS_SGE_SIZE
		|| sc->reqframesz > B_PAGE_SIZE
		|| sc->replyframesz < sizeof(MPI2_SCSI_IO_REPLY)
		|| sc->replyframesz > B_PAGE_SIZE) {
		ERROR("unsupported frame sizes: request %" B_PRIu32 ", reply %"
			B_PRIu32 "\n", sc->reqframesz, sc->replyframesz);
		return B_NOT_SUPPORTED;
	}

	sc->num_hipri = min_c(facts.HighPriorityCredit, MPS_HIPRI_REQUESTS);
	uint32 normal = min_c(facts.RequestCredit,
		MPS_MAX_REQUESTS - 1 - sc->num_hipri);
	if (sc->num_hipri < 1 || normal < 4) {
		ERROR("the adapter allows too few requests (%u, %u)\n",
			facts.RequestCredit, facts.HighPriorityCredit);
		return B_NOT_SUPPORTED;
	}

	for (;;) {
		sc->num_reqs = 1 + sc->num_hipri + normal;
		sc->num_replies = sc->num_hipri + normal + MPS_EVENT_REPLIES;
		// Both depths are multiples of 16, and leave one entry unused.
		sc->fqdepth = (sc->num_replies + 1 + 15) & ~15;
		sc->pqdepth = (sc->num_reqs + sc->num_replies + 1 + 15) & ~15;
		if (sc->pqdepth <= facts.MaxReplyDescriptorPostQueueDepth)
			break;
		if (normal <= 16) {
			ERROR("the reply post queue is too short (%u)\n",
				facts.MaxReplyDescriptorPostQueueDepth);
			return B_NOT_SUPPORTED;
		}
		normal -= 16;
	}

	sc->chain_frames = mps_chain_frames_needed(sc, MPS_MAX_SG);
	if (sc->chain_frames > facts.MaxChainDepth) {
		ERROR("the adapter allows only %u chain frames, %" B_PRIu32
			" are needed\n", facts.MaxChainDepth, sc->chain_frames);
		return B_NOT_SUPPORTED;
	}

	TRACE("%" B_PRIu32 " requests, %" B_PRIu32 " replies, queues %" B_PRIu32
		"/%" B_PRIu32 ", %" B_PRIu32 " chain frames each\n", sc->num_reqs,
		sc->num_replies, sc->fqdepth, sc->pqdepth, sc->chain_frames);
	return B_OK;
}


/*!	Allocates the request, chain, sense and reply frames and both reply
	queues in one physically contiguous area below 4 GiB: IOC Init takes
	only the low halves of most of these addresses, and FreeBSD keeps them
	all below 4 GiB too.
*/
static status_t
mps_alloc_dma(struct mps_softc* sc)
{
	size_t requestsSize = sc->reqframesz * sc->num_reqs;
	size_t chainOffset = requestsSize;
	size_t chainSize = sc->reqframesz * sc->chain_frames * sc->num_reqs;
	size_t senseOffset = chainOffset + chainSize;
	size_t senseSize = MPS_SENSE_LEN * sc->num_reqs;
	size_t replyOffset = (senseOffset + senseSize + 15) & ~(size_t)15;
	size_t replySize = sc->replyframesz * sc->fqdepth;
	size_t freeOffset = (replyOffset + replySize + 15) & ~(size_t)15;
	size_t freeSize = sizeof(uint32) * sc->fqdepth;
	size_t postOffset = (freeOffset + freeSize + 15) & ~(size_t)15;
	size_t postSize = sizeof(uint64) * sc->pqdepth;
	size_t size = (postOffset + postSize + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);

	void* address;
	sc->dma_area = create_area("mps queues", &address, B_ANY_KERNEL_ADDRESS,
		size, B_32_BIT_CONTIGUOUS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (sc->dma_area < 0)
		return sc->dma_area;

	physical_entry entry;
	status_t status = get_memory_map(address, B_PAGE_SIZE, &entry, 1);
	if (status != B_OK)
		return status;
	if (entry.address + size > ((phys_addr_t)1 << 32))
		return B_NO_MEMORY;

	memset(address, 0, size);
	uint8* base = (uint8*)address;
	uint32 phys = (uint32)entry.address;
	sc->req_frames = base;
	sc->req_phys = phys;
	sc->reply_frames = base + replyOffset;
	sc->reply_phys = phys + replyOffset;
	sc->free_queue = (volatile uint32*)(base + freeOffset);
	sc->free_phys = phys + freeOffset;
	sc->post_queue = (volatile uint64*)(base + postOffset);
	sc->post_phys = phys + postOffset;

	sc->requests = new(std::nothrow) mps_request[sc->num_reqs];
	if (sc->requests == NULL)
		return B_NO_MEMORY;
	memset(sc->requests, 0, sizeof(mps_request) * sc->num_reqs);

	// The adapter finds a request frame by its SMID. SMID 0 is never used,
	// as the firmware spec asks; SMIDs 1 to num_hipri are high priority.
	sc->free_list = sc->hipri_list = NULL;
	for (uint32 smid = sc->num_reqs - 1; smid >= 1; smid--) {
		struct mps_request* req = &sc->requests[smid];
		req->sc = sc;
		req->smid = smid;
		req->frame = base + sc->reqframesz * smid;
		req->chain = base + chainOffset
			+ sc->reqframesz * sc->chain_frames * smid;
		req->chain_phys = phys + chainOffset
			+ sc->reqframesz * sc->chain_frames * smid;
		req->sense = base + senseOffset + MPS_SENSE_LEN * smid;
		req->sense_phys = phys + senseOffset + MPS_SENSE_LEN * smid;
		if (smid <= sc->num_hipri) {
			req->next = sc->hipri_list;
			sc->hipri_list = req;
		} else {
			req->next = sc->free_list;
			sc->free_list = req;
		}
	}
	return B_OK;
}


/*!	Fills the reply free queue and marks the reply post queue unused, as
	mps_init_queues() does. Only num_replies frames are handed out: the
	adapter takes the queue for full when both indices are equal.
*/
static void
mps_init_queues(struct mps_softc* sc)
{
	memset((void*)sc->post_queue, 0xff, sizeof(uint64) * sc->pqdepth);
	for (uint32 i = 0; i < sc->fqdepth; i++)
		sc->free_queue[i] = sc->reply_phys + i * sc->replyframesz;
	sc->replyfreeindex = sc->num_replies;
	sc->replypostindex = 0;
}


/*!	Takes a request off a free list. Called with the lock held. */
static struct mps_request*
mps_take_request(struct mps_softc* sc, bool highPriority)
{
	struct mps_request** list = highPriority ? &sc->hipri_list
		: &sc->free_list;
	struct mps_request* req = *list;
	if (req == NULL)
		return NULL;

	*list = req->next;
	memset(req->frame, 0, sc->reqframesz);
	req->type = MPS_REQ_INTERNAL;
	req->flags = 0;
	req->handle = 0;
	req->reply = NULL;
	req->ccb = NULL;
	req->next = NULL;
	return req;
}


static struct mps_request*
mps_get_request(struct mps_softc* sc, bool highPriority)
{
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	struct mps_request* req = mps_take_request(sc, highPriority);
	release_spinlock(&sc->lock);
	restore_interrupts(state);
	return req;
}


/*!	Hands a reply frame back to the adapter. Called with the lock held. */
static void
mps_free_reply(struct mps_softc* sc, uint32 replyPhys)
{
	if (++sc->replyfreeindex >= sc->fqdepth)
		sc->replyfreeindex = 0;
	sc->free_queue[sc->replyfreeindex] = replyPhys;
	memory_write_barrier();
	mps_write(sc, MPI2_REPLY_FREE_HOST_INDEX_OFFSET, sc->replyfreeindex);
}


static void mps_kick_removals(struct mps_softc* sc);
static void mps_kick_lookups(struct mps_softc* sc);
static void mps_dpc(void* arg);
static void mps_send_remove_device(struct mps_softc* sc,
	struct mps_request* req);


/*!	Returns a request and its reply frame. Called with the lock held. */
static void
mps_put_request(struct mps_softc* sc, struct mps_request* req)
{
	if ((req->flags & MPS_REQ_LOST) != 0)
		return;

	if (req->reply != NULL)
		mps_free_reply(sc, req->reply_phys);
	req->reply = NULL;
	req->ccb = NULL;
	req->flags = 0;
	if (req->smid <= sc->num_hipri) {
		req->next = sc->hipri_list;
		sc->hipri_list = req;
		// A removal may be waiting for a task management request.
		mps_kick_removals(sc);
	} else {
		req->next = sc->free_list;
		sc->free_list = req;
		// A device lookup may be waiting for a request.
		mps_kick_lookups(sc);
	}
}


static void
mps_release_request(struct mps_softc* sc, struct mps_request* req)
{
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	mps_put_request(sc, req);
	release_spinlock(&sc->lock);
	restore_interrupts(state);
}


/*!	Posts a request descriptor. The two halves must not interleave with
	another CPU's: called with the lock held.
*/
static void
mps_post(struct mps_softc* sc, struct mps_request* req, uint8 requestFlags,
	uint16 handle)
{
	MPI2_REQUEST_DESCRIPTOR_UNION desc;
	memset(&desc, 0, sizeof(desc));
	desc.Default.RequestFlags = requestFlags;
	desc.Default.SMID = req->smid;
	if (requestFlags == MPI2_REQ_DESCRIPT_FLAGS_SCSI_IO)
		desc.SCSIIO.DevHandle = handle;

	req->flags |= MPS_REQ_BUSY;
	memory_write_barrier();
	mps_write(sc, MPI2_REQUEST_DESCRIPTOR_POST_LOW_OFFSET, desc.Words.Low);
	mps_write(sc, MPI2_REQUEST_DESCRIPTOR_POST_HIGH_OFFSET, desc.Words.High);
}


static void
mps_post_locked(struct mps_softc* sc, struct mps_request* req,
	uint8 requestFlags, uint16 handle)
{
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	mps_post(sc, req, requestFlags, handle);
	release_spinlock(&sc->lock);
	restore_interrupts(state);
}


//	#pragma mark - targets and events


static struct mps_target*
mps_find_target(struct mps_softc* sc, uint16 handle)
{
	if (handle == 0)
		return NULL;
	for (int i = 0; i < MPS_MAX_TARGETS; i++) {
		if (sc->targets[i].handle == handle)
			return &sc->targets[i];
	}
	return NULL;
}


/*!	Records a device handle under the next free target ID, or returns the
	target that has it already. Called with the lock held.

	A target ID whose device went away is never given to another device
	during this boot: the SCSI bus manager is not told about removals, so
	the old device's node may still send I/O to that ID. Only the same
	device, by its WWN or SAS address, gets it back (mps_finish_lookup(),
	mps_removal_step()), if it lost no data (mps_find_gone()). The limit is
	MPS_MAX_TARGETS IDs for all distinct devices seen in one boot.
*/
static struct mps_target*
mps_add_target(struct mps_softc* sc, uint16 handle, uint8 flags)
{
	if (handle == 0)
		return NULL;

	struct mps_target* target = mps_find_target(sc, handle);
	if (target != NULL)
		return target;

	for (int i = 0; i < MPS_MAX_TARGETS; i++) {
		target = &sc->targets[i];
		if (target->handle == 0 && (target->flags & MPS_TARGET_RETIRED) == 0
			&& target->outstanding == 0 && target->remove == NULL) {
			target->handle = handle;
			target->flags = flags;
			target->identity = 0;
			target->written = target->synced = 0;
			TRACE("target %d: handle %#x%s\n", i, handle,
				(flags & MPS_TARGET_VOLUME) != 0 ? " (volume)" : "");
			return target;
		}
	}

	ERROR("no target ID left for handle %#x: removed devices keep theirs "
		"until reboot\n", handle);
	return NULL;
}


/*!	Sends the target reset that starts the removal of a device, as
	mpssas_prepare_remove() does, or leaves the target waiting for a
	task management request. Called with the lock held.
*/
static void
mps_start_removal(struct mps_softc* sc, struct mps_target* target)
{
	struct mps_request* req = mps_take_request(sc, true);
	if (req == NULL) {
		target->flags |= MPS_TARGET_REMOVE_WAIT;
		return;
	}
	target->flags &= ~MPS_TARGET_REMOVE_WAIT;

	req->type = MPS_REQ_REMOVE;
	req->target = target - sc->targets;
	req->handle = target->handle;

	MPI2_SCSI_TASK_MANAGE_REQUEST* tm
		= (MPI2_SCSI_TASK_MANAGE_REQUEST*)req->frame;
	tm->Function = MPI2_FUNCTION_SCSI_TASK_MGMT;
	tm->DevHandle = target->handle;
	tm->TaskType = MPI2_SCSITASKMGMT_TASKTYPE_TARGET_RESET;
	// SAS hard link reset, or SATA link reset.
	tm->MsgFlags = MPI2_SCSITASKMGMT_MSGFLAGS_LINK_RESET;
	mps_post(sc, req, MPI2_REQ_DESCRIPT_FLAGS_HIGH_PRIORITY, 0);
}


/*!	Starts removals that waited for a task management request. Called with
	the lock held, after one was freed.
*/
static void
mps_kick_removals(struct mps_softc* sc)
{
	if (sc->failed)
		return;

	for (int i = 0; i < MPS_MAX_TARGETS && sc->hipri_list != NULL; i++) {
		if ((sc->targets[i].flags & MPS_TARGET_REMOVE_WAIT) != 0)
			mps_start_removal(sc, &sc->targets[i]);
	}
}


/*!	Has the bus scanned again for a device that came after the boot-time
	scan; mps_dpc() starts the rescan thread. Called with the lock held.
*/
static void
mps_want_rescan(struct mps_softc* sc)
{
	if (!sc->rescan_ok)
		return;
	sc->rescan_wanted = true;
	gSCSI->schedule_dpc(sc->bus, sc->dpc, mps_dpc, sc);
}


/*!	Posts a config request for SAS device page 0 of the lookup's device:
	its header first, then the page, of <length> 32-bit words and the
	version the header gave, into the request's sense buffer, as
	mps_config_get_sas_device_pg0() does.
	Called with the lock held.
*/
static void
mps_send_lookup(struct mps_softc* sc, struct mps_request* req, uint16 length,
	uint8 version)
{
	memset(req->frame, 0, sc->reqframesz);
	MPI2_CONFIG_REQUEST* request = (MPI2_CONFIG_REQUEST*)req->frame;
	request->Function = MPI2_FUNCTION_CONFIG;
	request->Action = length == 0 ? MPI2_CONFIG_ACTION_PAGE_HEADER
		: MPI2_CONFIG_ACTION_PAGE_READ_CURRENT;
	request->Header.PageType = MPI2_CONFIG_PAGETYPE_EXTENDED;
	request->ExtPageType = MPI2_CONFIG_EXTPAGETYPE_SAS_DEVICE;
	request->Header.PageNumber = 0;
	request->Header.PageVersion = version;
	request->ExtPageLength = length;
	request->PageAddress = MPI2_SAS_DEVICE_PGAD_FORM_HANDLE | req->handle;

	// One element, adapter to host; without data, a zero-length one.
	MPI2_SGE_SIMPLE64* sge = (MPI2_SGE_SIMPLE64*)&request->PageBufferSGE;
	sge->FlagsLength = (uint32)length * 4
		| ((uint32)(MPI2_SGE_FLAGS_SIMPLE_ELEMENT
			| MPI2_SGE_FLAGS_LAST_ELEMENT | MPI2_SGE_FLAGS_END_OF_BUFFER
			| MPI2_SGE_FLAGS_END_OF_LIST | MPI2_SGE_FLAGS_64_BIT_ADDRESSING)
			<< MPI2_SGE_FLAGS_SHIFT);
	sge->Address.Low = req->sense_phys;
	sge->Address.High = 0;
	mps_post(sc, req, MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE, 0);
}


/*!	Starts looking up a new device's identity, or leaves its target
	waiting for a request. At most MPS_CONFIG_REQUESTS lookups run at
	once, so that a SCSI I/O always finds a request. Called with the lock
	held.
*/
static void
mps_start_lookup(struct mps_softc* sc, struct mps_target* target)
{
	struct mps_request* req = NULL;
	if (sc->config_busy < MPS_CONFIG_REQUESTS)
		req = mps_take_request(sc, false);
	if (req == NULL) {
		if ((target->flags & MPS_TARGET_LOOKUP_WAIT) == 0) {
			target->flags |= MPS_TARGET_LOOKUP_WAIT;
			sc->lookup_wait++;
		}
		return;
	}
	if ((target->flags & MPS_TARGET_LOOKUP_WAIT) != 0) {
		target->flags &= ~MPS_TARGET_LOOKUP_WAIT;
		sc->lookup_wait--;
	}
	sc->config_busy++;
	target->outstanding++;

	req->type = MPS_REQ_CONFIG;
	req->target = target - sc->targets;
	req->handle = target->handle;
	mps_send_lookup(sc, req, 0, MPI2_SASDEVICE0_PAGEVERSION);
}


/*!	Starts lookups that waited for a request. Called with the lock held,
	after one was freed.
*/
static void
mps_kick_lookups(struct mps_softc* sc)
{
	if (sc->failed)
		return;

	for (int i = 0; i < MPS_MAX_TARGETS && sc->lookup_wait != 0
			&& sc->free_list != NULL && sc->config_busy < MPS_CONFIG_REQUESTS;
			i++) {
		if ((sc->targets[i].flags
				& (MPS_TARGET_LOOKUP_WAIT | MPS_TARGET_REMOVING))
				== MPS_TARGET_LOOKUP_WAIT)
			mps_start_lookup(sc, &sc->targets[i]);
	}
}


/*!	Gives a new device's handle to the target it had before: <to> is
	retired, so it has no I/O, and <from> was never visible, so it has
	none either. Called with the lock held.
*/
static void
mps_move_target(struct mps_softc* sc, struct mps_target* from,
	struct mps_target* to)
{
	TRACE("target %d: handle %#x is back (was looked up as target %d)\n",
		(int)(to - sc->targets), from->handle, (int)(from - sc->targets));
	to->handle = from->handle;
	to->flags = from->flags & MPS_TARGET_HIDDEN;
	to->written = to->synced = 0;
	from->handle = 0;
	from->flags = 0;
	from->identity = 0;
}


/*!	Returns the target of a device that went away, or is going, with the
	given identity, or NULL. Called with the lock held.

	The SCSI bus manager was not told the device went, so the old node, and
	a file system mounted on it, works again once the ID is back. That is
	safe only if the device lost no data the file system thinks it wrote:
	no I/O in flight at the removal, no write not flushed yet (its cache
	may have dropped it), and no write or flush failed while it was gone.
	A device that lost some gets a new ID, and the old node stays dead.
	One that was never visible (PROBING, HELD) has no node to give back.
	shortcut: a disk changed on another machine while it was out is not
	detected; it is taken back as it is.
*/
static struct mps_target*
mps_find_gone(struct mps_softc* sc, uint64 identity, struct mps_target* self)
{
	if (identity == 0)
		return NULL;
	for (int i = 0; i < MPS_MAX_TARGETS; i++) {
		struct mps_target* target = &sc->targets[i];
		if (target != self && target->identity == identity
			&& (target->flags & (MPS_TARGET_RETIRED | MPS_TARGET_REMOVING))
				!= 0
			&& (target->flags & (MPS_TARGET_LOST_IO | MPS_TARGET_PROBING
				| MPS_TARGET_HELD)) == 0)
			return target;
	}
	return NULL;
}


/*!	Returns the target of a device that waits for the given identity's
	old target ID and is not going again, or NULL. Called with the lock
	held.
*/
static struct mps_target*
mps_find_held(struct mps_softc* sc, uint64 identity)
{
	if (identity == 0)
		return NULL;
	for (int i = 0; i < MPS_MAX_TARGETS; i++) {
		struct mps_target* target = &sc->targets[i];
		if (target->identity == identity && (target->flags
				& (MPS_TARGET_HELD | MPS_TARGET_REMOVING)) == MPS_TARGET_HELD)
			return target;
	}
	return NULL;
}


/*!	A new device's identity is known (0 if not): give it its old target
	ID if it had one, or make it visible under the one it got. Called with
	the lock held.
*/
static void
mps_finish_lookup(struct mps_softc* sc, struct mps_target* target,
	uint64 identity)
{
	sc->probing--;
	target->flags &= ~MPS_TARGET_PROBING;
	target->identity = identity;

	struct mps_target* old = mps_find_gone(sc, identity, target);
	if (old != NULL && (old->flags & MPS_TARGET_RETIRED) != 0) {
		// Its old node works again; a rescan would not find it new.
		mps_move_target(sc, target, old);
		return;
	}
	if (old != NULL) {
		// Back before its removal finished: wait for it.
		target->flags |= MPS_TARGET_HELD;
		return;
	}
	mps_want_rescan(sc);
}


/*!	Continues a lookup when its request completes. Called with the lock
	held.
*/
static void
mps_lookup_step(struct mps_softc* sc, struct mps_request* req)
{
	struct mps_target* target = &sc->targets[req->target];
	MPI2_CONFIG_REPLY* reply = (MPI2_CONFIG_REPLY*)req->reply;
	uint16 iocStatus = reply != NULL
		? reply->IOCStatus & MPI2_IOCSTATUS_MASK
		: MPI2_IOCSTATUS_INTERNAL_ERROR;
	// The device may be going again: then its removal ends the lookup.
	bool current = (target->flags
		& (MPS_TARGET_PROBING | MPS_TARGET_REMOVING)) == MPS_TARGET_PROBING;

	uint16 length = 0;
	if ((req->flags & MPS_REQ_PAGE) == 0 && iocStatus == MPI2_IOCSTATUS_SUCCESS)
		length = min_c(reply->ExtPageLength, MPS_SENSE_LEN / 4);
	if (length > 0 && current) {
		// The request is reused: hand its reply frame back now.
		mps_free_reply(sc, req->reply_phys);
		req->reply = NULL;
		req->flags |= MPS_REQ_PAGE;
		mps_send_lookup(sc, req, length, reply->Header.PageVersion);
		return;
	}

	// The WWN, which SATA devices report too, or else the SAS address of
	// a SAS device. A SATA device's SAS address belongs to the adapter's
	// phy, not to the disk: another disk in the same slot has it too.
	uint64 identity = 0;
	if ((req->flags & MPS_REQ_PAGE) != 0
		&& iocStatus == MPI2_IOCSTATUS_SUCCESS) {
		const MPI2_CONFIG_PAGE_SAS_DEV_0* page
			= (const MPI2_CONFIG_PAGE_SAS_DEV_0*)req->sense;
		if (reply->ExtPageLength * 4
				>= offsetof(MPI2_CONFIG_PAGE_SAS_DEV_0, DeviceName)
					+ sizeof(page->DeviceName)) {
			identity = (uint64)page->DeviceName.High << 32
				| page->DeviceName.Low;
			// Only a registered WWN (NAA 5 or 6): some devices report a
			// placeholder, which another device may report too.
			if ((identity >> 60) != 5 && (identity >> 60) != 6)
				identity = 0;
			// Firmware may give a SATA disk without a WWN its phy's SAS
			// address as its name: another disk in that slot gets it too.
			uint64 address = (uint64)page->SASAddress.High << 32
				| page->SASAddress.Low;
			if ((page->DeviceInfo & MPI2_SAS_DEVICE_INFO_SATA_DEVICE) != 0
				&& identity == address)
				identity = 0;
			if (identity == 0
				&& (page->DeviceInfo & MPI2_SAS_DEVICE_INFO_SSP_TARGET) != 0) {
				identity = address;
			}
		}
	} else if (iocStatus != MPI2_IOCSTATUS_SUCCESS) {
		ERROR("looking up handle %#x failed: status %#x\n", req->handle,
			iocStatus);
	} else if (current) {
		ERROR("handle %#x has an empty device page\n", req->handle);
	}

	// Like a SCSI I/O, the lookup kept the ID from reuse and a removal
	// waiting.
	sc->config_busy--;
	target->outstanding--;
	if (target->outstanding == 0 && target->remove != NULL) {
		struct mps_request* remove = target->remove;
		target->remove = NULL;
		mps_send_remove_device(sc, remove);
	}
	mps_put_request(sc, req);
	if (current)
		mps_finish_lookup(sc, target, identity);
}


/*!	A device was added: record it hidden from the SCSI bus manager until
	its identity is known. Called with the lock held.
*/
static void
mps_probe_target(struct mps_softc* sc, uint16 handle)
{
	if (handle == 0 || mps_find_target(sc, handle) != NULL)
		return;
	struct mps_target* target = mps_add_target(sc, handle,
		MPS_TARGET_PROBING);
	if (target == NULL)
		return;
	sc->probing++;
	mps_start_lookup(sc, target);
}


/*!	A device stopped responding: new I/O to it fails from now on, and the
	firmware releases the handle once its I/O is done. Called with the lock
	held.
*/
static void
mps_remove_target(struct mps_softc* sc, uint16 handle)
{
	struct mps_target* target = mps_find_target(sc, handle);
	if (target == NULL || (target->flags & MPS_TARGET_REMOVING) != 0)
		return;

	TRACE("target %d: handle %#x is gone\n", (int)(target - sc->targets),
		handle);
	target->flags |= MPS_TARGET_REMOVING;
	// Its I/O in flight is terminated, and its disk cache may hold writes
	// not flushed yet: see mps_find_gone().
	if (target->outstanding != 0 || target->written != target->synced)
		target->flags |= MPS_TARGET_LOST_IO;
	mps_start_removal(sc, target);
}


/*!	Sends the SAS IO unit control request that releases a device handle,
	reusing the task management request, as mpssas_remove_device() does.
	Called with the lock held, once the target has no I/O left.
*/
static void
mps_send_remove_device(struct mps_softc* sc, struct mps_request* req)
{
	req->flags |= MPS_REQ_RELEASE;

	MPI2_SAS_IOUNIT_CONTROL_REQUEST* control
		= (MPI2_SAS_IOUNIT_CONTROL_REQUEST*)req->frame;
	memset(control, 0, sc->reqframesz);
	control->Function = MPI2_FUNCTION_SAS_IO_UNIT_CONTROL;
	control->Operation = MPI2_SAS_OP_REMOVE_DEVICE;
	control->DevHandle = req->handle;
	mps_post(sc, req, MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE, 0);
}


/*!	Continues a removal when its request completes. Called with the lock
	held.
*/
static void
mps_removal_step(struct mps_softc* sc, struct mps_request* req)
{
	struct mps_target* target = &sc->targets[req->target];
	MPI2_DEFAULT_REPLY* reply = (MPI2_DEFAULT_REPLY*)req->reply;
	uint16 iocStatus = reply != NULL
		? reply->IOCStatus & MPI2_IOCSTATUS_MASK : MPI2_IOCSTATUS_SUCCESS;

	if ((req->flags & MPS_REQ_RELEASE) == 0) {
		if (iocStatus != MPI2_IOCSTATUS_SUCCESS) {
			ERROR("target reset of handle %#x: status %#x\n", req->handle,
				iocStatus);
		}
		// The request is reused: hand its reply frame back now.
		if (req->reply != NULL)
			mps_free_reply(sc, req->reply_phys);
		req->reply = NULL;

		// The reset terminates the target's I/O; the handle is released
		// once all of it has come back.
		if (target->outstanding == 0)
			mps_send_remove_device(sc, req);
		else
			target->remove = req;
		return;
	}

	// The remove device request is done. On failure, keep the handle as
	// well, as FreeBSD does: the firmware may still use it.
	// A lookup the removal ended is over either way.
	if ((target->flags & MPS_TARGET_PROBING) != 0)
		sc->probing--;
	if ((target->flags & MPS_TARGET_LOOKUP_WAIT) != 0)
		sc->lookup_wait--;
	bool visible = (target->flags & (MPS_TARGET_PROBING | MPS_TARGET_HELD))
		== 0;
	target->flags &= ~(MPS_TARGET_PROBING | MPS_TARGET_LOOKUP_WAIT);

	if (iocStatus != MPI2_IOCSTATUS_SUCCESS) {
		ERROR("removing handle %#x failed: status %#x\n", req->handle,
			iocStatus);
		// The ID stays taken: a device waiting for it gets its own, and
		// none waits for it from now on.
		struct mps_target* held = visible
			? mps_find_held(sc, target->identity) : NULL;
		if (held != NULL) {
			held->flags &= ~MPS_TARGET_HELD;
			mps_want_rescan(sc);
		}
		target->identity = 0;
		mps_put_request(sc, req);
		return;
	}

	if (!visible) {
		// The SCSI bus manager never saw it: the ID is free again.
		target->handle = 0;
		target->flags = 0;
		target->identity = 0;
	} else {
		target->handle = 0;
		target->flags = MPS_TARGET_RETIRED
			| (target->flags & MPS_TARGET_LOST_IO);
		// The same device may be back already, waiting for this ID: it
		// gets it if no data was lost meanwhile, else one of its own.
		struct mps_target* held = mps_find_held(sc, target->identity);
		if (held != NULL && (target->flags & MPS_TARGET_LOST_IO) == 0)
			mps_move_target(sc, held, target);
		else if (held != NULL) {
			held->flags &= ~MPS_TARGET_HELD;
			mps_want_rescan(sc);
		}
	}
	mps_put_request(sc, req);
}


static void
mps_topology_event(struct mps_softc* sc,
	const MPI2_EVENT_DATA_SAS_TOPOLOGY_CHANGE_LIST* data, size_t length)
{
	size_t header = offsetof(MPI2_EVENT_DATA_SAS_TOPOLOGY_CHANGE_LIST, PHY);
	if (length < header)
		return;
	uint32 count = min_c(data->NumEntries,
		(length - header) / sizeof(MPI2_EVENT_SAS_TOPO_PHY_ENTRY));

	for (uint32 i = 0; i < count; i++) {
		const MPI2_EVENT_SAS_TOPO_PHY_ENTRY& phy = data->PHY[i];
		switch (phy.PhyStatus & MPI2_EVENT_SAS_TOPO_RC_MASK) {
			case MPI2_EVENT_SAS_TOPO_RC_TARG_ADDED:
				mps_probe_target(sc, phy.AttachedDevHandle);
				break;
			case MPI2_EVENT_SAS_TOPO_RC_TARG_NOT_RESPONDING:
				mps_remove_target(sc, phy.AttachedDevHandle);
				break;
		}
	}
}


/*!	Exposes RAID volumes and hides their physical disks, as mpssas_fw_work()
	does. Volumes of a foreign configuration are left alone.
*/
static void
mps_ir_config_event(struct mps_softc* sc,
	const MPI2_EVENT_DATA_IR_CONFIG_CHANGE_LIST* data, size_t length)
{
	size_t header = offsetof(MPI2_EVENT_DATA_IR_CONFIG_CHANGE_LIST,
		ConfigElement);
	if (length < header)
		return;
	bool foreign = (data->Flags & MPI2_EVENT_IR_CHANGE_FLAGS_FOREIGN_CONFIG)
		!= 0;
	uint32 count = min_c(data->NumElements,
		(length - header) / sizeof(MPI2_EVENT_IR_CONFIG_ELEMENT));

	for (uint32 i = 0; i < count; i++) {
		const MPI2_EVENT_IR_CONFIG_ELEMENT& element = data->ConfigElement[i];
		struct mps_target* target;
		switch (element.ReasonCode) {
			case MPI2_EVENT_IR_CHANGE_RC_VOLUME_CREATED:
			case MPI2_EVENT_IR_CHANGE_RC_ADDED:
				if (!foreign && mps_find_target(sc, element.VolDevHandle)
						== NULL
					&& mps_add_target(sc, element.VolDevHandle,
						MPS_TARGET_VOLUME) != NULL)
					mps_want_rescan(sc);
				break;

			case MPI2_EVENT_IR_CHANGE_RC_VOLUME_DELETED:
			case MPI2_EVENT_IR_CHANGE_RC_REMOVED:
				// A volume handle needs no task management to go.
				target = mps_find_target(sc, element.VolDevHandle);
				if (!foreign && target != NULL
					&& (target->flags & MPS_TARGET_VOLUME) != 0) {
					target->handle = 0;
					target->flags = MPS_TARGET_RETIRED;
				}
				break;

			case MPI2_EVENT_IR_CHANGE_RC_PD_CREATED:
			case MPI2_EVENT_IR_CHANGE_RC_HIDE:
				// The disk may not be known yet: record it hidden, so that
				// its topology event does not expose it.
				target = mps_add_target(sc, element.PhysDiskDevHandle, 0);
				if (target != NULL)
					target->flags |= MPS_TARGET_HIDDEN;
				break;

			case MPI2_EVENT_IR_CHANGE_RC_PD_DELETED:
			case MPI2_EVENT_IR_CHANGE_RC_UNHIDE:
				target = mps_find_target(sc, element.PhysDiskDevHandle);
				if (target != NULL
					&& (target->flags & MPS_TARGET_HIDDEN) != 0) {
					target->flags &= ~MPS_TARGET_HIDDEN;
					mps_want_rescan(sc);
				}
				break;
		}
	}
}


/*!	Handles an event notification. Called with the lock held; the caller
	returns the reply frame.
*/
static void
mps_event(struct mps_softc* sc, const MPI2_EVENT_NOTIFICATION_REPLY* event)
{
	size_t length = event->EventDataLength * 4;
	size_t space = sc->replyframesz
		- offsetof(MPI2_EVENT_NOTIFICATION_REPLY, EventData);
	if (length > space)
		length = space;

	switch (event->Event) {
		case MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST:
			mps_topology_event(sc,
				(const MPI2_EVENT_DATA_SAS_TOPOLOGY_CHANGE_LIST*)
					event->EventData, length);
			break;

		case MPI2_EVENT_SAS_DISCOVERY:
		{
			const MPI2_EVENT_DATA_SAS_DISCOVERY* data
				= (const MPI2_EVENT_DATA_SAS_DISCOVERY*)event->EventData;
			if (length < sizeof(*data))
				break;
			if (data->ReasonCode == MPI2_EVENT_SAS_DISC_RC_STARTED)
				sc->discovering = true;
			else if (data->ReasonCode == MPI2_EVENT_SAS_DISC_RC_COMPLETED)
				sc->discovering = false;
			break;
		}

		case MPI2_EVENT_IR_CONFIGURATION_CHANGE_LIST:
			mps_ir_config_event(sc,
				(const MPI2_EVENT_DATA_IR_CONFIG_CHANGE_LIST*)
					event->EventData, length);
			break;

		default:
			TRACE("event %#x\n", event->Event);
			break;
	}
}


//	#pragma mark - completion


/*!	Takes the completed requests off the reply post queue, as
	mps_intr_locked() does. Called with the lock held. Returns whether
	there were any.
*/
static bool
mps_collect(struct mps_softc* sc)
{
	uint32 start = sc->replypostindex;

	for (;;) {
		volatile uint64* slot = &sc->post_queue[sc->replypostindex];
		MPI2_REPLY_DESCRIPTORS_UNION desc;
		memcpy(&desc, (const void*)slot, sizeof(desc));

		uint8 type = desc.Default.ReplyFlags
			& MPI2_RPY_DESCRIPT_FLAGS_TYPE_MASK;
		if (type == MPI2_RPY_DESCRIPT_FLAGS_UNUSED
			|| desc.Words.High == 0xffffffff)
			break;

		// Mark it unused for the next round of the queue.
		*slot = ~(uint64)0;
		if (++sc->replypostindex >= sc->pqdepth)
			sc->replypostindex = 0;

		uint16 smid = 0;
		uint8* reply = NULL;
		uint32 replyPhys = 0;
		if (type == MPI2_RPY_DESCRIPT_FLAGS_SCSI_IO_SUCCESS)
			smid = desc.SCSIIOSuccess.SMID;
		else if (type == MPI2_RPY_DESCRIPT_FLAGS_ADDRESS_REPLY) {
			replyPhys = desc.AddressReply.ReplyFrameAddress;
			uint32 offset = replyPhys - sc->reply_phys;
			if (replyPhys < sc->reply_phys
				|| offset >= sc->replyframesz * sc->fqdepth
				|| offset % sc->replyframesz != 0) {
				ERROR("reply frame %#" B_PRIx32 " out of range\n", replyPhys);
				continue;
			}
			reply = sc->reply_frames + offset;
			smid = desc.AddressReply.SMID;
			if (smid == 0) {
				mps_event(sc, (const MPI2_EVENT_NOTIFICATION_REPLY*)reply);
				mps_free_reply(sc, replyPhys);
				continue;
			}
		} else {
			ERROR("unhandled reply descriptor type %#x\n", type);
			continue;
		}

		if (smid == 0 || smid >= sc->num_reqs
			|| (sc->requests[smid].flags & MPS_REQ_BUSY) == 0) {
			ERROR("completed invalid request %u\n", smid);
			if (reply != NULL)
				mps_free_reply(sc, replyPhys);
			continue;
		}

		struct mps_request* req = &sc->requests[smid];
		req->flags &= ~MPS_REQ_BUSY;
		req->reply = reply;
		req->reply_phys = replyPhys;
		mps_complete(sc, req);
	}

	if (start != sc->replypostindex)
		mps_write(sc, MPI2_REPLY_POST_HOST_INDEX_OFFSET, sc->replypostindex);
	return start != sc->replypostindex;
}


/*!	Dispatches a completed request. Called with the lock held. */
static void
mps_complete(struct mps_softc* sc, struct mps_request* req)
{
	switch (req->type) {
		case MPS_REQ_SCSI:
		{
			struct mps_target* target = &sc->targets[req->target];
			target->outstanding--;
			if ((req->ccb->flags & SCSI_DIR_MASK) == SCSI_DIR_OUT)
				target->written++;
			if (target->outstanding == 0 && target->remove != NULL) {
				struct mps_request* remove = target->remove;
				target->remove = NULL;
				mps_send_remove_device(sc, remove);
			}

			req->next = NULL;
			if (sc->done_tail != NULL)
				sc->done_tail->next = req;
			else
				sc->done_head = req;
			sc->done_tail = req;
			break;
		}

		case MPS_REQ_REMOVE:
			mps_removal_step(sc, req);
			break;

		case MPS_REQ_CONFIG:
			mps_lookup_step(sc, req);
			break;

		default:
			// Its poller watches MPS_REQ_DONE. If the poller gave up on it,
			// only the reply frame goes back; the request stays out of use,
			// and the detach keeps the queues.
			if ((req->flags & MPS_REQ_LOST) != 0) {
				if (req->reply != NULL)
					mps_free_reply(sc, req->reply_phys);
				req->reply = NULL;
			} else
				req->flags |= MPS_REQ_DONE;
			break;
	}
}


/*!	Fills in a CCB from a completed SCSI I/O, as mpssas_scsiio_complete()
	does. A request without a reply frame succeeded.
*/
static void
mps_scsi_status(struct mps_softc* sc, struct mps_request* req, scsi_ccb* ccb,
	bool removing)
{
	ccb->device_status = SCSI_STATUS_GOOD;
	ccb->data_resid = 0;
	ccb->sense_resid = 0;

	MPI2_SCSI_IO_REPLY* reply = (MPI2_SCSI_IO_REPLY*)req->reply;
	if (reply == NULL) {
		ccb->subsys_status = SCSI_REQ_CMP;
		return;
	}

	uint16 iocStatus = reply->IOCStatus & MPI2_IOCSTATUS_MASK;
	switch (iocStatus) {
		case MPI2_IOCSTATUS_SCSI_DATA_UNDERRUN:
		case MPI2_IOCSTATUS_SUCCESS:
		case MPI2_IOCSTATUS_SCSI_RECOVERED_ERROR:
			if (iocStatus == MPI2_IOCSTATUS_SCSI_DATA_UNDERRUN) {
				uint32 count = reply->TransferCount;
				ccb->data_resid = count < ccb->data_length
					? ccb->data_length - count : 0;
			}

			// Failed at the transport level: there is no SCSI status to
			// go by, so never SCSI_REQ_CMP_ERR with GOOD here.
			if ((reply->SCSIState & (MPI2_SCSI_STATE_NO_SCSI_STATUS
					| MPI2_SCSI_STATE_TERMINATED)) != 0) {
				ccb->subsys_status = SCSI_HBA_ERR;
				break;
			}
			if ((reply->SCSIState & MPI2_SCSI_STATE_AUTOSENSE_FAILED) != 0) {
				ccb->subsys_status = SCSI_AUTOSENSE_FAIL;
				break;
			}
			// Likely with several initiators: have the command retried.
			if (reply->SCSIStatus == MPI2_SCSI_STATUS_COMMAND_TERMINATED
				|| reply->SCSIStatus == MPI2_SCSI_STATUS_TASK_ABORTED) {
				ccb->subsys_status = SCSI_REQ_ABORTED;
				break;
			}

			ccb->device_status = reply->SCSIStatus;
			if (reply->SCSIStatus == MPI2_SCSI_STATUS_GOOD) {
				ccb->subsys_status = SCSI_REQ_CMP;
				break;
			}
			// Have it retried later. The bus manager's own handling of QUEUE
			// FULL can unblock a device that it never blocked, which panics.
			if (reply->SCSIStatus == MPI2_SCSI_STATUS_TASK_SET_FULL) {
				ccb->subsys_status = SCSI_BUSY;
				break;
			}
			ccb->subsys_status = SCSI_REQ_CMP_ERR;
			if ((reply->SCSIState & MPI2_SCSI_STATE_AUTOSENSE_VALID) != 0) {
				uint32 length = min_c(reply->SenseCount, MPS_SENSE_LEN);
				memset(ccb->sense, 0, SCSI_MAX_SENSE_SIZE);
				memcpy(ccb->sense, req->sense, length);
				ccb->sense_resid = SCSI_MAX_SENSE_SIZE - length;
				if (length > 0)
					ccb->subsys_status |= SCSI_AUTOSNS_VALID;
			}
			break;

		case MPI2_IOCSTATUS_SCSI_INVALID_DEVHANDLE:
		case MPI2_IOCSTATUS_SCSI_DEVICE_NOT_THERE:
			ccb->subsys_status = SCSI_DEV_NOT_THERE;
			break;

		case MPI2_IOCSTATUS_INVALID_SGL:
			ERROR("invalid scatter/gather list for command %#x\n",
				ccb->cdb[0]);
			ccb->subsys_status = SCSI_REQ_INVALID;
			break;

		case MPI2_IOCSTATUS_SCSI_TASK_TERMINATED:
			ccb->subsys_status = SCSI_REQ_ABORTED;
			break;

		case MPI2_IOCSTATUS_SCSI_DATA_OVERRUN:
			ccb->subsys_status = SCSI_DATA_RUN_ERR;
			break;

		case MPI2_IOCSTATUS_SCSI_IOC_TERMINATED:
		case MPI2_IOCSTATUS_SCSI_EXT_TERMINATED:
			// Transient transport errors, or a device that is going away.
			ccb->subsys_status = removing ? SCSI_DEV_NOT_THERE : SCSI_HBA_ERR;
			break;

		default:
			ERROR("command %#x failed: IOC status %#x, log info %#" B_PRIx32
				"\n", ccb->cdb[0], iocStatus, reply->IOCLogInfo);
			ccb->data_resid = ccb->data_length;
			ccb->subsys_status = SCSI_HBA_ERR;
			break;
	}
}


static void
mps_put_rescan(struct mps_rescan* rescan)
{
	if (atomic_add(&rescan->refs, -1) != 1)
		return;
	if (rescan->device != NULL)
		gDeviceManager->put_node(rescan->device);
	free(rescan);
}


/*!	Scans the bus again, as virtio_scsi does, until no scan is wanted. It
	runs on its own thread: the scan's commands complete through mps_dpc(),
	which must not wait for them, nor for the device manager's lock, which
	the boot-time scan holds while it waits for its commands.
*/
static status_t
mps_rescan_thread(void* data)
{
	struct mps_rescan* rescan = (struct mps_rescan*)data;
	const device_attr attrs[] = { { NULL } };

	for (;;) {
		// Our device node's child is the SIM node; its child is the bus.
		device_node* sim = NULL;
		device_node* bus = NULL;
		if (gDeviceManager->get_next_child_node(rescan->device, attrs, &sim)
				== B_OK) {
			if (gDeviceManager->get_next_child_node(sim, attrs, &bus)
					== B_OK) {
				gDeviceManager->rescan_node(bus);
				gDeviceManager->put_node(bus);
			}
			gDeviceManager->put_node(sim);
		}

		if (atomic_test_and_set(&rescan->state, MPS_RESCAN_RUNNING,
				MPS_RESCAN_AGAIN) == MPS_RESCAN_AGAIN)
			continue;
		if (atomic_test_and_set(&rescan->state, MPS_RESCAN_IDLE,
				MPS_RESCAN_RUNNING) == MPS_RESCAN_RUNNING)
			break;
	}

	mps_put_rescan(rescan);
	return B_OK;
}


/*!	Starts a rescan, or has the running one scan once more. Called from
	mps_dpc(), which must not wait for the device manager.
*/
static void
mps_start_rescan(struct mps_softc* sc)
{
	struct mps_rescan* rescan = sc->rescan;
	if (atomic_test_and_set(&rescan->state, MPS_RESCAN_AGAIN,
			MPS_RESCAN_RUNNING) != MPS_RESCAN_IDLE)
		return;
	// The state was idle, and it is not changed then: start a thread.
	if (rescan->device == NULL)
		return;

	rescan->state = MPS_RESCAN_RUNNING;
	atomic_add(&rescan->refs, 1);
	thread_id thread = spawn_kernel_thread(mps_rescan_thread, "mps rescan",
		B_NORMAL_PRIORITY, rescan);
	if (thread < 0 || resume_thread(thread) != B_OK) {
		ERROR("can't start a bus rescan: new devices stay hidden\n");
		rescan->state = MPS_RESCAN_IDLE;
		mps_put_rescan(rescan);
	}
}


/*!	Runs in the SCSI bus manager's service thread, which may block. */
static void
mps_dpc(void* arg)
{
	struct mps_softc* sc = (struct mps_softc*)arg;
	bool rescan = false;

	for (;;) {
		cpu_status state = disable_interrupts();
		acquire_spinlock(&sc->lock);
		struct mps_request* done = sc->done_head;
		sc->done_head = sc->done_tail = NULL;
		rescan |= sc->rescan_wanted;
		sc->rescan_wanted = false;
		release_spinlock(&sc->lock);
		restore_interrupts(state);

		if (done == NULL)
			break;

		while (done != NULL) {
			struct mps_request* next = done->next;
			scsi_ccb* ccb = done->ccb;
			bool removing = (sc->targets[done->target].flags
				& (MPS_TARGET_REMOVING | MPS_TARGET_RETIRED)) != 0;
			mps_scsi_status(sc, done, ccb, removing);

			state = disable_interrupts();
			acquire_spinlock(&sc->lock);
			if (ccb->cdb[0] == SCSI_OP_SYNCHRONIZE_CACHE
				&& ccb->subsys_status == SCSI_REQ_CMP
				&& ccb->device_status == SCSI_STATUS_GOOD) {
				// The writes done before it was sent are on the medium.
				struct mps_target* target = &sc->targets[done->target];
				if ((int32)(done->sync_mark - target->synced) > 0)
					target->synced = done->sync_mark;
			}
			mps_put_request(sc, done);
			release_spinlock(&sc->lock);
			restore_interrupts(state);

			gSCSI->finished(ccb, 1);
			done = next;
		}
	}

	if (rescan)
		mps_start_rescan(sc);
}


/*!	Gives up on an adapter whose firmware has stopped: takes it off the bus,
	so that it can't write to memory any more, and fails the requests it
	holds. Called with sc->failed set and sc->running cleared, so none are
	added.
*/
static void
mps_fail_adapter(struct mps_softc* sc)
{
	mps_mask_interrupts(sc);
	uint16 command = sc->pci->read_pci_config(sc->device, PCI_command, 2);
	sc->pci->write_pci_config(sc->device, PCI_command, 2,
		command & ~PCI_command_master);

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	// What it did complete keeps its real status.
	mps_collect(sc);

	struct mps_request* lost = NULL;
	for (uint32 i = 1; i < sc->num_reqs; i++) {
		struct mps_request* req = &sc->requests[i];
		if (req->type != MPS_REQ_SCSI || (req->flags & MPS_REQ_BUSY) == 0)
			continue;
		req->flags = MPS_REQ_LOST;
		req->next = lost;
		lost = req;
	}
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	mps_dpc(sc);
	while (lost != NULL) {
		scsi_ccb* ccb = lost->ccb;
		lost = lost->next;
		ccb->device_status = SCSI_STATUS_GOOD;
		ccb->data_resid = ccb->data_length;
		ccb->sense_resid = 0;
		ccb->subsys_status = SCSI_HBA_ERR;
		gSCSI->finished(ccb, 1);
	}
}


/*!	Kernel daemon hook: checks the adapter's state, as FreeBSD's
	mps_periodic() does. FreeBSD resets a faulted adapter and goes on; that
	is not ported.
*/
static void
mps_check_adapter(void* arg, int iteration)
{
	struct mps_softc* sc = (struct mps_softc*)arg;

	// All ones: the adapter does not answer any more.
	uint32 doorbell = mps_read(sc, MPI2_DOORBELL_OFFSET);
	if (doorbell != 0xffffffff
		&& (doorbell & MPI2_IOC_STATE_MASK) != MPI2_IOC_STATE_FAULT)
		return;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	bool fail = sc->running;
	if (fail) {
		sc->failed = true;
		sc->running = false;
		sc->rescan_ok = false;
		sc->rescan_wanted = false;
	}
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	if (fail) {
		dprintf("mps%d: adapter fault, doorbell %#" B_PRIx32 "; its drives "
			"are gone until a restart\n", sc->unit, doorbell);
		mps_fail_adapter(sc);
	}
}


static int32
mps_interrupt(void* data)
{
	struct mps_softc* sc = (struct mps_softc*)data;

	// A shared INTx line: only claim it when the adapter posted a reply.
	// The read also flushes the posted queue writes ahead of the interrupt.
	if (!sc->use_msi
		&& (mps_read(sc, MPI2_HOST_INTERRUPT_STATUS_OFFSET)
			& MPI2_HIS_REPLY_DESCRIPTOR_INTERRUPT) == 0)
		return B_UNHANDLED_INTERRUPT;

	// The running check and the DPC call stay under the lock, so that once
	// mps_sim_uninit_bus() has cleared running, no DPC is scheduled.
	acquire_spinlock(&sc->lock);
	mps_collect(sc);
	bool haveWork = sc->done_head != NULL;
	if (haveWork && sc->running)
		gSCSI->schedule_dpc(sc->bus, sc->dpc, mps_dpc, sc);
	release_spinlock(&sc->lock);

	return haveWork ? B_INVOKE_SCHEDULER : B_HANDLED_INTERRUPT;
}


/*!	Posts an internal request and polls for its completion, with the
	adapter's reply interrupt masked (at attach and detach only). Events
	that come in meanwhile are handled. On a timeout the request stays with
	the adapter and is never reused.
*/
static status_t
mps_poll_request(struct mps_softc* sc, struct mps_request* req,
	uint8 requestFlags, bigtime_t timeout)
{
	mps_post_locked(sc, req, requestFlags, 0);

	// The flags change under the lock: on a shared INTx line, the interrupt
	// handler may collect the reply on another CPU at any time.
	bigtime_t deadline = system_time() + timeout * 1000;
	for (;;) {
		bool expired = system_time() > deadline;

		cpu_status state = disable_interrupts();
		acquire_spinlock(&sc->lock);
		mps_collect(sc);
		bool done = (req->flags & MPS_REQ_DONE) != 0;
		if (done)
			req->flags &= ~MPS_REQ_DONE;
		else if (expired)
			req->flags |= MPS_REQ_LOST;
		release_spinlock(&sc->lock);
		restore_interrupts(state);

		if (done)
			return B_OK;
		if (expired)
			break;
		snooze(1000);
	}

	ERROR("internal request %#x timed out\n",
		((MPI2_REQUEST_HEADER*)req->frame)->Function);
	return B_TIMED_OUT;
}


/*!	Runs an internal request without data and checks its IOC status. */
static status_t
mps_internal_request(struct mps_softc* sc, struct mps_request* req,
	bigtime_t timeout)
{
	status_t status = mps_poll_request(sc, req,
		MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE, timeout);
	if (status != B_OK)
		return status;

	MPI2_DEFAULT_REPLY* reply = (MPI2_DEFAULT_REPLY*)req->reply;
	if (reply == NULL
		|| (reply->IOCStatus & MPI2_IOCSTATUS_MASK) != MPI2_IOCSTATUS_SUCCESS) {
		ERROR("request %#x failed: IOC status %#x\n", reply != NULL
			? reply->Function : 0, reply != NULL ? reply->IOCStatus : 0);
		status = B_IO_ERROR;
	}
	mps_release_request(sc, req);
	return status;
}


/*!	Asks for the events the driver handles, as mpssas_register_events()
	does.
*/
static status_t
mps_register_events(struct mps_softc* sc)
{
	static const uint16 kEvents[] = {
		MPI2_EVENT_SAS_DEVICE_STATUS_CHANGE,
		MPI2_EVENT_SAS_DISCOVERY,
		MPI2_EVENT_SAS_BROADCAST_PRIMITIVE,
		MPI2_EVENT_SAS_INIT_DEVICE_STATUS_CHANGE,
		MPI2_EVENT_SAS_INIT_TABLE_OVERFLOW,
		MPI2_EVENT_SAS_TOPOLOGY_CHANGE_LIST,
		MPI2_EVENT_SAS_ENCL_DEVICE_STATUS_CHANGE,
		MPI2_EVENT_IR_CONFIGURATION_CHANGE_LIST,
		MPI2_EVENT_IR_VOLUME,
		MPI2_EVENT_IR_PHYSICAL_DISK,
		MPI2_EVENT_IR_OPERATION_STATUS,
		MPI2_EVENT_LOG_ENTRY_ADDED,
	};

	struct mps_request* req = mps_get_request(sc, false);
	if (req == NULL)
		return B_BUSY;

	MPI2_EVENT_NOTIFICATION_REQUEST* request
		= (MPI2_EVENT_NOTIFICATION_REQUEST*)req->frame;
	request->Function = MPI2_FUNCTION_EVENT_NOTIFICATION;
	// A set bit masks the event.
	for (int i = 0; i < MPI2_EVENT_NOTIFY_EVENTMASK_WORDS; i++)
		request->EventMasks[i] = 0xffffffff;
	for (size_t i = 0; i < sizeof(kEvents) / sizeof(kEvents[0]); i++)
		request->EventMasks[kEvents[i] / 32]
			&= ~((uint32)1 << (kEvents[i] % 32));

	return mps_internal_request(sc, req, MPS_INTERNAL_TIMEOUT);
}


/*!	Enables the ports and waits for the discovery they start, as
	mpssas_startup() does before CAM scans the bus. The firmware reports
	the devices through events meanwhile.
*/
static status_t
mps_port_enable(struct mps_softc* sc)
{
	struct mps_request* req = mps_get_request(sc, false);
	if (req == NULL)
		return B_BUSY;

	MPI2_PORT_ENABLE_REQUEST* request = (MPI2_PORT_ENABLE_REQUEST*)req->frame;
	request->Function = MPI2_FUNCTION_PORT_ENABLE;
	status_t status = mps_internal_request(sc, req, MPS_PORT_ENABLE_TIMEOUT);
	if (status != B_OK)
		return status;

	bigtime_t deadline = system_time() + MPS_DISCOVERY_TIMEOUT * 1000LL;
	for (;;) {
		cpu_status state = disable_interrupts();
		acquire_spinlock(&sc->lock);
		mps_collect(sc);
		// The bus scan comes next: wait for the new devices' lookups too.
		bool discovering = sc->discovering || sc->probing != 0;
		release_spinlock(&sc->lock);
		restore_interrupts(state);

		if (!discovering)
			break;
		if (system_time() > deadline) {
			// Late lookups have the bus scanned again when they finish.
			ERROR("discovery did not finish, going on\n");
			break;
		}
		snooze(10000);
	}
	return B_OK;
}


/*!	Tells IR firmware that the system shuts down, so that its volumes are
	marked clean, as mpssas_ir_shutdown() does.
	Drivers are not told about a system shutdown, so this only runs when the
	bus goes away.
*/
static void
mps_ir_shutdown(struct mps_softc* sc)
{
	bool haveVolume = false;
	for (int i = 0; i < MPS_MAX_TARGETS; i++) {
		if (sc->targets[i].handle != 0
			&& (sc->targets[i].flags & MPS_TARGET_VOLUME) != 0)
			haveVolume = true;
	}
	if (!sc->ir_firmware || !haveVolume)
		return;

	struct mps_request* req = mps_get_request(sc, false);
	if (req == NULL)
		return;

	MPI2_RAID_ACTION_REQUEST* action = (MPI2_RAID_ACTION_REQUEST*)req->frame;
	action->Function = MPI2_FUNCTION_RAID_ACTION;
	action->Action = MPI2_RAID_ACTION_SYSTEM_SHUTDOWN_INITIATED;
	// FreeBSD does not check the reply either.
	if (mps_poll_request(sc, req, MPI2_REQ_DESCRIPT_FLAGS_DEFAULT_TYPE,
			5000) == B_OK)
		mps_release_request(sc, req);
}


//	#pragma mark - attach and detach


static status_t
mps_get_bar(const pci_info& info, int index, phys_addr_t* _address,
	uint64* _size)
{
	uint8 flags = info.u.h0.base_register_flags[index];
	if ((flags & PCI_address_space) != 0)
		return B_BAD_VALUE;

	phys_addr_t address = info.u.h0.base_registers[index];
	uint64 size = info.u.h0.base_register_sizes[index];
	if ((flags & PCI_address_type) == PCI_address_type_64) {
		if (index == 5)
			return B_BAD_VALUE;
		address |= (phys_addr_t)info.u.h0.base_registers[index + 1] << 32;
		size |= (uint64)info.u.h0.base_register_sizes[index + 1] << 32;
	}
	if (address == 0 || size < MPI2_REQUEST_DESCRIPTOR_POST_HIGH_OFFSET + 4)
		return B_BAD_VALUE;

	*_address = address;
	*_size = size;
	return B_OK;
}


static status_t
mps_setup_interrupt(struct mps_softc* sc, const pci_info& info)
{
	sc->irq = info.u.h0.interrupt_line;
	if (sc->irq == 0xff)
		sc->irq = 0;
	sc->use_msi = false;

	if (sc->pci->get_msi_count(sc->device) >= 1) {
		uint32 vector;
		if (sc->pci->configure_msi(sc->device, 1, &vector) == B_OK) {
			if (sc->pci->enable_msi(sc->device) == B_OK) {
				sc->irq = vector;
				sc->use_msi = true;
			} else
				sc->pci->unconfigure_msi(sc->device);
		}
	}

	if (sc->irq == 0) {
		ERROR("no interrupt assigned\n");
		return B_ERROR;
	}

	status_t status = install_io_interrupt_handler(sc->irq, mps_interrupt,
		sc, 0);
	if (status != B_OK)
		return status;
	sc->handler_installed = true;
	dprintf("mps%d: %s interrupt %" B_PRIu32 "\n", sc->unit,
		sc->use_msi ? "MSI" : "INTx", sc->irq);
	return B_OK;
}


static void
mps_free(struct mps_softc* sc)
{
	if (sc->handler_installed) {
		mps_mask_interrupts(sc);
		remove_io_interrupt_handler(sc->irq, mps_interrupt, sc);
	}
	if (sc->use_msi) {
		sc->pci->disable_msi(sc->device);
		sc->pci->unconfigure_msi(sc->device);
	}
	if (sc->dpc != NULL)
		gSCSI->free_dpc(sc->dpc);

	// Stop the adapter before freeing its queues: put it back in the READY
	// state, as mps_free() does. If that fails, or a request was lost, it
	// may still write to them: keep their memory. An adapter given up on may
	// not answer: waiting for it could take minutes.
	bool stopped = !sc->failed;
	if (stopped && sc->regs != NULL && sc->dma_area >= 0)
		stopped = mps_transition_ready(sc) == B_OK;
	if (stopped && sc->requests != NULL) {
		for (uint32 i = 1; i < sc->num_reqs; i++) {
			if ((sc->requests[i].flags & MPS_REQ_LOST) != 0)
				stopped = false;
		}
	}
	if (!stopped)
		ERROR("leaking the queues: the adapter may still use them\n");
	else if (sc->dma_area >= 0)
		delete_area(sc->dma_area);

	delete[] sc->requests;
	if (sc->regs_area >= 0)
		delete_area(sc->regs_area);
	// A rescan thread still running keeps the record.
	mps_put_rescan(sc->rescan);
	delete sc;
}


static status_t
mps_attach(device_node* node, struct mps_softc** _sc)
{
	struct mps_softc* sc = new(std::nothrow) mps_softc;
	if (sc == NULL)
		return B_NO_MEMORY;
	memset(sc, 0, sizeof(*sc));
	B_INITIALIZE_SPINLOCK(&sc->lock);
	sc->node = node;
	sc->regs_area = sc->dma_area = -1;

	uint32 id;
	if (gDeviceManager->get_attr_uint32(node, MPS_ID_ITEM, &id, false)
			== B_OK)
		sc->unit = id;

	// The PCI device is our parent's parent.
	device_node* parent = gDeviceManager->get_parent_node(node);
	device_node* pciParent = gDeviceManager->get_parent_node(parent);
	gDeviceManager->put_node(parent);
	gDeviceManager->get_driver(pciParent, (driver_module_info**)&sc->pci,
		(void**)&sc->device);
	gDeviceManager->put_node(pciParent);

	pci_info info;
	sc->pci->get_pci_info(sc->device, &info);
	int index = mps_lookup(info.vendor_id, info.device_id);
	if (index < 0) {
		delete sc;
		return B_DEVICE_NOT_FOUND;
	}
	sc->desc = kMpsDevices[index].desc;

	sc->rescan = (struct mps_rescan*)calloc(1, sizeof(struct mps_rescan));
	if (sc->rescan == NULL) {
		delete sc;
		return B_NO_MEMORY;
	}
	sc->rescan->refs = 1;
	// Released with the record: the rescan thread may outlive us.
	sc->rescan->device = gDeviceManager->get_parent_node(node);

	uint16 command = sc->pci->read_pci_config(sc->device, PCI_command, 2);
	command &= ~PCI_command_int_disable;
	command |= PCI_command_master | PCI_command_memory;
	sc->pci->write_pci_config(sc->device, PCI_command, 2, command);

	// The system interface registers are in BAR 1, as FreeBSD maps them.
	phys_addr_t address;
	uint64 size;
	status_t status = mps_get_bar(info, 1, &address, &size);
	if (status != B_OK)
		ERROR("can't find the register window\n");
	if (status == B_OK) {
		void* virtualAddress;
		sc->regs_area = map_physical_memory("mps registers", address, size,
			B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
			&virtualAddress);
		if (sc->regs_area < 0)
			status = sc->regs_area;
		else
			sc->regs = (volatile uint8*)virtualAddress;
	}

	if (status == B_OK) {
		mps_mask_interrupts(sc);
		status = mps_transition_ready(sc);
	}
	if (status == B_OK)
		status = mps_get_iocfacts(sc);
	if (status == B_OK && (sc->facts.IOCCapabilities
			& MPI2_IOCFACTS_CAPABILITY_EVENT_REPLAY) == 0) {
		// Without event replay, only a hard reset starts a full
		// discovery, as FreeBSD notes.
		if (mps_diag_reset(sc) != B_OK)
			ERROR("hard reset failed: discovery may be incomplete\n");
		status = mps_transition_ready(sc);
	}
	if (status == B_OK) {
		sc->ir_firmware = (sc->facts.IOCCapabilities
			& MPI2_IOCFACTS_CAPABILITY_INTEGRATED_RAID) != 0;
		dprintf("mps%d: %s, firmware %u.%u.%u.%u%s\n", sc->unit, sc->desc,
			sc->facts.FWVersion.Struct.Major,
			sc->facts.FWVersion.Struct.Minor,
			sc->facts.FWVersion.Struct.Unit, sc->facts.FWVersion.Struct.Dev,
			sc->ir_firmware ? " (IR)" : "");
		status = mps_size_queues(sc);
	}
	if (status == B_OK)
		status = mps_alloc_dma(sc);
	if (status == B_OK) {
		mps_init_queues(sc);
		status = mps_send_iocinit(sc);
	}
	if (status == B_OK) {
		// The adapter reset both indices during IOC Init.
		mps_write(sc, MPI2_REPLY_FREE_HOST_INDEX_OFFSET, sc->replyfreeindex);
		mps_write(sc, MPI2_REPLY_POST_HOST_INDEX_OFFSET, 0);
		status = mps_setup_interrupt(sc, info);
	}
	if (status == B_OK)
		status = mps_register_events(sc);
	if (status == B_OK)
		status = mps_port_enable(sc);

	if (status != B_OK) {
		mps_free(sc);
		return status;
	}

	*_sc = sc;
	return B_OK;
}


//	#pragma mark - SIM interface


/*!	Builds the scatter/gather list of a SCSI I/O: 64-bit simple elements,
	continued in the request's chain frames, as mps_push_sge() lays it out.
	Each full frame ends with a chain element, and the simple element
	before it is marked the last of its frame.
*/
static void
mps_build_sgl(struct mps_softc* sc, struct mps_request* req,
	const physical_entry* list, uint32 count, bool dataOut)
{
	uint8* slot = req->frame + MPS_SGL_OFFSET;
	uint32 slots = (sc->reqframesz - MPS_SGL_OFFSET) / MPS_SGE_SIZE;
	uint8* chain = req->chain;
	uint32 chainPhys = req->chain_phys;
	uint32 direction = dataOut ? MPI2_SGE_FLAGS_HOST_TO_IOC : 0;

	if (count == 0) {
		// A request without data still gets a zero-length element.
		MPI2_SGE_SIMPLE64* sge = (MPI2_SGE_SIMPLE64*)slot;
		sge->FlagsLength = (uint32)(MPI2_SGE_FLAGS_SIMPLE_ELEMENT
			| MPI2_SGE_FLAGS_LAST_ELEMENT | MPI2_SGE_FLAGS_END_OF_BUFFER
			| MPI2_SGE_FLAGS_END_OF_LIST | MPI2_SGE_FLAGS_64_BIT_ADDRESSING
			| MPI2_SGE_FLAGS_HOST_TO_IOC) << MPI2_SGE_FLAGS_SHIFT;
		return;
	}

	for (uint32 i = 0; i < count; i++) {
		uint32 left = count - i;
		if (slots == 1 && left > 1) {
			// Only room for a chain element: go on in the next chain frame.
			MPI2_SGE_CHAIN64* sgc = (MPI2_SGE_CHAIN64*)slot;
			sgc->Length = sc->reqframesz;
			sgc->NextChainOffset = 0;
			sgc->Flags = MPI2_SGE_FLAGS_CHAIN_ELEMENT
				| MPI2_SGE_FLAGS_64_BIT_ADDRESSING;
			sgc->Address.Low = chainPhys;
			sgc->Address.High = 0;
			slot = chain;
			slots = sc->reqframesz / MPS_SGE_SIZE;
			chain += sc->reqframesz;
			chainPhys += sc->reqframesz;
		}

		uint32 flags = MPI2_SGE_FLAGS_SIMPLE_ELEMENT
			| MPI2_SGE_FLAGS_64_BIT_ADDRESSING | direction;
		if (left == 1) {
			flags |= MPI2_SGE_FLAGS_LAST_ELEMENT
				| MPI2_SGE_FLAGS_END_OF_BUFFER | MPI2_SGE_FLAGS_END_OF_LIST;
		} else if (slots == 2 && left > 2)
			flags |= MPI2_SGE_FLAGS_LAST_ELEMENT;

		MPI2_SGE_SIMPLE64* sge = (MPI2_SGE_SIMPLE64*)slot;
		sge->FlagsLength = (uint32)list[i].size
			| (flags << MPI2_SGE_FLAGS_SHIFT);
		sge->Address.Low = (uint32)list[i].address;
		sge->Address.High = (uint32)((uint64)list[i].address >> 32);
		slot += MPS_SGE_SIZE;
		slots--;
	}
}


static void
mps_set_scsi_bus(scsi_sim_cookie cookie, scsi_bus bus)
{
	struct mps_softc* sc = (struct mps_softc*)cookie;
	sc->bus = bus;
	if (gSCSI->alloc_dpc(&sc->dpc) != B_OK) {
		ERROR("can't allocate a DPC, the adapter stays off\n");
		return;
	}

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	sc->running = true;
	release_spinlock(&sc->lock);
	restore_interrupts(state);
	mps_unmask_reply_interrupt(sc);

	if (register_kernel_daemon(mps_check_adapter, sc, MPS_CHECK_RATE) != B_OK)
		ERROR("can't watch the adapter's state\n");
}


static void
mps_scsi_io(scsi_sim_cookie cookie, scsi_ccb* ccb)
{
	struct mps_softc* sc = (struct mps_softc*)cookie;

	uint32 direction = ccb->flags & SCSI_DIR_MASK;
	bool hasData = (direction == SCSI_DIR_IN || direction == SCSI_DIR_OUT)
		&& ccb->data_length > 0;
	// sg_count only counts when there is data; a cache flush has none.
	if (ccb->cdb_length > sizeof(((MPI2_SCSI_IO_REQUEST*)NULL)->CDB.CDB32)
		|| (hasData
			&& (ccb->sg_count == 0 || ccb->sg_count > MPS_MAX_SG))) {
		ccb->subsys_status = SCSI_REQ_INVALID;
		gSCSI->finished(ccb, 1);
		return;
	}
	for (uint32 i = 0; hasData && i < ccb->sg_count; i++) {
		// An element's length has 24 bits.
		if (ccb->sg_list[i].size > MPI2_SGE_LENGTH_MASK) {
			ccb->subsys_status = SCSI_REQ_INVALID;
			gSCSI->finished(ccb, 1);
			return;
		}
	}

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);

	uchar subsysStatus = SCSI_REQ_CMP;
	struct mps_target* target = NULL;
	bool flush = ccb->cdb[0] == SCSI_OP_SYNCHRONIZE_CACHE;
	bool lossy = flush || direction == SCSI_DIR_OUT;
	if (!sc->running)
		subsysStatus = SCSI_NO_HBA;
	else if (ccb->target_lun != 0 || ccb->target_id >= MPS_MAX_TARGETS)
		subsysStatus = SCSI_SEL_TIMEOUT;
	else {
		target = &sc->targets[ccb->target_id];
		// No device, a hidden RAID member, or a device not known yet: a
		// selection timeout, as for an empty slot. A device that is going
		// or gone fails at once, as its terminated I/O does.
		// A write or flush failed that way is lost: see mps_find_gone().
		if ((target->flags & MPS_TARGET_RETIRED) != 0)
			subsysStatus = SCSI_DEV_NOT_THERE;
		else if (target->handle == 0 || (target->flags & (MPS_TARGET_HIDDEN
				| MPS_TARGET_PROBING | MPS_TARGET_HELD)) != 0)
			subsysStatus = SCSI_SEL_TIMEOUT;
		else if ((target->flags & MPS_TARGET_REMOVING) != 0)
			subsysStatus = SCSI_DEV_NOT_THERE;
		if (subsysStatus == SCSI_DEV_NOT_THERE && lossy)
			target->flags |= MPS_TARGET_LOST_IO;
	}

	struct mps_request* req = NULL;
	uint16 handle = 0;
	if (subsysStatus == SCSI_REQ_CMP) {
		req = mps_take_request(sc, false);
		if (req != NULL) {
			req->type = MPS_REQ_SCSI;
			req->ccb = ccb;
			req->target = ccb->target_id;
			handle = target->handle;
			target->outstanding++;
			req->sync_mark = target->written;
		}
	}

	release_spinlock(&sc->lock);
	restore_interrupts(state);

	if (subsysStatus != SCSI_REQ_CMP) {
		ccb->subsys_status = subsysStatus;
		gSCSI->finished(ccb, 1);
		return;
	}
	if (req == NULL) {
		// Cannot happen: hba_queue_size is the number of free requests
		// less those device lookups may hold, and attach fails if an
		// internal request is lost. Were it to happen, all requests would
		// be in flight, and the next one to finish lifts the bus overflow.
		gSCSI->requeue(ccb, true);
		return;
	}

	MPI2_SCSI_IO_REQUEST* io = (MPI2_SCSI_IO_REQUEST*)req->frame;
	io->DevHandle = handle;
	io->Function = MPI2_FUNCTION_SCSI_IO_REQUEST;
	io->SenseBufferLowAddress = req->sense_phys;
	io->SenseBufferLength = MPS_SENSE_LEN;
	io->SGLOffset0 = MPS_SGL_OFFSET / 4;
	io->DataLength = hasData ? ccb->data_length : 0;
	io->IoFlags = ccb->cdb_length;

	uint32 control = MPI2_SCSIIO_CONTROL_SIMPLEQ;
	if (!hasData)
		control |= MPI2_SCSIIO_CONTROL_NODATATRANSFER;
	else if (direction == SCSI_DIR_IN)
		control |= MPI2_SCSIIO_CONTROL_READ;
	else
		control |= MPI2_SCSIIO_CONTROL_WRITE;
	io->Control = control;
	// LUN 0 only: all eight LUN bytes stay 0.
	memcpy(io->CDB.CDB32, ccb->cdb, ccb->cdb_length);

	mps_build_sgl(sc, req, ccb->sg_list, hasData ? ccb->sg_count : 0,
		direction == SCSI_DIR_OUT);

	// Checked again under the lock, so that no request goes to an adapter
	// given up on meanwhile.
	state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	bool running = sc->running;
	if (running)
		mps_post(sc, req, MPI2_REQ_DESCRIPT_FLAGS_SCSI_IO, handle);
	else {
		target->outstanding--;
		mps_put_request(sc, req);
	}
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	if (!running) {
		ccb->subsys_status = SCSI_NO_HBA;
		gSCSI->finished(ccb, 1);
	}
}


static uchar
mps_abort(scsi_sim_cookie cookie, scsi_ccb* ccb)
{
	return SCSI_UA_ABORT;
}


static uchar
mps_reset_device(scsi_sim_cookie cookie, uchar targetID, uchar targetLUN)
{
	return SCSI_REQ_CMP;
}


static uchar
mps_term_io(scsi_sim_cookie cookie, scsi_ccb* ccb)
{
	return SCSI_UA_TERMIO;
}


static uchar
mps_path_inquiry(scsi_sim_cookie cookie, scsi_path_inquiry* info)
{
	struct mps_softc* sc = (struct mps_softc*)cookie;
	if (sc->bus == NULL)
		return SCSI_NO_HBA;

	memset(info, 0, sizeof(*info));
	info->version_num = 1;
	info->hba_inquiry = SCSI_PI_TAG_ABLE;
	info->initiator_id = MPS_MAX_TARGETS;
	// The requests that are not high priority, less those device lookups
	// may hold: the internal ones only run at attach and detach, so a SCSI
	// I/O always finds one free.
	info->hba_queue_size = sc->num_reqs - 1 - sc->num_hipri
		- MPS_CONFIG_REQUESTS;
	strlcpy(info->sim_vid, "RenkuOS", SCSI_SIM_ID);
	strlcpy(info->hba_vid, "LSI", SCSI_HBA_ID);
	strlcpy(info->sim_version, "1.0", SCSI_VERS);
	strlcpy(info->hba_version, "1.0", SCSI_VERS);
	strlcpy(info->controller_family, "SAS2", SCSI_FAM_ID);
	strlcpy(info->controller_type, sc->desc, SCSI_TYPE_ID);
	return SCSI_REQ_CMP;
}


/*!	The bus manager scans the bus. From its first scan on, devices that
	come later have the bus scanned again.
*/
static uchar
mps_scan_bus(scsi_sim_cookie cookie)
{
	struct mps_softc* sc = (struct mps_softc*)cookie;
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	sc->rescan_ok = sc->running;
	release_spinlock(&sc->lock);
	restore_interrupts(state);
	return SCSI_REQ_CMP;
}


static uchar
mps_reset_bus(scsi_sim_cookie cookie)
{
	return SCSI_REQ_CMP;
}


static void
mps_get_restrictions(scsi_sim_cookie cookie, uchar targetID, bool* isATAPI,
	bool* noAutoSense, uint32* maxBlocks)
{
	*isATAPI = false;
	*noAutoSense = false;
	// The bus manager takes the smaller of this and the SIM node's limit,
	// so 0 would remove the limit.
	*maxBlocks = MPS_MAX_BLOCKS;
}


static status_t
mps_ioctl(scsi_sim_cookie cookie, uint8 targetID, uint32 op, void* buffer,
	size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


static status_t
mps_sim_init_bus(device_node* node, void** _cookie)
{
	struct mps_softc* sc;
	status_t status = mps_attach(node, &sc);
	if (status != B_OK)
		return status;

	*_cookie = sc;
	return B_OK;
}


static void
mps_sim_uninit_bus(void* cookie)
{
	struct mps_softc* sc = (struct mps_softc*)cookie;

	// Waits for a running check.
	unregister_kernel_daemon(mps_check_adapter, sc);

	// No more DPCs; then poll with the reply interrupt masked.
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	sc->running = false;
	sc->rescan_ok = false;
	release_spinlock(&sc->lock);
	restore_interrupts(state);
	mps_mask_interrupts(sc);
	if (!sc->failed)
		mps_ir_shutdown(sc);

	mps_free(sc);
}


//	#pragma mark - device module


static float
mps_supports_device(device_node* parent)
{
	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "pci") != 0)
		return 0.0f;

	uint16 vendor, device;
	if (gDeviceManager->get_attr_uint16(parent, B_DEVICE_VENDOR_ID, &vendor,
			false) != B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_ID, &device,
			false) != B_OK)
		return 0.0f;

	int index = mps_lookup(vendor, device);
	if (index < 0)
		return 0.0f;

	TRACE("found %s\n", kMpsDevices[index].desc);
	return 0.8f;
}


static status_t
mps_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ SCSI_DEVICE_MAX_TARGET_COUNT, B_UINT32_TYPE,
			{ .ui32 = MPS_MAX_TARGETS + 1 }},
		{ SCSI_DEVICE_MAX_LUN_COUNT, B_UINT32_TYPE, { .ui32 = 1 }},
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = MPS_PRETTY_NAME }},

		// DMA properties: 64-bit scatter/gather elements, any alignment.
		{ B_DMA_MAX_SEGMENT_COUNT, B_UINT32_TYPE, { .ui32 = MPS_MAX_SG }},
		{ NULL }
	};

	return gDeviceManager->register_node(parent, MPS_DEVICE_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
mps_init_driver(device_node* node, void** _cookie)
{
	*_cookie = node;
	return B_OK;
}


static status_t
mps_register_child_devices(void* cookie)
{
	device_node* node = (device_node*)cookie;

	int32 id = gDeviceManager->create_id(MPS_ID_GENERATOR);
	if (id < 0)
		return id;

	device_attr attrs[] = {
		{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
			{ .string = SCSI_FOR_SIM_MODULE_NAME }},
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = MPS_PRETTY_NAME }},
		{ SCSI_DESCRIPTION_CONTROLLER_NAME, B_STRING_TYPE,
			{ .string = MPS_DEVICE_MODULE_NAME }},
		{ B_DMA_MAX_TRANSFER_BLOCKS, B_UINT32_TYPE,
			{ .ui32 = MPS_MAX_BLOCKS }},
		{ MPS_ID_ITEM, B_UINT32_TYPE, { .ui32 = (uint32)id }},
		{ NULL }
	};

	status_t status = gDeviceManager->register_node(node, MPS_SIM_MODULE_NAME,
		attrs, NULL, NULL);
	if (status < B_OK)
		gDeviceManager->free_id(MPS_ID_GENERATOR, id);
	return status;
}


static status_t
std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		case B_MODULE_UNINIT:
			return B_OK;

		default:
			return B_ERROR;
	}
}


static scsi_sim_interface sMpsSimInterface = {
	{
		{
			MPS_SIM_MODULE_NAME,
			B_KEEP_LOADED,	// for a rescan thread that outlives the bus
			std_ops
		},
		NULL,	// supported devices
		NULL,	// register node
		mps_sim_init_bus,
		mps_sim_uninit_bus,
		NULL,	// register child devices
		NULL,	// rescan
		NULL	// bus_removed
	},
	mps_set_scsi_bus,
	mps_scsi_io,
	mps_abort,
	mps_reset_device,
	mps_term_io,
	mps_path_inquiry,
	mps_scan_bus,
	mps_reset_bus,
	mps_get_restrictions,
	mps_ioctl
};


static driver_module_info sMpsDevice = {
	{
		MPS_DEVICE_MODULE_NAME,
		B_KEEP_LOADED,
		std_ops
	},
	mps_supports_device,
	mps_register_device,
	mps_init_driver,
	NULL,	// uninit_driver
	mps_register_child_devices,
	NULL,	// rescan
	NULL,	// device_removed
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{ SCSI_FOR_SIM_MODULE_NAME, (module_info**)&gSCSI },
	{}
};


module_info* modules[] = {
	(module_info*)&sMpsDevice,
	(module_info*)&sMpsSimInterface,
	NULL
};
