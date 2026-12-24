/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 *
 * Parts are ported from Linux, which carries this notice:
 *
 * Copyright 2014 Advanced Micro Devices, Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 */


// The interrupt handler ring of a Stoney APU, following Linux's cz_ih.c
// (MIT, Advanced Micro Devices, Inc.): the ring setup of cz_ih_irq_init(),
// the overflow handling of cz_ih_get_wptr(), the vector layout of
// cz_ih_decode_iv(), and the walk of amdgpu_ih_process(). Two differences:
// the ring and the write-back live in the carve-out ("VRAM") instead of
// GTT, so the IH's requests are non-snooped (IH_REQ_NONSNOOP_EN, as
// cz_ih.c's comment says for VRAM), and the CPU reads them through the BAR,
// so the handler invalidates the HDP read cache first.
//
// Haiku's interrupt semantics (src/system/kernel/interrupts.cpp,
// arch/x86/arch_int.cpp): an MSI vector is edge triggered and ours alone;
// io_interrupt_handler() calls every handler on it and reduces the result to
// handled/unhandled. The legacy line is level triggered and may be shared:
// handlers run until one returns something other than
// B_UNHANDLED_INTERRUPT, so we must return that when the ring is idle. On
// x86 neither path looks at B_INVOKE_SCHEDULER: a thread woken by the hook
// sets the CPU's invoke_scheduler flag itself, and x86_hardware_interrupt()
// reschedules on that. We still return B_INVOKE_SCHEDULER after calling the
// hook, as the API asks.
//
// Ported-from: Linux v6.12 drivers/gpu/drm/amd/amdgpu/cz_ih.c
// Ported-from-license: MIT


#include "IhRing.h"

#include <string.h>

#include <KernelExport.h>

#include "Gmc.h"
#include "RingInternal.h"

#include "bif_5_0_d.h"
#include "gmc_8_1_d.h"
#include "oss_3_0_d.h"


// gfx8/amd has oss_3_0_d.h (Tonga), whose IH register offsets are the same
// as those of oss_3_0_1_d.h (Carrizo/Stoney, which cz_ih.c uses), and
// bif_5_0_d.h, whose INTERRUPT_CNTL/2 offsets match bif_5_1_d.h. The fields
// differ between OSS 3.0 and 3.0.1 (IH_CNTL holds ENABLE_INTR, RPTR_REARM and
// MC_VMID on 3.0.1, IH_RB_CNTL on 3.0), so they are defined here.

// Linux v6.12 include/asic_reg/oss/oss_3_0_1_sh_mask.h
#define IH_RB_CNTL__RB_ENABLE_MASK				0x1
#define IH_RB_CNTL__RB_SIZE__SHIFT				0x1
#define IH_RB_CNTL__WPTR_WRITEBACK_ENABLE_MASK	0x100
#define IH_RB_CNTL__WPTR_OVERFLOW_ENABLE_MASK	0x10000
#define IH_RB_CNTL__WPTR_OVERFLOW_CLEAR_MASK	0x80000000
#define IH_RB_WPTR__RB_OVERFLOW_MASK			0x1
#define IH_RB_WPTR__OFFSET_MASK					0x3fffc
#define IH_CNTL__ENABLE_INTR_MASK				0x1
#define IH_CNTL__RPTR_REARM_MASK				0x10
#define IH_CNTL__MC_VMID_MASK					0x1e000000

// Linux v6.12 include/asic_reg/bif/bif_5_1_sh_mask.h
#define INTERRUPT_CNTL__IH_DUMMY_RD_OVERRIDE_MASK	0x1
#define INTERRUPT_CNTL__IH_REQ_NONSNOOP_EN_MASK		0x8

// Linux v6.12 include/ivsrcid/ivsrcid_vislands30.h
#define VISLANDS30_IV_SRCID_GFX_PAGE_INV_FAULT	146
#define VISLANDS30_IV_SRCID_GFX_MEM_PROT_FAULT	147
#define VISLANDS30_IV_SRCID_CP_END_OF_PIPE		181
#define VISLANDS30_IV_SRCID_CP_PRIV_REG_FAULT	184
#define VISLANDS30_IV_SRCID_CP_PRIV_INSTR_FAULT	185


namespace gfx8 {


static const uint32 kRingSize = 64 * 1024;		// as cz_ih_sw_init()
static const uint32 kPtrMask = kRingSize - 1;
static const uint32 kEntrySize = 16;
static const uint32 kRbSize = 14;				// order_base_2(kRingSize / 4)


IhRing::IhRing(Gpu& gpu)
	:
	fGpu(gpu),
	fRing(NULL),
	fWriteBack(NULL),
	fWriteBackGpu(0),
	fDummyArea(-1),
	fDummyPage(0),
	fPci(NULL),
	fPciModule(NULL),
	fVector(-1),
	fMsi(false),
	fRptr(0),
	fEopSeen(false),
	fFaultSeen(false),
	fEopHook(NULL),
	fEopCookie(NULL),
	fFaultHook(NULL),
	fFaultCookie(NULL)
{
	fMemory.cpu = NULL;
	fMemory.gpu = 0;
	fMemory.size = 0;
	memset(&fStats, 0, sizeof(fStats));
}


IhRing::~IhRing()
{
	Stop();
	// The ring memory belongs to the engine for the rest of the boot; the
	// dummy page is only read while the IH runs.
	if (fDummyArea >= 0)
		delete_area(fDummyArea);
}


status_t
IhRing::Init()
{
	if (fVector >= 0)
		return B_BUSY;

	if (fRing == NULL) {
		// The ring, then the write-back dword at the next 256 bytes.
		status_t status = fGpu.Allocate(kRingSize + 256, fMemory);
		if (status != B_OK)
			return status;
		fRing = (volatile uint32*)fMemory.cpu;
		fWriteBack = (volatile uint32*)((uint8*)fMemory.cpu + kRingSize);
		fWriteBackGpu = fMemory.gpu + kRingSize;
	}

	if (fDummyArea < 0) {
		// adev->dummy_page_addr: a system page the IH reads before raising
		// the legacy line, to flush its writes. Below 4 GB, so that its
		// address >> 8 fits INTERRUPT_CNTL2.
		void* address;
		area_id area = create_area("radeon_hd ih dummy page", &address,
			B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE, B_32_BIT_CONTIGUOUS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
		if (area < 0)
			return area;
		physical_entry entry;
		status_t status = get_memory_map(address, B_PAGE_SIZE, &entry, 1);
		if (status != B_OK) {
			delete_area(area);
			return status;
		}
		memset(address, 0, B_PAGE_SIZE);
		fDummyArea = area;
		fDummyPage = entry.address;
	}

	// cz_ih_irq_init(), up to cz_ih_enable_interrupts().
	_Disable();
	_ResetPointers();

	fGpu.Write(mmINTERRUPT_CNTL2, (uint32)(fDummyPage >> 8));
	uint32 interruptCntl = fGpu.Read(mmINTERRUPT_CNTL);
	// Dummy read disabled with MSI, enabled without.
	interruptCntl &= ~INTERRUPT_CNTL__IH_DUMMY_RD_OVERRIDE_MASK;
	// Linux keeps the ring in (snooped) GTT and clears this; ours is VRAM.
	interruptCntl |= INTERRUPT_CNTL__IH_REQ_NONSNOOP_EN_MASK;
	fGpu.Write(mmINTERRUPT_CNTL, interruptCntl);

	// [39:8] of the ring's 40-bit address
	fGpu.Write(mmIH_RB_BASE, (uint32)(fMemory.gpu >> 8));

	uint32 rbCntl = IH_RB_CNTL__WPTR_OVERFLOW_ENABLE_MASK
		| IH_RB_CNTL__WPTR_OVERFLOW_CLEAR_MASK
		| (kRbSize << IH_RB_CNTL__RB_SIZE__SHIFT)
		| IH_RB_CNTL__WPTR_WRITEBACK_ENABLE_MASK;
	fGpu.Write(mmIH_RB_WPTR_ADDR_LO, (uint32)fWriteBackGpu);
	fGpu.Write(mmIH_RB_WPTR_ADDR_HI, (uint32)(fWriteBackGpu >> 32) & 0xff);
	fGpu.Write(mmIH_RB_CNTL, rbCntl);

	fGpu.Write(mmIH_RB_RPTR, 0);
	fGpu.Write(mmIH_RB_WPTR, 0);

	// MC_VMID 0; RPTR_REARM is set by Start() once it knows about MSI.
	fGpu.Modify(mmIH_CNTL, IH_CNTL__MC_VMID_MASK | IH_CNTL__RPTR_REARM_MASK,
		0);

	Log("ih: ring at %#" B_PRIx64 ", write-back at %#" B_PRIx64
		", dummy page at %#" B_PRIxPHYSADDR, fMemory.gpu, fWriteBackGpu,
		fDummyPage);
	return B_OK;
}


status_t
IhRing::Start(pci_info* pci, pci_module_info* pciModule)
{
	if (fVector >= 0)
		return B_OK;
	if (fRing == NULL || fDummyArea < 0 || pci == NULL || pciModule == NULL)
		return B_NO_INIT;

	fPci = pci;
	fPciModule = pciModule;
	fMsi = false;

	status_t status = B_ERROR;
	if (pciModule->get_msi_count(pci->bus, pci->device, pci->function) >= 1) {
		uint32 vector;
		if (pciModule->configure_msi(pci->bus, pci->device, pci->function, 1,
				&vector) == B_OK) {
			if (pciModule->enable_msi(pci->bus, pci->device, pci->function)
					== B_OK) {
				status = install_io_interrupt_handler(vector, &_Interrupt,
					this, 0);
				if (status == B_OK) {
					fVector = vector;
					fMsi = true;
				} else {
					pciModule->disable_msi(pci->bus, pci->device,
						pci->function);
				}
			}
			if (!fMsi)
				pciModule->unconfigure_msi(pci->bus, pci->device,
					pci->function);
		}
	}

	// pci_set_master(): MSI messages and the dummy read are bus master
	// writes and reads. Read after enable_msi(), which sets the INTx
	// disable bit.
	uint16 command = pciModule->read_pci_config(pci->bus, pci->device,
		pci->function, PCI_command, 2);

	if (!fMsi) {
		uint8 line = pci->u.h0.interrupt_line;
		if (pci->u.h0.interrupt_pin == 0 || line == 0 || line == 0xff) {
			Log("ih: no MSI and no interrupt line");
			return B_NOT_SUPPORTED;
		}
		status = install_io_interrupt_handler(line, &_Interrupt, this, 0);
		if (status != B_OK) {
			Log("ih: installing the handler on line %u failed: %s", line,
				strerror(status));
			return status;
		}
		fVector = line;
		command &= ~PCI_command_int_disable;
	}

	command |= PCI_command_master;
	pciModule->write_pci_config(pci->bus, pci->device, pci->function,
		PCI_command, 2, command);

	fStats.msi = fMsi;

	// With MSI, the IH re-raises the interrupt when the rptr we write is
	// behind the wptr, so vectors left over by the handler are not lost.
	fGpu.Modify(mmIH_CNTL, IH_CNTL__RPTR_REARM_MASK,
		fMsi ? IH_CNTL__RPTR_REARM_MASK : 0);

	// cz_ih_enable_interrupts()
	fGpu.Modify(mmIH_CNTL, IH_CNTL__ENABLE_INTR_MASK,
		IH_CNTL__ENABLE_INTR_MASK);
	fGpu.Modify(mmIH_RB_CNTL, IH_RB_CNTL__RB_ENABLE_MASK,
		IH_RB_CNTL__RB_ENABLE_MASK);

	Log("ih: enabled on %s %" B_PRId32, fMsi ? "MSI vector" : "line",
		fVector);
	return B_OK;
}


void
IhRing::Stop()
{
	if (fVector < 0)
		return;

	_Disable();
	// cz_ih_irq_disable(): let a vector in flight arrive.
	snooze(1000);

	if (fMsi)
		fPciModule->disable_msi(fPci->bus, fPci->device, fPci->function);
	// Waits for a handler running on another CPU (it holds the vector's
	// lock).
	remove_io_interrupt_handler(fVector, &_Interrupt, this);
	if (fMsi)
		fPciModule->unconfigure_msi(fPci->bus, fPci->device, fPci->function);
	// A handler clearing an overflow may have written RB_ENABLE back.
	_Disable();
	fVector = -1;
	fMsi = false;

	_ResetPointers();
}


void
IhRing::SetEopHook(EopHook hook, void* cookie)
{
	fEopHook = hook;
	fEopCookie = cookie;
}


void
IhRing::SetFaultHook(FaultHook hook, void* cookie)
{
	fFaultHook = hook;
	fFaultCookie = cookie;
}


void
IhRing::GetStats(Stats& stats) const
{
	stats = fStats;
}


/*static*/ int32
IhRing::_Interrupt(void* data)
{
	return ((IhRing*)data)->_Handle();
}


int32
IhRing::_Handle()
{
	// The write-back and the ring are VRAM read through the BAR.
	invalidate_hdp(fGpu);
	uint32 wptr = _Wptr(*fWriteBack);
	if (wptr == fRptr) {
		// The write-back is in the carve-out, written over the GPU's memory
		// path, so an MSI (a PCIe write) can overtake it: check the register
		// too. On a shared line, nothing new there means it was not us.
		wptr = _Wptr(fGpu.Read(mmIH_RB_WPTR));
		if (wptr == fRptr)
			return fMsi ? B_HANDLED_INTERRUPT : B_UNHANDLED_INTERRUPT;
	}
	// The entries must not be read before the wptr that says they are
	// valid (amdgpu_ih_process()'s rmb(); the BAR is write-combining).
	memory_read_barrier();

	fStats.interrupts++;
	fEopSeen = false;
	fFaultSeen = false;

	// amdgpu_ih_process(), bounded to one ring's worth of vectors; with MSI
	// RPTR_REARM brings us back for the rest, the legacy line stays
	// asserted.
	uint32 budget = kRingSize / kEntrySize;
	while (wptr != fRptr && budget > 0) {
		while (fRptr != wptr && budget > 0) {
			_Decode();
			budget--;
		}
		fGpu.Write(mmIH_RB_RPTR, fRptr);

		// Make sure the wptr has not moved while we walked.
		invalidate_hdp(fGpu);
		wptr = _Wptr(*fWriteBack);
		memory_read_barrier();
	}

	return fEopSeen ? B_INVOKE_SCHEDULER : B_HANDLED_INTERRUPT;
}


// cz_ih_get_wptr(): returns the wptr (in bytes) from a raw IH_RB_WPTR value.
// On an overflow, the IH has overwritten vectors we had not read: continue
// from the oldest one left (wptr + 16) and clear the overflow flag.
uint32
IhRing::_Wptr(uint32 wptr)
{
	if ((wptr & IH_RB_WPTR__RB_OVERFLOW_MASK) != 0) {
		// Double check that the overflow wasn't already cleared.
		wptr = fGpu.Read(mmIH_RB_WPTR);
		if ((wptr & IH_RB_WPTR__RB_OVERFLOW_MASK) != 0) {
			wptr &= ~IH_RB_WPTR__RB_OVERFLOW_MASK;
			fStats.overflows++;
			fRptr = (wptr + kEntrySize) & kPtrMask;

			uint32 rbCntl = fGpu.Read(mmIH_RB_CNTL);
			fGpu.Write(mmIH_RB_CNTL,
				rbCntl | IH_RB_CNTL__WPTR_OVERFLOW_CLEAR_MASK);
			// Unset it right away so new overflows are seen.
			fGpu.Write(mmIH_RB_CNTL,
				rbCntl & ~IH_RB_CNTL__WPTR_OVERFLOW_CLEAR_MASK);
		}
	}
	return wptr & IH_RB_WPTR__OFFSET_MASK & kPtrMask;
}


// cz_ih_decode_iv() and the dispatch to the GFX and GMC handlers.
void
IhRing::_Decode()
{
	volatile uint32* entry = fRing + fRptr / 4;
	uint32 dw0 = entry[0];
	uint32 dw1 = entry[1];
	uint32 dw2 = entry[2];
	fRptr = (fRptr + kEntrySize) & kPtrMask;
	fStats.entries++;

	uint32 srcId = dw0 & 0xff;
	uint32 srcData = dw1 & 0xfffffff;
	uint32 ringId = dw2 & 0xff;
	uint32 vmid = (dw2 >> 8) & 0xff;
		// pasid = dw2 >> 16, unused without per-process VMs

	switch (srcId) {
		case VISLANDS30_IV_SRCID_CP_END_OF_PIPE:
			// gfx_v8_0_eop_irq(): me 0 is the gfx ring, me 1 and 2 compute.
			if ((ringId & 0x0c) != 0) {
				fStats.unknown++;
				fStats.lastUnknownSource = srcId;
				fStats.lastUnknownSrcData = srcData;
				break;
			}
			fStats.eop++;
			if (fEopHook != NULL) {
				fEopHook(fEopCookie);
				fEopSeen = true;
			}
			break;

		case VISLANDS30_IV_SRCID_GFX_PAGE_INV_FAULT:
		case VISLANDS30_IV_SRCID_GFX_MEM_PROT_FAULT:
		{
			// gmc_v8_0_process_interrupt(): read the fault, then reset its
			// address and status. The handler is the only owner of these
			// registers. Once per pass: the registers hold one fault, and
			// a fault storm costs the rest of the pass only a count.
			fStats.vmFaults++;
			if (fFaultSeen)
				break;
			fFaultSeen = true;

			uint32 addr = fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_ADDR);
			uint32 status = fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_STATUS);
			uint32 client
				= fGpu.Read(mmVM_CONTEXT1_PROTECTION_FAULT_MCCLIENT);
			// Plain writes of known values (Gmc::Init() programs kCntl2):
			// pulse the clear, then back, so the next fault is recorded.
			fGpu.Write(mmVM_CONTEXT1_CNTL2,
				Gmc::kCntl2 | Gmc::kCntl2ClearFault);
			fGpu.Write(mmVM_CONTEXT1_CNTL2, Gmc::kCntl2);

			// Linux skips a vector whose registers were already clear.
			if (addr == 0 && status == 0)
				break;
			fStats.lastFaultAddr = addr;
			fStats.lastFaultStatus = status;
			fStats.lastFaultMcClient = client;
			fStats.lastFaultSource = srcId;
			fStats.lastFaultSrcData = srcData;
			fStats.lastFaultVmid = vmid;
			break;
		}

		case VISLANDS30_IV_SRCID_CP_PRIV_REG_FAULT:
		case VISLANDS30_IV_SRCID_CP_PRIV_INSTR_FAULT:
			// gfx_v8_0_priv_reg_irq()/_priv_inst_irq(): Linux logs and
			// treats it as a hang of the ring at once (drm_sched_fault());
			// the hook only flags it, a waiter recovers.
			if (srcId == VISLANDS30_IV_SRCID_CP_PRIV_REG_FAULT)
				fStats.privRegFaults++;
			else
				fStats.privInstrFaults++;
			fStats.lastPrivSource = srcId;
			fStats.lastPrivSrcData = srcData;
			fStats.lastPrivRingId = ringId;
			if (fFaultHook != NULL)
				fFaultHook(fFaultCookie, srcId);
			break;

		default:
			fStats.unknown++;
			fStats.lastUnknownSource = srcId;
			fStats.lastUnknownSrcData = srcData;
			break;
	}
}


// cz_ih_disable_interrupts(), without the pointer reset.
void
IhRing::_Disable()
{
	fGpu.Modify(mmIH_RB_CNTL, IH_RB_CNTL__RB_ENABLE_MASK, 0);
	fGpu.Modify(mmIH_CNTL, IH_CNTL__ENABLE_INTR_MASK, 0);
}


// The rest of cz_ih_disable_interrupts(), plus the write-back: the IH does
// not write it back when the wptr is reset, and a stale value would make
// the handler walk old vectors after the next Start().
void
IhRing::_ResetPointers()
{
	fGpu.Write(mmIH_RB_RPTR, 0);
	fGpu.Write(mmIH_RB_WPTR, 0);
	fRptr = 0;
	if (fWriteBack != NULL) {
		*fWriteBack = 0;
		flush_hdp(fGpu);
	}
}


}	// namespace gfx8
