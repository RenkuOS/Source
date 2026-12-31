/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2001 Michael Smith
 * Copyright (c) 2004 Paul Saab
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

/*!	SCSI bus module for HP Smart Array controllers (CISS, "Command Interface
	for SCSI-3 Support").

	The controller logic comes from FreeBSD's sys/dev/ciss/ciss.c: adapter
	matching, the Simple and Performant transports, the command pool, BMIC
	identify and status commands, logical drive discovery and completion
	handling. FreeBSD attaches it to CAM, which RenkuOS does not have; here
	it is a SIM for the SCSI bus manager instead. Each logical drive is one
	target on LUN 0. Physical disks stay hidden, as FreeBSD hides them by
	default. Logical drives behind proxy controllers (logical bus > 0) are
	not exposed yet.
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

#include <kernel.h>

#include "ciss_haiku.h"


//#define TRACE_CISS
#ifdef TRACE_CISS
#	define TRACE(x...) dprintf("ciss: " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...) dprintf("ciss: " x)


#define CISS_DEVICE_MODULE_NAME		"busses/scsi/ciss/driver_v1"
#define CISS_SIM_MODULE_NAME		"busses/scsi/ciss/sim/driver_v1"
#define CISS_ID_GENERATOR			"ciss/id"
#define CISS_ID_ITEM				"ciss/id"
#define CISS_PRETTY_NAME			"HP Smart Array Controller"

// Limits, as in FreeBSD's cissvar.h.
#define CISS_MAX_REQUESTS			1024
#define CISS_MAX_LOGICAL			16
#define CISS_MAX_PHYSICAL			1024
#define CISS_MAX_SG_ELEMENTS		65
#define CISS_COMMAND_ALIGN			32
#define CISS_COMMAND_SG_LENGTH \
	(sizeof(struct ciss_sg_entry) * CISS_MAX_SG_ELEMENTS)
#define CISS_COMMAND_ALLOC_SIZE \
	((sizeof(struct ciss_command) + CISS_COMMAND_SG_LENGTH \
		+ CISS_COMMAND_ALIGN - 1) & ~(CISS_COMMAND_ALIGN - 1))
#define CISS_INTERRUPT_COALESCE_DELAY	0
#define CISS_INTERRUPT_COALESCE_COUNT	16

// RenkuOS limits: target IDs are a uchar, and one more is the initiator.
#define CISS_MAX_TARGETS			128
// Buffer for the internal (BMIC and report) commands, run one at a time.
#define CISS_INTERNAL_BUFFER_SIZE	(16 * 1024)
// Requests kept back from the SCSI bus manager's queue.
#define CISS_RESERVED_REQUESTS		2
#define CISS_INTERNAL_TIMEOUT		(60 * 1000)	// milliseconds
// How often the adapter's heartbeat is checked, in tenths of a second, and
// how many checks in a row must fail before the adapter is given up.
#define CISS_HEARTBEAT_RATE			100
#define CISS_HEARTBEAT_LIMIT		3
// How often, half a second apart, the status of a logical drive is read
// again after its exchanged media was accepted.
#define CISS_ACCEPT_MEDIA_RETRIES	10

// Performant transport fetch-size tags (cissvar.h).
#define CISS_SG_MAX		((CISS_SG_FETCH_MAX << 1) | 0x1)
#define CISS_SG_1		((CISS_SG_FETCH_1 << 1) | 0x01)
#define CISS_SG_2		((CISS_SG_FETCH_2 << 1) | 0x01)
#define CISS_SG_4		((CISS_SG_FETCH_4 << 1) | 0x01)
#define CISS_SG_8		((CISS_SG_FETCH_8 << 1) | 0x01)
#define CISS_SG_16		((CISS_SG_FETCH_16 << 1) | 0x01)
#define CISS_SG_32		((CISS_SG_FETCH_32 << 1) | 0x01)
#define CISS_SG_NONE	((CISS_SG_FETCH_NONE << 1) | 0x01)

// Board flags, as in ciss.c.
#define CISS_BOARD_SA5		1
#define CISS_BOARD_SA5B		2
#define CISS_BOARD_NOMSI	(1 << 4)
#define CISS_BOARD_SIMPLE	(1 << 5)

#define CISS_LD_NONEXISTENT	0
#define CISS_LD_ONLINE		1
#define CISS_LD_OFFLINE		2


/*!	CISS adapters have no defined programming interface value, so they are
	matched by subsystem vendor and device, as in FreeBSD's ciss.c.
*/
static const struct {
	uint16		subvendor;
	uint16		subdevice;
	int			flags;
	const char*	desc;
} kCissVendorData[] = {
	{ 0x0e11, 0x4070, CISS_BOARD_SA5 | CISS_BOARD_NOMSI | CISS_BOARD_SIMPLE,
		"Compaq Smart Array 5300" },
	{ 0x0e11, 0x4080, CISS_BOARD_SA5B | CISS_BOARD_NOMSI,
		"Compaq Smart Array 5i" },
	{ 0x0e11, 0x4082, CISS_BOARD_SA5B | CISS_BOARD_NOMSI,
		"Compaq Smart Array 532" },
	{ 0x0e11, 0x4083, CISS_BOARD_SA5B | CISS_BOARD_NOMSI,
		"HP Smart Array 5312" },
	{ 0x0e11, 0x4091, CISS_BOARD_SA5, "HP Smart Array 6i" },
	{ 0x0e11, 0x409A, CISS_BOARD_SA5, "HP Smart Array 641" },
	{ 0x0e11, 0x409B, CISS_BOARD_SA5, "HP Smart Array 642" },
	{ 0x0e11, 0x409C, CISS_BOARD_SA5, "HP Smart Array 6400" },
	{ 0x0e11, 0x409D, CISS_BOARD_SA5, "HP Smart Array 6400 EM" },
	{ 0x103C, 0x3211, CISS_BOARD_SA5, "HP Smart Array E200i" },
	{ 0x103C, 0x3212, CISS_BOARD_SA5, "HP Smart Array E200" },
	{ 0x103C, 0x3213, CISS_BOARD_SA5, "HP Smart Array E200i" },
	{ 0x103C, 0x3214, CISS_BOARD_SA5, "HP Smart Array E200i" },
	{ 0x103C, 0x3215, CISS_BOARD_SA5, "HP Smart Array E200i" },
	{ 0x103C, 0x3220, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3222, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3223, CISS_BOARD_SA5, "HP Smart Array P800" },
	{ 0x103C, 0x3225, CISS_BOARD_SA5, "HP Smart Array P600" },
	{ 0x103C, 0x3230, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3231, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3232, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3233, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3234, CISS_BOARD_SA5, "HP Smart Array P400" },
	{ 0x103C, 0x3235, CISS_BOARD_SA5, "HP Smart Array P400i" },
	{ 0x103C, 0x3236, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3237, CISS_BOARD_SA5, "HP Smart Array E500" },
	{ 0x103C, 0x3238, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3239, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x323A, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x323B, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x323C, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x323D, CISS_BOARD_SA5, "HP Smart Array P700m" },
	{ 0x103C, 0x3241, CISS_BOARD_SA5, "HP Smart Array P212" },
	{ 0x103C, 0x3243, CISS_BOARD_SA5, "HP Smart Array P410" },
	{ 0x103C, 0x3245, CISS_BOARD_SA5, "HP Smart Array P410i" },
	{ 0x103C, 0x3247, CISS_BOARD_SA5, "HP Smart Array P411" },
	{ 0x103C, 0x3249, CISS_BOARD_SA5, "HP Smart Array P812" },
	{ 0x103C, 0x324A, CISS_BOARD_SA5, "HP Smart Array P712m" },
	{ 0x103C, 0x324B, CISS_BOARD_SA5, "HP Smart Array" },
	{ 0x103C, 0x3350, CISS_BOARD_SA5, "HP Smart Array P222" },
	{ 0x103C, 0x3351, CISS_BOARD_SA5, "HP Smart Array P420" },
	{ 0x103C, 0x3352, CISS_BOARD_SA5, "HP Smart Array P421" },
	{ 0x103C, 0x3353, CISS_BOARD_SA5, "HP Smart Array P822" },
	{ 0x103C, 0x3354, CISS_BOARD_SA5, "HP Smart Array P420i" },
	{ 0x103C, 0x3355, CISS_BOARD_SA5, "HP Smart Array P220i" },
	{ 0x103C, 0x3356, CISS_BOARD_SA5, "HP Smart Array P721m" },
	{ 0x103C, 0x1920, CISS_BOARD_SA5, "HP Smart Array P430i" },
	{ 0x103C, 0x1921, CISS_BOARD_SA5, "HP Smart Array P830i" },
	{ 0x103C, 0x1922, CISS_BOARD_SA5, "HP Smart Array P430" },
	{ 0x103C, 0x1923, CISS_BOARD_SA5, "HP Smart Array P431" },
	{ 0x103C, 0x1924, CISS_BOARD_SA5, "HP Smart Array P830" },
	{ 0x103C, 0x1926, CISS_BOARD_SA5, "HP Smart Array P731m" },
	{ 0x103C, 0x1928, CISS_BOARD_SA5, "HP Smart Array P230i" },
	{ 0x103C, 0x1929, CISS_BOARD_SA5, "HP Smart Array P530" },
	{ 0x103C, 0x192A, CISS_BOARD_SA5, "HP Smart Array P531" },
	{ 0x103C, 0x21BD, CISS_BOARD_SA5, "HP Smart Array P244br" },
	{ 0x103C, 0x21BE, CISS_BOARD_SA5, "HP Smart Array P741m" },
	{ 0x103C, 0x21BF, CISS_BOARD_SA5, "HP Smart Array H240ar" },
	{ 0x103C, 0x21C0, CISS_BOARD_SA5, "HP Smart Array P440ar" },
	{ 0x103C, 0x21C1, CISS_BOARD_SA5, "HP Smart Array P840ar" },
	{ 0x103C, 0x21C2, CISS_BOARD_SA5, "HP Smart Array P440" },
	{ 0x103C, 0x21C3, CISS_BOARD_SA5, "HP Smart Array P441" },
	{ 0x103C, 0x21C5, CISS_BOARD_SA5, "HP Smart Array P841" },
	{ 0x103C, 0x21C6, CISS_BOARD_SA5, "HP Smart Array H244br" },
	{ 0x103C, 0x21C7, CISS_BOARD_SA5, "HP Smart Array H240" },
	{ 0x103C, 0x21C8, CISS_BOARD_SA5, "HP Smart Array H241" },
	{ 0x103C, 0x21CA, CISS_BOARD_SA5, "HP Smart Array P246br" },
	{ 0x103C, 0x21CB, CISS_BOARD_SA5, "HP Smart Array P840" },
	{ 0x103C, 0x21CC, CISS_BOARD_SA5, "HP Smart Array P542d" },
	{ 0x103C, 0x21CD, CISS_BOARD_SA5, "HP Smart Array P240nr" },
	{ 0x103C, 0x21CE, CISS_BOARD_SA5, "HP Smart Array H240nr" },
	{ 0, 0, 0, NULL }
};


struct ciss_softc;

struct ciss_request {
	struct ciss_softc*		cr_sc;
	struct ciss_command*	cr_cc;
	uint32					cr_ccphys;
	uint32					cr_tag;
	uint32					cr_sg_tag;
	uint32					cr_flags;
	scsi_ccb*				cr_ccb;		// NULL for internal commands
	struct ciss_request*	cr_next;
};

#define CISS_REQ_BUSY		(1 << 0)	// the adapter owns it
#define CISS_REQ_DONE		(1 << 1)	// completed, not yet handled
#define CISS_REQ_LOST		(1 << 2)	// given up on; never reused

struct ciss_ldrive {
	union ciss_device_address	address;
	int							status;
};

struct ciss_softc {
	device_node*			node;
	pci_device_module_info*	pci;
	pci_device*				device;
	int						unit;
	int						board;		// index in kCissVendorData

	scsi_bus				bus;
	scsi_dpc_cookie			dpc;

	// Names as cissreg.h's register macros expect them.
	int						ciss_regs_btag;
	addr_t					ciss_regs_bhandle;
	uint32					ciss_interrupt_mask;

	area_id					regs_area;
	size_t					regs_size;
	area_id					cfg_area;
	addr_t					cfg_base;
	size_t					cfg_size;
	volatile struct ciss_config_table*	cfg;
	volatile struct ciss_perf_config*	perf;

	uint32					irq;
	bool					use_msi;
	bool					handler_installed;

	area_id					dma_area;
	uint8*					commands;
	uint32					commands_phys;
	volatile uint64*		reply;
	uint32					reply_phys;
	uint32					reply_index;
	uint32					cycle;
	uint8*					buffer;
	uint32					buffer_phys;

	uint32					max_requests;
	struct ciss_request*	requests;
	struct ciss_request*	free_list;
	struct ciss_request*	done_head;
	struct ciss_request*	done_tail;
	spinlock				lock;

	uint32					max_sg;
	uint32					max_targets;
	uint32					max_logical;
	uint32					max_physical;
	union ciss_device_address	controller;	// for bus 0 BMIC commands
	struct ciss_ldrive*		ldrives;		// [max_targets], bus 0

	bool					running;	// interrupts on, DPC set up
	bool					failed;		// locked up and given up on

	uint32					outstanding;	// SCSI requests in flight
	uint32					completed;		// SCSI requests, ever
	uint32					last_heartbeat;
	uint32					last_completed;
	uint32					stalled;		// failed checks in a row
};


device_manager_info* gDeviceManager;
scsi_for_sim_interface* gSCSI;


//	#pragma mark - helpers


static int
ciss_lookup(uint16 subvendor, uint16 subdevice)
{
	for (int i = 0; kCissVendorData[i].desc != NULL; i++) {
		if (kCissVendorData[i].subvendor == subvendor
			&& kCissVendorData[i].subdevice == subdevice)
			return i;
	}
	return -1;
}


/*!	Returns the host address and size of a memory BAR, combining the two
	halves of a 64-bit BAR.
*/
static status_t
ciss_get_bar(const pci_info& info, int index, phys_addr_t* _address,
	uint64* _size)
{
	if (index < 0 || index > 5)
		return B_BAD_VALUE;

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
	if (address == 0 || size == 0)
		return B_BAD_VALUE;

	*_address = address;
	*_size = size;
	return B_OK;
}


/*!	The largest scatter/gather list to use, from the adapter's advertised
	maximum, as FreeBSD's XPT_PATH_INQ works it out.
*/
static uint32
ciss_sg_limit(uint32 maxSGLength)
{
	uint32 sgLength;
	if (maxSGLength == 0)
		sgLength = 17;
	else {
		// Round down to a power of two plus one, for the partial page.
		sgLength = maxSGLength - 1;
		uint32 power = 1;
		while (power * 2 <= sgLength)
			power *= 2;
		sgLength = power + 1;
	}
	if (sgLength > CISS_MAX_SG_ELEMENTS)
		sgLength = CISS_MAX_SG_ELEMENTS;
	if (sgLength < 2)
		sgLength = 2;
	return sgLength;
}


static uint32
ciss_target_limit(uint32 maxLogical)
{
	if (maxLogical == 0)
		maxLogical = CISS_MAX_LOGICAL;
	if (maxLogical > CISS_MAX_TARGETS)
		maxLogical = CISS_MAX_TARGETS;
	return maxLogical;
}


//	#pragma mark - transport


/*!	Marks the requests the adapter has completed, and moves the SCSI requests
	among them to the done list. An internal command belongs to its poller,
	which watches CISS_REQ_DONE. Called with sc->lock held.
*/
static void
ciss_collect(struct ciss_softc* sc)
{
	for (;;) {
		uint32 tag;
		if (sc->perf != NULL) {
			tag = (uint32)sc->reply[sc->reply_index];
			if ((tag & CISS_CYCLE_MASK) != sc->cycle)
				break;
			if (++sc->reply_index == sc->max_requests) {
				sc->reply_index = 0;
				sc->cycle ^= 1;
			}
		} else {
			tag = CISS_TL_SIMPLE_FETCH_CMD(sc);
			if (tag == CISS_TL_SIMPLE_OPQ_EMPTY)
				break;
		}

		uint32 index = tag >> 2;
		if (index == 0 || index >= sc->max_requests
			|| (sc->requests[index].cr_flags & CISS_REQ_BUSY) == 0) {
			ERROR("completed invalid request %" B_PRIu32 " (%#" B_PRIx32
				")\n", index, tag);
			continue;
		}

		struct ciss_request* cr = &sc->requests[index];
		cr->cr_cc->header.host_tag = tag;	// not updated by the adapter
		cr->cr_flags = (cr->cr_flags & ~CISS_REQ_BUSY) | CISS_REQ_DONE;
		if (cr->cr_ccb == NULL)
			continue;

		sc->outstanding--;
		sc->completed++;

		cr->cr_next = NULL;
		if (sc->done_tail != NULL)
			sc->done_tail->cr_next = cr;
		else
			sc->done_head = cr;
		sc->done_tail = cr;
	}
}


static struct ciss_request*
ciss_get_request(struct ciss_softc* sc)
{
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);

	struct ciss_request* cr = sc->free_list;
	if (cr != NULL)
		sc->free_list = cr->cr_next;

	release_spinlock(&sc->lock);
	restore_interrupts(state);

	if (cr == NULL)
		return NULL;

	// Clean up the command, as ciss_preen_command() does. The error
	// information goes in the space after the command, where the
	// scatter/gather list is; the adapter writes it there on completion.
	struct ciss_command* cc = cr->cr_cc;
	memset(cc, 0, CISS_COMMAND_ALLOC_SIZE);
	cc->header.host_tag = cr->cr_tag << 2;
	cc->error_info.error_info_address
		= cr->cr_ccphys + sizeof(struct ciss_command);
	cc->error_info.error_info_length
		= CISS_COMMAND_ALLOC_SIZE - sizeof(struct ciss_command);
	cr->cr_flags = 0;
	cr->cr_ccb = NULL;
	cr->cr_sg_tag = CISS_SG_NONE;
	cr->cr_next = NULL;
	return cr;
}


static void
ciss_release_request(struct ciss_request* cr)
{
	struct ciss_softc* sc = cr->cr_sc;
	if ((cr->cr_flags & CISS_REQ_LOST) != 0)
		return;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	cr->cr_flags = 0;
	cr->cr_next = sc->free_list;
	sc->free_list = cr;
	release_spinlock(&sc->lock);
	restore_interrupts(state);
}


static void
ciss_set_sg(struct ciss_request* cr, uint32 count)
{
	struct ciss_command* cc = cr->cr_cc;
	cc->header.sg_in_list = count;
	cc->header.sg_total = count;

	if (count == 0)
		cr->cr_sg_tag = CISS_SG_NONE;
	else if (count == 1)
		cr->cr_sg_tag = CISS_SG_1;
	else if (count == 2)
		cr->cr_sg_tag = CISS_SG_2;
	else if (count <= 4)
		cr->cr_sg_tag = CISS_SG_4;
	else if (count <= 8)
		cr->cr_sg_tag = CISS_SG_8;
	else if (count <= 16)
		cr->cr_sg_tag = CISS_SG_16;
	else if (count <= 32)
		cr->cr_sg_tag = CISS_SG_32;
	else
		cr->cr_sg_tag = CISS_SG_MAX;
}


/*!	Hands a request to the adapter. Called with sc->lock held. */
static void
ciss_post(struct ciss_request* cr)
{
	struct ciss_softc* sc = cr->cr_sc;
	cr->cr_flags |= CISS_REQ_BUSY;
	memory_write_barrier();
	if (sc->perf != NULL)
		CISS_TL_PERF_POST_CMD(sc, cr);
	else
		CISS_TL_SIMPLE_POST_CMD(sc, cr->cr_ccphys);
}


static void ciss_finish_list(struct ciss_request* done);


/*!	Runs an internal command and polls for its completion, with the
	adapter's interrupts masked (at attach and detach only). Takes
	completed SCSI requests off the done list too and finishes them.
	On a timeout the request stays with the adapter and is never reused.
*/
static status_t
ciss_poll_request(struct ciss_request* cr, int timeout)
{
	struct ciss_softc* sc = cr->cr_sc;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	ciss_post(cr);
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	// The flags change under the lock: on a shared INTx line, the interrupt
	// handler may collect the request on another CPU at any time.
	for (;;) {
		bool expired = timeout-- <= 0;

		state = disable_interrupts();
		acquire_spinlock(&sc->lock);
		ciss_collect(sc);
		struct ciss_request* done = sc->done_head;
		sc->done_head = sc->done_tail = NULL;
		bool finished = (cr->cr_flags & CISS_REQ_DONE) != 0;
		if (finished)
			cr->cr_flags &= ~CISS_REQ_DONE;
		else if (expired)
			cr->cr_flags |= CISS_REQ_LOST;
		release_spinlock(&sc->lock);
		restore_interrupts(state);

		ciss_finish_list(done);

		if (finished)
			return B_OK;
		if (expired)
			break;
		spin(1000);
	}

	ERROR("internal command %#x timed out\n", cr->cr_cc->cdb.cdb[0]);
	return B_TIMED_OUT;
}


/*!	Returns the command status of a completed request, as
	_ciss_report_request() does: under- and overruns of the report LUNs
	and INQUIRY commands are not errors.
*/
static int
ciss_command_status(struct ciss_request* cr)
{
	struct ciss_command* cc = cr->cr_cc;
	struct ciss_error_info* ce = (struct ciss_error_info*)&cc->sg[0];

	if ((cc->header.host_tag & CISS_HDR_HOST_TAG_ERROR) == 0)
		return CISS_CMD_STATUS_SUCCESS;

	if ((ce->command_status == CISS_CMD_STATUS_DATA_OVERRUN
			|| ce->command_status == CISS_CMD_STATUS_DATA_UNDERRUN)
		&& (cc->cdb.cdb[0] == CISS_OPCODE_REPORT_LOGICAL_LUNS
			|| cc->cdb.cdb[0] == CISS_OPCODE_REPORT_PHYSICAL_LUNS
			|| cc->cdb.cdb[0] == SCSI_OP_INQUIRY))
		return CISS_CMD_STATUS_SUCCESS;

	if (ce->command_status == CISS_CMD_STATUS_INVALID_COMMAND) {
		ERROR("invalid command %#x, offense size %d at %d, value %#"
			B_PRIx32 "\n", cc->cdb.cdb[0],
			ce->additional_error_info.invalid_command.offense_size,
			ce->additional_error_info.invalid_command.offense_offset,
			ce->additional_error_info.invalid_command.offense_value);
	}
	return ce->command_status;
}


/*!	Runs an internal command whose data, if any, goes through sc->buffer.
	Only one runs at a time: at attach and detach.
*/
static status_t
ciss_internal_command(struct ciss_softc* sc,
	const union ciss_device_address& address, const uint8* cdb,
	uint8 cdbLength, int direction, size_t length, int* _commandStatus)
{
	if (length > CISS_INTERNAL_BUFFER_SIZE || cdbLength > CISS_CDB_BUFFER_SIZE)
		return B_BAD_VALUE;

	struct ciss_request* cr = ciss_get_request(sc);
	if (cr == NULL)
		return B_BUSY;

	struct ciss_command* cc = cr->cr_cc;
	cc->header.address = address;
	cc->cdb.cdb_length = cdbLength;
	cc->cdb.type = CISS_CDB_TYPE_COMMAND;
	cc->cdb.attribute = CISS_CDB_ATTRIBUTE_SIMPLE;
	cc->cdb.direction = direction;
	cc->cdb.timeout = 30;
	memcpy(cc->cdb.cdb, cdb, cdbLength);

	if (length > 0) {
		cc->sg[0].address = sc->buffer_phys;
		cc->sg[0].length = length;
		cc->sg[0].extension = 0;
		ciss_set_sg(cr, 1);
	} else
		ciss_set_sg(cr, 0);

	status_t status = ciss_poll_request(cr, CISS_INTERNAL_TIMEOUT);
	if (status != B_OK)
		return status;

	*_commandStatus = ciss_command_status(cr);
	ciss_release_request(cr);
	return B_OK;
}


static void
ciss_build_bmic(struct ciss_bmic_cdb* cbc, uint8 opcode, uint8 logicalDrive,
	size_t length, bool dataOut)
{
	memset(cbc, 0, sizeof(*cbc));
	cbc->opcode = dataOut
		? CISS_ARRAY_CONTROLLER_WRITE : CISS_ARRAY_CONTROLLER_READ;
	cbc->log_drive = logicalDrive;
	cbc->bmic_opcode = opcode;
	cbc->size = B_HOST_TO_BENDIAN_INT16((uint16)length);
}


/*!	Sends a BMIC command, as ciss_get_bmic_request() builds it. Data goes
	through sc->buffer: for a write the caller fills it first.
*/
static status_t
ciss_bmic(struct ciss_softc* sc, const union ciss_device_address& address,
	uint8 opcode, uint8 logicalDrive, size_t length, bool dataOut)
{
	struct ciss_bmic_cdb cbc;
	ciss_build_bmic(&cbc, opcode, logicalDrive, length, dataOut);

	if (!dataOut)
		memset(sc->buffer, 0, length);

	int commandStatus;
	status_t status = ciss_internal_command(sc, address, (uint8*)&cbc,
		sizeof(cbc), length == 0 ? CISS_CDB_DIRECTION_NONE
			: dataOut ? CISS_CDB_DIRECTION_WRITE : CISS_CDB_DIRECTION_READ,
		length, &commandStatus);
	if (status != B_OK)
		return status;

	if (commandStatus != CISS_CMD_STATUS_SUCCESS) {
		ERROR("BMIC command %#x failed, command status %d\n", opcode,
			commandStatus);
		return B_IO_ERROR;
	}
	return B_OK;
}


//	#pragma mark - adapter setup


static status_t
ciss_update_config(struct ciss_softc* sc)
{
	CISS_TL_SIMPLE_WRITE(sc, CISS_TL_SIMPLE_IDBR,
		CISS_TL_SIMPLE_IDBR_CFG_TABLE);
	for (int i = 0; i < 1000; i++) {
		if ((CISS_TL_SIMPLE_READ(sc, CISS_TL_SIMPLE_IDBR)
				& CISS_TL_SIMPLE_IDBR_CFG_TABLE) == 0)
			return B_OK;
		spin(1000);
	}
	return B_TIMED_OUT;
}


static status_t
ciss_wait_adapter(struct ciss_softc* sc)
{
	if ((sc->cfg->active_method & CISS_TRANSPORT_METHOD_READY) != 0)
		return B_OK;

	ERROR("waiting for adapter to come ready...\n");
	for (int i = 0; i <= 30; i++) {
		snooze(1000000);
		if ((sc->cfg->active_method & CISS_TRANSPORT_METHOD_READY) != 0)
			return B_OK;
	}
	ERROR("timed out waiting for adapter to come ready\n");
	return B_TIMED_OUT;
}


static void
ciss_init_perf(struct ciss_softc* sc)
{
	volatile struct ciss_perf_config* pc = sc->perf;

	memset((void*)sc->reply, 0, sizeof(uint64) * sc->max_requests);
	sc->cycle = 1;
	sc->reply_index = 0;

	// Preload the fetch table with common command sizes, as FreeBSD does.
	size_t base = sizeof(struct ciss_command);
	size_t sg = sizeof(struct ciss_sg_entry);
	pc->fetch_count[CISS_SG_FETCH_NONE] = (base + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_1] = (base + sg * 1 + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_2] = (base + sg * 2 + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_4] = (base + sg * 4 + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_8] = (base + sg * 8 + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_16] = (base + sg * 16 + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_32] = (base + sg * 32 + 15) / 16;
	pc->fetch_count[CISS_SG_FETCH_MAX] = (CISS_COMMAND_ALLOC_SIZE + 15) / 16;

	pc->rq_size = sc->max_requests;
	pc->rq_count = 1;
	pc->rq_bank_hi = 0;
	pc->rq_bank_lo = 0;
	pc->rq[0].rq_addr_hi = 0;
	pc->rq[0].rq_addr_lo = sc->reply_phys;
}


/*!	Allocates the commands, the Performant reply queue and the internal
	buffer in one physically contiguous area below 4 GiB: the adapter takes
	32-bit command addresses.
*/
static status_t
ciss_alloc_dma(struct ciss_softc* sc)
{
	size_t commandsSize = CISS_COMMAND_ALLOC_SIZE * sc->max_requests;
	size_t replyOffset = (commandsSize + 63) & ~(size_t)63;
	size_t replySize = sizeof(uint64) * sc->max_requests;
	size_t bufferOffset = (replyOffset + replySize + B_PAGE_SIZE - 1)
		& ~(size_t)(B_PAGE_SIZE - 1);
	size_t size = bufferOffset + CISS_INTERNAL_BUFFER_SIZE;

	void* address;
	sc->dma_area = create_area("ciss commands", &address, B_ANY_KERNEL_ADDRESS,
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
	sc->commands = (uint8*)address;
	sc->commands_phys = (uint32)entry.address;
	sc->reply = (volatile uint64*)(sc->commands + replyOffset);
	sc->reply_phys = sc->commands_phys + replyOffset;
	sc->buffer = sc->commands + bufferOffset;
	sc->buffer_phys = sc->commands_phys + bufferOffset;

	sc->requests = new(std::nothrow) ciss_request[sc->max_requests];
	if (sc->requests == NULL)
		return B_NO_MEMORY;

	// Request 0 is never used, as in FreeBSD: tag 0 would be ambiguous.
	sc->free_list = NULL;
	for (uint32 i = sc->max_requests - 1; i >= 1; i--) {
		struct ciss_request* cr = &sc->requests[i];
		cr->cr_sc = sc;
		cr->cr_tag = i;
		cr->cr_cc = (struct ciss_command*)(sc->commands
			+ CISS_COMMAND_ALLOC_SIZE * i);
		cr->cr_ccphys = sc->commands_phys + CISS_COMMAND_ALLOC_SIZE * i;
		cr->cr_flags = 0;
		cr->cr_ccb = NULL;
		cr->cr_next = sc->free_list;
		sc->free_list = cr;
	}
	sc->requests[0].cr_flags = 0;
	return B_OK;
}


static status_t
ciss_map_bars(struct ciss_softc* sc, const pci_info& info)
{
	phys_addr_t address;
	uint64 size;
	status_t status = ciss_get_bar(info, 0, &address, &size);
	if (status != B_OK) {
		ERROR("can't find the register window\n");
		return status;
	}

	void* virtualAddress;
	sc->regs_area = map_physical_memory("ciss registers", address, size,
		B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		&virtualAddress);
	if (sc->regs_area < 0)
		return sc->regs_area;
	sc->ciss_regs_bhandle = (addr_t)virtualAddress;
	sc->regs_size = size;

	// Find the BAR holding the config table: a config space offset.
	uint32 cfgOffset = CISS_TL_SIMPLE_READ(sc, CISS_TL_SIMPLE_CFG_BAR) & 0xffff;
	if (cfgOffset == CISS_TL_SIMPLE_BAR_REGS) {
		sc->cfg_base = sc->ciss_regs_bhandle;
		sc->cfg_size = sc->regs_size;
	} else {
		if (cfgOffset < PCI_base_registers
			|| cfgOffset > PCI_base_registers + 5 * 4 || (cfgOffset & 3) != 0) {
			ERROR("config table BAR %#" B_PRIx32 " is invalid\n", cfgOffset);
			return B_BAD_DATA;
		}
		status = ciss_get_bar(info, (cfgOffset - PCI_base_registers) / 4,
			&address, &size);
		if (status != B_OK) {
			ERROR("can't find the config window\n");
			return status;
		}
		sc->cfg_area = map_physical_memory("ciss config", address, size,
			B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
			&virtualAddress);
		if (sc->cfg_area < 0)
			return sc->cfg_area;
		sc->cfg_base = (addr_t)virtualAddress;
		sc->cfg_size = size;
	}

	uint32 offset = CISS_TL_SIMPLE_READ(sc, CISS_TL_SIMPLE_CFG_OFF);
	if ((uint64)offset + sizeof(struct ciss_config_table) > sc->cfg_size) {
		ERROR("config table outside window\n");
		return B_BAD_DATA;
	}
	sc->cfg = (volatile struct ciss_config_table*)(sc->cfg_base + offset);

	if (memcmp((const void*)sc->cfg->signature, "CISS", 4) != 0) {
		ERROR("config signature mismatch\n");
		return B_BAD_DATA;
	}
	return B_OK;
}


/*!	Selects the transport, preferring Performant, as ciss_init_pci() does.
*/
static status_t
ciss_select_transport(struct ciss_softc* sc, uint32 boardFlags)
{
	uint32 supported;
	if ((boardFlags & CISS_BOARD_SIMPLE) != 0)
		supported = CISS_TRANSPORT_METHOD_SIMPLE;
	else
		supported = sc->cfg->supported_methods;

	uint32 cfgOffset = (addr_t)sc->cfg - sc->cfg_base;
	for (;;) {
		uint32 method;
		sc->perf = NULL;
		if ((supported & CISS_TRANSPORT_METHOD_PERF) != 0) {
			method = CISS_TRANSPORT_METHOD_PERF;
			uint64 perfOffset = (uint64)cfgOffset
				+ sc->cfg->transport_offset;
			if (perfOffset + sizeof(struct ciss_perf_config)
					> sc->cfg_size) {
				ERROR("Performant config outside window\n");
				supported &= ~method;
				continue;
			}
			sc->perf = (volatile struct ciss_perf_config*)
				(sc->cfg_base + perfOffset);
			ciss_init_perf(sc);
		} else if ((supported & CISS_TRANSPORT_METHOD_SIMPLE) != 0) {
			method = CISS_TRANSPORT_METHOD_SIMPLE;
		} else {
			ERROR("no supported transport method (%#" B_PRIx32 ")\n",
				sc->cfg->supported_methods);
			return B_NOT_SUPPORTED;
		}

		// Commands live in the low 4 GiB; default interrupt coalescing.
		sc->cfg->requested_method = method;
		sc->cfg->command_physlimit = 0;
		sc->cfg->interrupt_coalesce_delay = CISS_INTERRUPT_COALESCE_DELAY;
		sc->cfg->interrupt_coalesce_count = CISS_INTERRUPT_COALESCE_COUNT;
#if defined(__i386__)
		// As FreeBSD does on i386.
		sc->cfg->host_driver |= CISS_DRIVER_SCSI_PREFETCH;
#endif

		if (ciss_update_config(sc) != B_OK) {
			ERROR("adapter refuses to accept config update (IDBR %#"
				B_PRIx32 ")\n", CISS_TL_SIMPLE_READ(sc, CISS_TL_SIMPLE_IDBR));
			return B_ERROR;
		}
		if ((sc->cfg->active_method & method) != 0) {
			dprintf("ciss%d: %s transport\n", sc->unit,
				method == CISS_TRANSPORT_METHOD_PERF
					? "Performant" : "Simple");
			return B_OK;
		}

		supported &= ~method;
		if (supported == 0) {
			ERROR("adapter refuses the available transports (%#" B_PRIx32
				")\n", sc->cfg->active_method);
			return B_ERROR;
		}
	}
}


static status_t
ciss_identify_adapter(struct ciss_softc* sc)
{
	union ciss_device_address address;
	memset(&address, 0, sizeof(address));

	status_t status = ciss_bmic(sc, address, CISS_BMIC_ID_CTLR, 0,
		sizeof(struct ciss_bmic_id_table), false);
	if (status != B_OK) {
		ERROR("error reading adapter information\n");
		return status;
	}

	struct ciss_bmic_id_table* id = (struct ciss_bmic_id_table*)sc->buffer;
	if ((id->controller_flags & CONTROLLER_FLAGS_BIG_MAP_SUPPORT) == 0) {
		ERROR("adapter does not support BIG_MAP\n");
		return B_NOT_SUPPORTED;
	}

	dprintf("ciss%d: %s, firmware %.4s, %d logical drive(s) configured\n",
		sc->unit, kCissVendorData[sc->board].desc,
		id->running_firmware_revision, id->configured_logical_drives);

	// Earlier controllers leave these 0, as FreeBSD notes.
	sc->max_logical = sc->cfg->max_logical_supported;
	if (sc->max_logical == 0)
		sc->max_logical = CISS_MAX_LOGICAL;
	sc->max_physical = sc->cfg->max_physical_supported;
	if (sc->max_physical == 0)
		sc->max_physical = CISS_MAX_PHYSICAL;
	return B_OK;
}


/*!	Runs Report Logical or Physical LUNs into sc->buffer and returns the
	number of entries, which fit in the buffer.
*/
static status_t
ciss_report_luns(struct ciss_softc* sc, uint8 opcode, uint32 units,
	uint32* _count)
{
	uint32 maxUnits = (CISS_INTERNAL_BUFFER_SIZE
		- sizeof(struct ciss_lun_report)) / sizeof(union ciss_device_address);
	if (units > maxUnits)
		units = maxUnits;
	uint32 size = sizeof(struct ciss_lun_report)
		+ units * sizeof(union ciss_device_address);

	struct ciss_report_cdb crc;
	memset(&crc, 0, sizeof(crc));
	crc.opcode = opcode;
	crc.length = B_HOST_TO_BENDIAN_INT32(size);

	memset(sc->buffer, 0, size);
	struct ciss_lun_report* cll = (struct ciss_lun_report*)sc->buffer;
	cll->list_size = B_HOST_TO_BENDIAN_INT32(size
		- sizeof(struct ciss_lun_report));

	union ciss_device_address address;
	memset(&address, 0, sizeof(address));
	address.physical.mode = CISS_HDR_ADDRESS_MODE_PERIPHERAL;

	int commandStatus;
	status_t status = ciss_internal_command(sc, address, (uint8*)&crc,
		sizeof(crc), CISS_CDB_DIRECTION_READ, size, &commandStatus);
	if (status != B_OK)
		return status;
	if (commandStatus != CISS_CMD_STATUS_SUCCESS) {
		ERROR("report LUNs %#x failed, command status %d\n", opcode,
			commandStatus);
		return B_IO_ERROR;
	}

	uint32 count = B_BENDIAN_TO_HOST_INT32(cll->list_size)
		/ sizeof(union ciss_device_address);
	if (count > units) {
		ERROR("adapter reports %" B_PRIu32 " units, more than the %" B_PRIu32
			" asked for\n", count, units);
		count = units;
	}
	*_count = count;
	return B_OK;
}


/*!	Finds the bus 0 controller address for BMIC commands, as
	ciss_init_physical() builds ciss_controllers[]. Proxy controllers
	(other logical buses) are only reported.
*/
static status_t
ciss_init_physical(struct ciss_softc* sc)
{
	memset(&sc->controller, 0, sizeof(sc->controller));

	uint32 count;
	status_t status = ciss_report_luns(sc, CISS_OPCODE_REPORT_PHYSICAL_LUNS,
		sc->max_physical, &count);
	if (status != B_OK)
		return status;

	struct ciss_lun_report* cll = (struct ciss_lun_report*)sc->buffer;
	for (uint32 i = 0; i < count; i++) {
		if (cll->lun[i].physical.extra_address != 0)
			continue;
		if (cll->lun[i].physical.bus == 0)
			sc->controller = cll->lun[i];
		else {
			dprintf("ciss%d: proxy controller on logical bus %d is not "
				"supported\n", sc->unit, (int)cll->lun[i].physical.bus);
		}
	}
	return B_OK;
}


static int
ciss_decode_ldrive_status(int status)
{
	switch (status) {
		case CISS_LSTATUS_NOT_CONFIGURED:
			return CISS_LD_NONEXISTENT;

		case CISS_LSTATUS_OK:
		case CISS_LSTATUS_INTERIM_RECOVERY:
		case CISS_LSTATUS_READY_RECOVERY:
		case CISS_LSTATUS_RECOVERING:
		case CISS_LSTATUS_EXPANDING:
		case CISS_LSTATUS_QUEUED_FOR_EXPANSION:
			return CISS_LD_ONLINE;

		case CISS_LSTATUS_FAILED:
		case CISS_LSTATUS_WRONG_PDRIVE:
		case CISS_LSTATUS_MISSING_PDRIVE:
		case CISS_LSTATUS_BECOMING_READY:
		default:
			return CISS_LD_OFFLINE;
	}
}


/*!	Identifies one logical drive and reads its status, as
	ciss_identify_logical() and ciss_get_ldrive_status() do. Returns
	B_TIMED_OUT if a command timed out, and B_OK otherwise: a drive that
	can't be identified is only left out.
*/
static status_t
ciss_identify_logical(struct ciss_softc* sc, struct ciss_ldrive* ld,
	int target)
{
	ld->status = CISS_LD_NONEXISTENT;

	status_t status = ciss_bmic(sc, sc->controller, CISS_BMIC_ID_LDRIVE,
		target, sizeof(struct ciss_bmic_id_ldrive), false);
	if (status != B_OK) {
		ERROR("error reading logical drive %d ID\n", target);
		return status == B_TIMED_OUT ? status : B_OK;
	}
	struct ciss_bmic_id_ldrive* id = (struct ciss_bmic_id_ldrive*)sc->buffer;
	uint16 blockSize = id->block_size;
	uint32 blocks = id->blocks_available;
	uint8 faultTolerance = id->fault_tolerance;

	status = ciss_bmic(sc, sc->controller, CISS_BMIC_ID_LSTATUS, target,
		sizeof(struct ciss_bmic_id_lstatus), false);
	if (status != B_OK) {
		ERROR("error reading logical drive %d status\n", target);
		return status == B_TIMED_OUT ? status : B_OK;
	}
	struct ciss_bmic_id_lstatus* lstatus
		= (struct ciss_bmic_id_lstatus*)sc->buffer;
	uint8 rawStatus = lstatus->status;
	bool mediaExchanged = lstatus->media_exchanged != 0;
	ld->status = ciss_decode_ldrive_status(rawStatus);

	dprintf("ciss%d: logical drive %d: RAID type %d, %" B_PRIu32 " blocks of "
		"%u bytes, status %d\n", sc->unit, target, faultTolerance, blocks,
		blockSize, rawStatus);

	// If the drive has had media exchanged, bring it online, as FreeBSD
	// does. The status changes some time later. FreeBSD learns of it from
	// its notify thread; here the status is read again for a while.
	if (mediaExchanged) {
		status = ciss_bmic(sc, sc->controller, CISS_BMIC_ACCEPT_MEDIA, target,
			0, false);
		if (status != B_OK)
			ERROR("error accepting media into logical drive %d\n", target);
		if (status == B_TIMED_OUT)
			return status;

		for (int i = 0; status == B_OK && ld->status != CISS_LD_ONLINE
				&& i < CISS_ACCEPT_MEDIA_RETRIES; i++) {
			snooze(500000);
			status = ciss_bmic(sc, sc->controller, CISS_BMIC_ID_LSTATUS,
				target, sizeof(struct ciss_bmic_id_lstatus), false);
			if (status == B_TIMED_OUT)
				return status;
			if (status == B_OK)
				ld->status = ciss_decode_ldrive_status(lstatus->status);
		}
		dprintf("ciss%d: logical drive %d: media was exchanged, drive is %s\n",
			sc->unit, target,
			ld->status == CISS_LD_ONLINE ? "online" : "not online");
	}
	return B_OK;
}


static status_t
ciss_init_logical(struct ciss_softc* sc)
{
	sc->ldrives = new(std::nothrow) ciss_ldrive[sc->max_targets];
	if (sc->ldrives == NULL)
		return B_NO_MEMORY;
	for (uint32 i = 0; i < sc->max_targets; i++) {
		sc->ldrives[i].status = CISS_LD_NONEXISTENT;
	}

	uint32 count;
	status_t status = ciss_report_luns(sc, CISS_OPCODE_REPORT_LOGICAL_LUNS,
		sc->max_logical, &count);
	if (status != B_OK)
		return status;

	// Copy the list: identifying each drive reuses the buffer.
	union ciss_device_address* luns
		= new(std::nothrow) ciss_device_address[count > 0 ? count : 1];
	if (luns == NULL)
		return B_NO_MEMORY;
	memcpy(luns, ((struct ciss_lun_report*)sc->buffer)->lun,
		count * sizeof(union ciss_device_address));

	dprintf("ciss%d: %" B_PRIu32 " logical drive(s)\n", sc->unit, count);
	for (uint32 i = 0; i < count; i++) {
		uint32 lun = luns[i].logical.lun;
		int bus = CISS_LUN_TO_BUS(lun);
		int target = CISS_LUN_TO_TARGET(lun);
		if (bus != 0) {
			dprintf("ciss%d: logical drive %d on bus %d is behind a proxy "
				"controller, not supported\n", sc->unit, target, bus);
			continue;
		}
		if ((uint32)target >= sc->max_targets) {
			ERROR("logical drive %d is beyond the %" B_PRIu32 " supported\n",
				target, sc->max_targets);
			continue;
		}

		struct ciss_ldrive* ld = &sc->ldrives[target];
		ld->address = luns[i];
		// After a timeout the adapter may still write the answer into
		// sc->buffer, over the next command's: stop and fail the attach.
		status = ciss_identify_logical(sc, ld, target);
		if (status != B_OK)
			break;
	}

	delete[] luns;
	return status;
}


/*!	Puts the data of the flush command in the internal buffer, which nothing
	else uses once the adapter is attached. Flushes, but leaves the cache
	enabled, as FreeBSD does.
*/
static void
ciss_prepare_flush(struct ciss_softc* sc)
{
	memset(sc->buffer, 0, sizeof(struct ciss_bmic_flush_cache));
	struct ciss_bmic_flush_cache* cbfc
		= (struct ciss_bmic_flush_cache*)sc->buffer;
	cbfc->flag = CISS_BMIC_FLUSH_AND_ENABLE;
}


static status_t
ciss_flush_adapter(struct ciss_softc* sc)
{
	union ciss_device_address address;
	memset(&address, 0, sizeof(address));

	status_t status = ciss_bmic(sc, address, CISS_BMIC_FLUSH_CACHE, 0,
		sizeof(struct ciss_bmic_flush_cache), true);
	if (status != B_OK)
		ERROR("error flushing the adapter cache\n");
	return status;
}


//	#pragma mark - interrupts and completion


static void
ciss_complete_scsi(struct ciss_request* cr)
{
	scsi_ccb* ccb = cr->cr_ccb;
	struct ciss_command* cc = cr->cr_cc;
	struct ciss_error_info* ce = (struct ciss_error_info*)&cc->sg[0];

	ccb->device_status = SCSI_STATUS_GOOD;
	ccb->data_resid = 0;
	ccb->sense_resid = 0;

	if ((cc->header.host_tag & CISS_HDR_HOST_TAG_ERROR) == 0) {
		ccb->subsys_status = SCSI_REQ_CMP;
	} else {
		uint32 residual = ce->residual_count;
		if (residual > ccb->data_length)
			residual = ccb->data_length;

		switch (ce->command_status) {
			case CISS_CMD_STATUS_SUCCESS:
				ccb->subsys_status = SCSI_REQ_CMP;
				break;

			case CISS_CMD_STATUS_DATA_UNDERRUN:
				ccb->subsys_status = SCSI_REQ_CMP;
				ccb->data_resid = residual;
				break;

			case CISS_CMD_STATUS_TARGET_STATUS:
			{
				ccb->device_status = ce->scsi_status;
				ccb->data_resid = residual;
				if (ce->scsi_status == SCSI_STATUS_GOOD
					|| ce->scsi_status == SCSI_STATUS_CONDITION_MET) {
					ccb->subsys_status = SCSI_REQ_CMP;
					break;
				}
				// Have it retried later. The bus manager's own handling of
				// QUEUE FULL can unblock a device that it never blocked,
				// which panics.
				if (ce->scsi_status == SCSI_STATUS_QUEUE_FULL) {
					ccb->subsys_status = SCSI_BUSY;
					break;
				}

				// The sense data follows the error information in the
				// command's own space: bound it by that and by the CCB.
				size_t space = CISS_COMMAND_ALLOC_SIZE
					- sizeof(struct ciss_command)
					- sizeof(struct ciss_error_info);
				size_t length = ce->sense_length;
				if (length > space)
					length = space;
				if (length > SCSI_MAX_SENSE_SIZE)
					length = SCSI_MAX_SENSE_SIZE;
				memset(ccb->sense, 0, SCSI_MAX_SENSE_SIZE);
				memcpy(ccb->sense, ce->sense_info, length);
				ccb->sense_resid = SCSI_MAX_SENSE_SIZE - length;

				ccb->subsys_status = SCSI_REQ_CMP_ERR;
				if (length > 0
					&& ce->scsi_status == SCSI_STATUS_CHECK_CONDITION)
					ccb->subsys_status |= SCSI_AUTOSNS_VALID;
				break;
			}

			case CISS_CMD_STATUS_DATA_OVERRUN:
				// The device had more to say than was asked for: not an
				// error for INQUIRY and the CISS report LUNs commands, as
				// in FreeBSD's _ciss_report_request(). The bus scan's
				// INQUIRY relies on it.
				if (ciss_command_status(cr) == CISS_CMD_STATUS_SUCCESS)
					ccb->subsys_status = SCSI_REQ_CMP;
				else
					ccb->subsys_status = SCSI_DATA_RUN_ERR;
				break;

			case CISS_CMD_STATUS_INVALID_COMMAND:
				ciss_command_status(cr);	// logs the offending field
				ccb->subsys_status = SCSI_REQ_INVALID;
				break;

			case CISS_CMD_STATUS_TIMEOUT:
				ccb->subsys_status = SCSI_CMD_TIMEOUT;
				break;

			case CISS_CMD_STATUS_ABORTED:
			case CISS_CMD_STATUS_UNSOLICITED_ABORT:
				ccb->subsys_status = SCSI_REQ_ABORTED;
				break;

			case CISS_CMD_STATUS_CONNECTION_LOST:
				ccb->subsys_status = SCSI_SEL_TIMEOUT;
				break;

			default:
				// Never SCSI_REQ_CMP_ERR with a GOOD device status here:
				// scsi_periph would take that for success.
				ERROR("command %#x failed, command status %d\n",
					cc->cdb.cdb[0], ce->command_status);
				ccb->subsys_status = SCSI_HBA_ERR;
				break;
		}
	}

	ciss_release_request(cr);
	gSCSI->finished(ccb, 1);
}


/*!	Finishes the SCSI requests of a list taken off the done list. */
static void
ciss_finish_list(struct ciss_request* done)
{
	while (done != NULL) {
		struct ciss_request* next = done->cr_next;
		ciss_complete_scsi(done);
		done = next;
	}
}


/*!	Runs in the SCSI bus manager's service thread, which may block. */
static void
ciss_dpc(void* arg)
{
	struct ciss_softc* sc = (struct ciss_softc*)arg;

	for (;;) {
		cpu_status state = disable_interrupts();
		acquire_spinlock(&sc->lock);
		struct ciss_request* done = sc->done_head;
		sc->done_head = sc->done_tail = NULL;
		release_spinlock(&sc->lock);
		restore_interrupts(state);

		if (done == NULL)
			break;

		ciss_finish_list(done);
	}
}


/*!	Gives up on an adapter that has locked up: takes it off the bus, so that
	it can't write to memory any more, and fails the requests it holds.
	Called with sc->failed set and sc->running cleared, so none are added.
*/
static void
ciss_fail_adapter(struct ciss_softc* sc)
{
	CISS_TL_SIMPLE_DISABLE_INTERRUPTS(sc);
	uint16 command = sc->pci->read_pci_config(sc->device, PCI_command, 2);
	sc->pci->write_pci_config(sc->device, PCI_command, 2,
		command & ~PCI_command_master);

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	// What it did complete keeps its real status.
	ciss_collect(sc);
	struct ciss_request* done = sc->done_head;
	sc->done_head = sc->done_tail = NULL;

	struct ciss_request* lost = NULL;
	for (uint32 i = 1; i < sc->max_requests; i++) {
		struct ciss_request* cr = &sc->requests[i];
		if ((cr->cr_flags & CISS_REQ_BUSY) == 0 || cr->cr_ccb == NULL)
			continue;
		cr->cr_flags = CISS_REQ_LOST;
		cr->cr_next = lost;
		lost = cr;
	}
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	ciss_finish_list(done);
	while (lost != NULL) {
		scsi_ccb* ccb = lost->cr_ccb;
		lost = lost->cr_next;
		ccb->device_status = SCSI_STATUS_GOOD;
		ccb->data_resid = ccb->data_length;
		ccb->sense_resid = 0;
		ccb->subsys_status = SCSI_HBA_ERR;
		gSCSI->finished(ccb, 1);
	}
}


/*!	Kernel daemon hook: checks that the adapter is alive, as FreeBSD's
	ciss_periodic() does. Unlike there, a heartbeat that stands still only
	counts while requests are in flight and none completes.
*/
static void
ciss_check_adapter(void* arg, int iteration)
{
	struct ciss_softc* sc = (struct ciss_softc*)arg;
	uint32 heartbeat = sc->cfg->heartbeat;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	if (sc->running && sc->outstanding != 0
		&& heartbeat == sc->last_heartbeat
		&& sc->completed == sc->last_completed)
		sc->stalled++;
	else
		sc->stalled = 0;
	sc->last_heartbeat = heartbeat;
	sc->last_completed = sc->completed;

	bool fail = sc->stalled >= CISS_HEARTBEAT_LIMIT;
	if (fail) {
		sc->failed = true;
		sc->running = false;
		sc->stalled = 0;
	}
	uint32 outstanding = sc->outstanding;
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	if (fail) {
		dprintf("ciss%d: the adapter has locked up, failing %" B_PRIu32
			" request(s); its drives are gone until a restart\n", sc->unit,
			outstanding);
		ciss_fail_adapter(sc);
	}
}


static int32
ciss_interrupt(void* data)
{
	struct ciss_softc* sc = (struct ciss_softc*)data;

	if (!sc->use_msi) {
		// A shared INTx line: only claim it when the adapter has
		// something for us. The register read also flushes the posted
		// reply-queue writes ahead of the interrupt.
		uint32 isr = CISS_TL_SIMPLE_READ(sc, CISS_TL_SIMPLE_ISR);
		if (sc->perf != NULL) {
			CISS_TL_PERF_FLUSH_INT(sc);
			uint32 tag = (uint32)sc->reply[sc->reply_index];
			if ((tag & CISS_CYCLE_MASK) != sc->cycle
				&& (isr & sc->ciss_interrupt_mask) == 0)
				return B_UNHANDLED_INTERRUPT;
			// Clear the interrupt and flush the bridges, as
			// ciss_perf_intr() does.
			CISS_TL_PERF_CLEAR_INT(sc);
			CISS_TL_PERF_FLUSH_INT(sc);
		} else if ((isr & sc->ciss_interrupt_mask) == 0)
			return B_UNHANDLED_INTERRUPT;
	}

	// The running check and the DPC call stay under the lock, so that once
	// ciss_sim_uninit_bus() has cleared running, no DPC is scheduled.
	acquire_spinlock(&sc->lock);
	ciss_collect(sc);
	bool haveWork = sc->done_head != NULL;
	if (haveWork && sc->running)
		gSCSI->schedule_dpc(sc->bus, sc->dpc, ciss_dpc, sc);
	release_spinlock(&sc->lock);

	return haveWork ? B_INVOKE_SCHEDULER : B_HANDLED_INTERRUPT;
}


static status_t
ciss_setup_interrupt(struct ciss_softc* sc, const pci_info& info,
	uint32 boardFlags)
{
	sc->irq = info.u.h0.interrupt_line;
	if (sc->irq == 0xff)
		sc->irq = 0;
	sc->use_msi = false;

	// FreeBSD uses MSI(-X) with the Performant transport only: it does
	// not seem to work with Simple.
	if (sc->perf != NULL && (boardFlags & CISS_BOARD_NOMSI) == 0
		&& sc->pci->get_msi_count(sc->device) >= 1) {
		uint32 vector;
		if (sc->pci->configure_msi(sc->device, 1, &vector) == B_OK) {
			if (sc->pci->enable_msi(sc->device) == B_OK) {
				sc->irq = vector;
				sc->use_msi = true;
			} else
				sc->pci->unconfigure_msi(sc->device);
		}
	}

	if (sc->perf != NULL)
		sc->ciss_interrupt_mask = CISS_TL_PERF_INTR_OPQ | CISS_TL_PERF_INTR_MSI;
	else if ((boardFlags & CISS_BOARD_SA5) != 0)
		sc->ciss_interrupt_mask = CISS_TL_SIMPLE_INTR_OPQ_SA5;
	else if ((boardFlags & CISS_BOARD_SA5B) != 0)
		sc->ciss_interrupt_mask = CISS_TL_SIMPLE_INTR_OPQ_SA5B;
	else
		sc->ciss_interrupt_mask = ~0;

	if (sc->irq == 0) {
		ERROR("no interrupt assigned\n");
		return B_ERROR;
	}

	// Mask the adapter until the SCSI bus is set up.
	CISS_TL_SIMPLE_DISABLE_INTERRUPTS(sc);

	status_t status = install_io_interrupt_handler(sc->irq, ciss_interrupt,
		sc, 0);
	if (status != B_OK)
		return status;
	sc->handler_installed = true;
	dprintf("ciss%d: %s interrupt %" B_PRIu32 "\n", sc->unit,
		sc->use_msi ? "MSI" : "INTx", sc->irq);
	return B_OK;
}


//	#pragma mark - attach and detach


static void
ciss_free(struct ciss_softc* sc)
{
	if (sc->handler_installed) {
		CISS_TL_SIMPLE_DISABLE_INTERRUPTS(sc);
		remove_io_interrupt_handler(sc->irq, ciss_interrupt, sc);
	}
	if (sc->use_msi) {
		sc->pci->disable_msi(sc->device);
		sc->pci->unconfigure_msi(sc->device);
	}
	if (sc->dpc != NULL)
		gSCSI->free_dpc(sc->dpc);

	// A request that timed out, or is still in flight, is with the
	// adapter: keep its memory rather than let the adapter write into
	// freed pages.
	bool lost = false;
	if (sc->requests != NULL) {
		for (uint32 i = 1; i < sc->max_requests; i++) {
			if ((sc->requests[i].cr_flags
					& (CISS_REQ_LOST | CISS_REQ_BUSY)) != 0)
				lost = true;
		}
	}
	if (lost)
		ERROR("leaking the command area: the adapter still holds commands\n");
	else if (sc->dma_area >= 0)
		delete_area(sc->dma_area);

	delete[] sc->requests;
	delete[] sc->ldrives;
	if (sc->cfg_area >= 0)
		delete_area(sc->cfg_area);
	if (sc->regs_area >= 0)
		delete_area(sc->regs_area);
	delete sc;
}


static status_t
ciss_attach(device_node* node, struct ciss_softc** _sc)
{
	struct ciss_softc* sc = new(std::nothrow) ciss_softc;
	if (sc == NULL)
		return B_NO_MEMORY;
	memset(sc, 0, sizeof(*sc));
	B_INITIALIZE_SPINLOCK(&sc->lock);
	sc->node = node;
	sc->regs_area = sc->cfg_area = sc->dma_area = -1;

	uint32 id;
	if (gDeviceManager->get_attr_uint32(node, CISS_ID_ITEM, &id, false)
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
	sc->board = ciss_lookup(info.u.h0.subsystem_vendor_id,
		info.u.h0.subsystem_id);
	if (sc->board < 0) {
		delete sc;
		return B_DEVICE_NOT_FOUND;
	}
	uint32 boardFlags = kCissVendorData[sc->board].flags;

	uint16 command = sc->pci->read_pci_config(sc->device, PCI_command, 2);
	command &= ~PCI_command_int_disable;
	command |= PCI_command_master | PCI_command_memory;
	sc->pci->write_pci_config(sc->device, PCI_command, 2, command);

	status_t status = ciss_map_bars(sc, info);
	if (status == B_OK) {
		sc->max_requests = sc->cfg->max_outstanding_commands;
		if (sc->max_requests > CISS_MAX_REQUESTS)
			sc->max_requests = CISS_MAX_REQUESTS;
		if (sc->max_requests < CISS_RESERVED_REQUESTS + 2) {
			ERROR("adapter allows only %" B_PRIu32 " commands\n",
				sc->max_requests);
			status = B_NOT_SUPPORTED;
		}
	}
	if (status == B_OK) {
		sc->max_sg = ciss_sg_limit(sc->cfg->max_sg_length);
		sc->max_targets = ciss_target_limit(sc->cfg->max_logical_supported);
		status = ciss_alloc_dma(sc);
	}
	if (status == B_OK)
		status = ciss_select_transport(sc, boardFlags);
	if (status == B_OK)
		status = ciss_wait_adapter(sc);
	if (status == B_OK)
		status = ciss_setup_interrupt(sc, info, boardFlags);
	if (status == B_OK)
		status = ciss_identify_adapter(sc);
	if (status == B_OK)
		status = ciss_init_physical(sc);
	if (status == B_OK)
		status = ciss_init_logical(sc);

	if (status != B_OK) {
		ciss_free(sc);
		return status;
	}

	*_sc = sc;
	return B_OK;
}


//	#pragma mark - SIM interface


static void
ciss_set_scsi_bus(scsi_sim_cookie cookie, scsi_bus bus)
{
	struct ciss_softc* sc = (struct ciss_softc*)cookie;
	sc->bus = bus;
	if (gSCSI->alloc_dpc(&sc->dpc) != B_OK) {
		ERROR("can't allocate a DPC, the adapter stays off\n");
		return;
	}

	ciss_prepare_flush(sc);
	sc->last_heartbeat = sc->cfg->heartbeat;
	sc->running = true;
	CISS_TL_SIMPLE_ENABLE_INTERRUPTS(sc);

	if (register_kernel_daemon(ciss_check_adapter, sc, CISS_HEARTBEAT_RATE)
			!= B_OK)
		ERROR("can't watch the adapter's heartbeat\n");
}


static void
ciss_scsi_io(scsi_sim_cookie cookie, scsi_ccb* ccb)
{
	struct ciss_softc* sc = (struct ciss_softc*)cookie;

	if (!sc->running) {
		ccb->subsys_status = SCSI_NO_HBA;
		gSCSI->finished(ccb, 1);
		return;
	}

	// Volumes that don't exist or are not online: a selection timeout,
	// as FreeBSD returns.
	if (ccb->target_lun != 0 || ccb->target_id >= sc->max_targets
		|| sc->ldrives[ccb->target_id].status != CISS_LD_ONLINE) {
		ccb->subsys_status = SCSI_SEL_TIMEOUT;
		gSCSI->finished(ccb, 1);
		return;
	}

	uint32 direction = ccb->flags & SCSI_DIR_MASK;
	bool hasData = direction == SCSI_DIR_IN || direction == SCSI_DIR_OUT;
	// sg_count only counts when there is data; a cache flush has none.
	if (ccb->cdb_length > CISS_CDB_BUFFER_SIZE
		|| (hasData && ccb->data_length > 0
			&& (ccb->sg_count == 0 || ccb->sg_count > sc->max_sg))) {
		ccb->subsys_status = SCSI_REQ_INVALID;
		gSCSI->finished(ccb, 1);
		return;
	}

	struct ciss_request* cr = ciss_get_request(sc);
	if (cr == NULL) {
		gSCSI->requeue(ccb, true);
		return;
	}

	struct ciss_command* cc = cr->cr_cc;
	cr->cr_ccb = ccb;
	cc->header.address = sc->ldrives[ccb->target_id].address;
	cc->cdb.cdb_length = ccb->cdb_length;
	cc->cdb.type = CISS_CDB_TYPE_COMMAND;
	cc->cdb.attribute = CISS_CDB_ATTRIBUTE_SIMPLE;
	memcpy(cc->cdb.cdb, ccb->cdb, ccb->cdb_length);

	// The CCB's timeout is in seconds, as scsi_periph sets it; one more,
	// as FreeBSD rounds up.
	bigtime_t seconds = ccb->timeout > 0 ? ccb->timeout + 1 : 60;
	cc->cdb.timeout = seconds > 0xffff ? 0xffff : (uint16)seconds;

	uint32 count = 0;
	if (gKernelShutdown && ccb->cdb[0] == SCSI_OP_SYNCHRONIZE_CACHE) {
		// Drivers are not told about a shutdown, but the file systems flush
		// their disks then. Have the adapter write its whole cache to the
		// drives, as FreeBSD's ciss_shutdown() does.
		memset(&cc->header.address, 0, sizeof(cc->header.address));
		memset(cc->cdb.cdb, 0, sizeof(cc->cdb.cdb));
		ciss_build_bmic((struct ciss_bmic_cdb*)cc->cdb.cdb,
			CISS_BMIC_FLUSH_CACHE, 0, sizeof(struct ciss_bmic_flush_cache),
			true);
		cc->cdb.cdb_length = sizeof(struct ciss_bmic_cdb);
		cc->cdb.direction = CISS_CDB_DIRECTION_WRITE;
		cc->sg[0].address = sc->buffer_phys;
		cc->sg[0].length = sizeof(struct ciss_bmic_flush_cache);
		cc->sg[0].extension = 0;
		count = 1;
	} else if (hasData && ccb->data_length > 0) {
		cc->cdb.direction = direction == SCSI_DIR_OUT
			? CISS_CDB_DIRECTION_WRITE : CISS_CDB_DIRECTION_READ;
		for (; count < ccb->sg_count; count++) {
			const physical_entry& entry = ccb->sg_list[count];
			if ((uint64)entry.size > 0xffffffffULL) {
				ciss_release_request(cr);
				ccb->subsys_status = SCSI_REQ_INVALID;
				gSCSI->finished(ccb, 1);
				return;
			}
			cc->sg[count].address = entry.address;
			cc->sg[count].length = (uint32)entry.size;
			cc->sg[count].extension = 0;
		}
	} else
		cc->cdb.direction = CISS_CDB_DIRECTION_NONE;
	ciss_set_sg(cr, count);

	// Under the lock, so that no request goes to an adapter given up on.
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	bool running = sc->running;
	if (running) {
		sc->outstanding++;
		ciss_post(cr);
	}
	release_spinlock(&sc->lock);
	restore_interrupts(state);

	if (!running) {
		ciss_release_request(cr);
		ccb->subsys_status = SCSI_NO_HBA;
		gSCSI->finished(ccb, 1);
	}
}


static uchar
ciss_abort(scsi_sim_cookie cookie, scsi_ccb* ccb)
{
	// FreeBSD has no working abort either (ciss_abort_request is #if 0).
	return SCSI_UA_ABORT;
}


static uchar
ciss_reset_device(scsi_sim_cookie cookie, uchar targetID, uchar targetLUN)
{
	return SCSI_REQ_CMP;
}


static uchar
ciss_term_io(scsi_sim_cookie cookie, scsi_ccb* ccb)
{
	return SCSI_UA_TERMIO;
}


static uchar
ciss_path_inquiry(scsi_sim_cookie cookie, scsi_path_inquiry* info)
{
	struct ciss_softc* sc = (struct ciss_softc*)cookie;
	if (sc->bus == NULL)
		return SCSI_NO_HBA;

	memset(info, 0, sizeof(*info));
	info->version_num = 1;
	info->hba_inquiry = SCSI_PI_TAG_ABLE;
	info->initiator_id = sc->max_targets;
	info->hba_queue_size = sc->max_requests - 1 - CISS_RESERVED_REQUESTS;
	strlcpy(info->sim_vid, "RenkuOS", SCSI_SIM_ID);
	strlcpy(info->hba_vid, "CISS", SCSI_HBA_ID);
	strlcpy(info->sim_version, "1.0", SCSI_VERS);
	strlcpy(info->hba_version, "1.0", SCSI_VERS);
	strlcpy(info->controller_family, "Smart Array", SCSI_FAM_ID);
	strlcpy(info->controller_type, kCissVendorData[sc->board].desc,
		SCSI_TYPE_ID);
	return SCSI_REQ_CMP;
}


static uchar
ciss_scan_bus(scsi_sim_cookie cookie)
{
	return SCSI_REQ_CMP;
}


static uchar
ciss_reset_bus(scsi_sim_cookie cookie)
{
	return SCSI_REQ_CMP;
}


static void
ciss_get_restrictions(scsi_sim_cookie cookie, uchar targetID, bool* isATAPI,
	bool* noAutoSense, uint32* maxBlocks)
{
	*isATAPI = false;
	*noAutoSense = false;
	// No limit of its own: the bus manager takes the smaller of this and
	// the SIM node's B_DMA_MAX_TRANSFER_BLOCKS, so 0 would remove both.
	*maxBlocks = ~(uint32)0;
}


static status_t
ciss_ioctl(scsi_sim_cookie cookie, uint8 targetID, uint32 op, void* buffer,
	size_t length)
{
	return B_DEV_INVALID_IOCTL;
}


static status_t
ciss_sim_init_bus(device_node* node, void** _cookie)
{
	struct ciss_softc* sc;
	status_t status = ciss_attach(node, &sc);
	if (status != B_OK)
		return status;

	*_cookie = sc;
	return B_OK;
}


static void
ciss_sim_uninit_bus(void* cookie)
{
	struct ciss_softc* sc = (struct ciss_softc*)cookie;

	// Waits for a running check.
	unregister_kernel_daemon(ciss_check_adapter, sc);

	// Stop taking completions in the DPC, then flush the adapter's cache
	// by polling, with its interrupts masked.
	cpu_status state = disable_interrupts();
	acquire_spinlock(&sc->lock);
	sc->running = false;
	release_spinlock(&sc->lock);
	restore_interrupts(state);
	CISS_TL_SIMPLE_DISABLE_INTERRUPTS(sc);
	if (!sc->failed)
		ciss_flush_adapter(sc);

	ciss_free(sc);
}


//	#pragma mark - device module


/*!	Reads the limits the SCSI bus manager needs before the SIM attaches,
	from the adapter's config table.
*/
static status_t
ciss_read_limits(pci_device_module_info* pci, pci_device* device,
	uint32* _maxSG, uint32* _maxTargets)
{
	pci_info info;
	pci->get_pci_info(device, &info);

	struct ciss_softc sc;
	memset(&sc, 0, sizeof(sc));
	sc.regs_area = sc.cfg_area = -1;

	uint16 command = pci->read_pci_config(device, PCI_command, 2);
	if ((command & PCI_command_memory) == 0) {
		pci->write_pci_config(device, PCI_command, 2,
			command | PCI_command_memory);
	}

	status_t status = ciss_map_bars(&sc, info);
	if (status == B_OK) {
		*_maxSG = ciss_sg_limit(sc.cfg->max_sg_length);
		*_maxTargets = ciss_target_limit(sc.cfg->max_logical_supported);
	}

	if (sc.cfg_area >= 0)
		delete_area(sc.cfg_area);
	if (sc.regs_area >= 0)
		delete_area(sc.regs_area);
	return status;
}


static float
ciss_supports_device(device_node* parent)
{
	const char* bus;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "pci") != 0)
		return 0.0f;

	pci_device_module_info* pci;
	pci_device* device;
	if (gDeviceManager->get_driver(parent, (driver_module_info**)&pci,
			(void**)&device) != B_OK)
		return 0.0f;

	pci_info info;
	pci->get_pci_info(device, &info);
	// Matching goes by subsystem IDs, as in FreeBSD: also require a mass
	// storage controller, so that no other function with a listed
	// subsystem ID is claimed.
	if (info.class_base != PCI_mass_storage
		|| ciss_lookup(info.u.h0.subsystem_vendor_id, info.u.h0.subsystem_id)
			< 0)
		return 0.0f;

	TRACE("found %s\n", kCissVendorData[ciss_lookup(
		info.u.h0.subsystem_vendor_id, info.u.h0.subsystem_id)].desc);
	return 0.8f;
}


static status_t
ciss_register_device(device_node* parent)
{
	pci_device_module_info* pci;
	pci_device* device;
	gDeviceManager->get_driver(parent, (driver_module_info**)&pci,
		(void**)&device);

	uint32 maxSG, maxTargets;
	status_t status = ciss_read_limits(pci, device, &maxSG, &maxTargets);
	if (status != B_OK)
		return status;

	device_attr attrs[] = {
		{ SCSI_DEVICE_MAX_TARGET_COUNT, B_UINT32_TYPE,
			{ .ui32 = maxTargets + 1 }},
		{ SCSI_DEVICE_MAX_LUN_COUNT, B_UINT32_TYPE, { .ui32 = 1 }},
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = CISS_PRETTY_NAME }},

		// DMA properties: 64-bit scatter/gather entries, any alignment.
		{ B_DMA_MAX_SEGMENT_COUNT, B_UINT32_TYPE, { .ui32 = maxSG }},
		{ NULL }
	};

	return gDeviceManager->register_node(parent, CISS_DEVICE_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
ciss_init_driver(device_node* node, void** _cookie)
{
	*_cookie = node;
	return B_OK;
}


static status_t
ciss_register_child_devices(void* cookie)
{
	device_node* node = (device_node*)cookie;
	device_node* parent = gDeviceManager->get_parent_node(node);
	pci_device_module_info* pci;
	pci_device* device;
	gDeviceManager->get_driver(parent, (driver_module_info**)&pci,
		(void**)&device);
	gDeviceManager->put_node(parent);

	uint32 maxSG, maxTargets;
	status_t status = ciss_read_limits(pci, device, &maxSG, &maxTargets);
	if (status != B_OK)
		return status;

	// FreeBSD's maxio: one page less than the list, for a partial page.
	uint32 maxBlocks = (maxSG - 1) * B_PAGE_SIZE / 512;

	int32 id = gDeviceManager->create_id(CISS_ID_GENERATOR);
	if (id < 0)
		return id;

	device_attr attrs[] = {
		{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
			{ .string = SCSI_FOR_SIM_MODULE_NAME }},
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE, { .string = CISS_PRETTY_NAME }},
		{ SCSI_DESCRIPTION_CONTROLLER_NAME, B_STRING_TYPE,
			{ .string = CISS_DEVICE_MODULE_NAME }},
		{ B_DMA_MAX_TRANSFER_BLOCKS, B_UINT32_TYPE, { .ui32 = maxBlocks }},
		{ CISS_ID_ITEM, B_UINT32_TYPE, { .ui32 = (uint32)id }},
		{ NULL }
	};

	status = gDeviceManager->register_node(node, CISS_SIM_MODULE_NAME, attrs,
		NULL, NULL);
	if (status < B_OK)
		gDeviceManager->free_id(CISS_ID_GENERATOR, id);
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


static scsi_sim_interface sCissSimInterface = {
	{
		{
			CISS_SIM_MODULE_NAME,
			0,
			std_ops
		},
		NULL,	// supported devices
		NULL,	// register node
		ciss_sim_init_bus,
		ciss_sim_uninit_bus,
		NULL,	// register child devices
		NULL,	// rescan
		NULL	// bus_removed
	},
	ciss_set_scsi_bus,
	ciss_scsi_io,
	ciss_abort,
	ciss_reset_device,
	ciss_term_io,
	ciss_path_inquiry,
	ciss_scan_bus,
	ciss_reset_bus,
	ciss_get_restrictions,
	ciss_ioctl
};


static driver_module_info sCissDevice = {
	{
		CISS_DEVICE_MODULE_NAME,
		0,
		std_ops
	},
	ciss_supports_device,
	ciss_register_device,
	ciss_init_driver,
	NULL,	// uninit_driver
	ciss_register_child_devices,
	NULL,	// rescan
	NULL,	// device_removed
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{ SCSI_FOR_SIM_MODULE_NAME, (module_info**)&gSCSI },
	{}
};


module_info* modules[] = {
	(module_info*)&sCissDevice,
	(module_info*)&sCissSimInterface,
	NULL
};
