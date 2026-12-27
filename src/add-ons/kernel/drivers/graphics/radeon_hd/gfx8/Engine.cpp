/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "Engine.h"

#include <new>
#include <string.h>

#if defined(__i386__) || defined(__x86_64__)
#	include <arch/x86/arch_cpuasm.h>
#endif
#include <util/AutoLock.h>

#include "RingInternal.h"

#include "gfx_8_0_d.h"
#include "gmc_8_1_d.h"
#include "vid.h"


// From Linux's gmc/gmc_8_1_sh_mask.h.
#ifndef VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID_MASK
#	define VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID_MASK	0x1e000000
#	define VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID__SHIFT	25
#endif


namespace gfx8 {


static const bigtime_t kIrqFenceTimeout = 1000000;
static const bigtime_t kIrqTestDeadline = 20000000;	// 20 s

// The VM test: VM context 1, the address space size of every context
// (Gmc's range is shared), three mapped pages.
static const uint32 kTestVmid = 1;
static const uint64 kTestVaVram = 0x100000;
static const uint64 kTestVaSystem = 0x200000;
static const uint64 kTestVaIb = 0x300000;
static const uint64 kTestVaUnmapped = 0x900000;
static const uint64 kTestVaUnmapped2 = 0xa00000;
static const uint32 kTestWriteOffset = 0x100;		// bytes into a page
static const uint32 kTestBackground = 0x22222222;
static const uint32 kTestVramValue = 0x7e570001;
static const uint32 kTestSystemValue = 0x7e570002;
static const uint32 kTestFaultValue = 0xbad0f001;
// Dword offsets of the two IBs in the IB page.
static const uint32 kTestIbMapped = 0;
static const uint32 kTestIbFault = 256;
static const uint32 kTestIbFault2 = 512;
// How long a fault's interrupt may trail the fence after it.
static const bigtime_t kFaultInterruptWait = 100000;

// CopyTest(): what one DMA_DATA moves at most. The packet's BYTE_COUNT has
// 21 bits on GFX8 (Linux's and Mesa's CP DMA limit is 2 MB - 1 bytes);
// 1 MB pieces stay well below it.
static const uint64 kCopyPiece = 1024 * 1024;
static const uint32 kDmaDataDwords = 7;
// The largest copy IB, padded to 8 dwords; it must fit the IB page.
static const uint32 kCopyIbDwords
	= (uint32)((Engine::kCopyTestMaxSize / kCopyPiece) * kDmaDataDwords + 8);


const uint64 Engine::kClientVaStart;
const uint64 Engine::kKernelVaSize;
const uint64 Engine::kClientVaEnd;
const uint64 Engine::kKernelVa;
const uint64 Engine::kFenceIbVa;
const uint64 Engine::kCopyTestMaxSize;
const bigtime_t Engine::kWaitSlice;
const bigtime_t Engine::kHangTimeout;

// Soft recovery: how long the SQ is asked to kill the guilty waves
// (amdgpu_ring_soft_recovery()).
static const bigtime_t kSoftRecoveryTime = 10000;

static_assert(kCopyIbDwords <= B_PAGE_SIZE / 4,
	"the largest copy IB fits the IB page");


static uint32
write_data(uint32* packets, uint32 count, uint64 address, uint32 value)
{
	packets[count++] = PACKET3(PACKET3_WRITE_DATA, 3);
	packets[count++] = WRITE_DATA_DST_SEL(5) | WR_CONFIRM;
	packets[count++] = (uint32)address;
	packets[count++] = (uint32)(address >> 32);
	packets[count++] = value;
	return count;
}


// Checks that exactly the dword at kTestWriteOffset of a page changed to
// `want`.
static bool
check_test_page(const char* name, volatile uint32* page, uint32 want)
{
	uint32 bad = 0;
	for (uint32 i = 0; i < B_PAGE_SIZE / 4; i++) {
		uint32 expected = i == kTestWriteOffset / 4 ? want : kTestBackground;
		if (page[i] != expected) {
			if (bad++ < 4) {
				Log("engine: vm test: %s: dword %" B_PRIu32 " is 0x%08"
					B_PRIx32 ", want 0x%08" B_PRIx32, name, i, page[i],
					expected);
			}
		}
	}
	Log("engine: vm test: %s: 0x%08" B_PRIx32 " at +%#" B_PRIx32 " (want "
		"0x%08" B_PRIx32 ")%s", name, page[kTestWriteOffset / 4],
		kTestWriteOffset, want, bad == 0 ? ", rest unchanged" : "");
	return bad == 0;
}


static uint32
fault_vmid(uint32 status)
{
	return (status & VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID_MASK)
		>> VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID__SHIFT;
}


Engine::Engine(volatile uint32* registers, uint8* frameBuffer,
	uint64 vramStart, uint64 vramSize, uint64 regionOffset, uint64 regionSize,
	pci_info* pci, pci_module_info* pciModule)
	:
	fGpu(registers, frameBuffer, vramStart, regionOffset, regionSize),
	fFences(fGpu),
	fIh(fGpu),
	fVramSize(vramSize),
	fGmc(fGpu),
	fVmAllocator(fGpu),
	fTestVm(NULL),
	fTestVmStatus(1),
	fClientVmids(0),
	fFlushTimeouts(0),
	fTestSystemArea(-1),
	fTestSystem(NULL),
	fTestSystemPhys(0),
	fPci(pci),
	fPciModule(pciModule),
	fSubmissionNext(0),
	fProgressSequence(0),
	fProgressTime(0),
	fPrivFault(0),
	fPrivFaultSequence(0),
	fGuiltyVmids(0),
	fResetCount(0),
	fRunning(false),
	fDead(false),
	fIhRunning(false),
	fGmcReady(false)
{
	memset(&fSmu, 0, sizeof(fSmu));
	memset(&fRing, 0, sizeof(fRing));
	memset(&fTestVram, 0, sizeof(fTestVram));
	memset(&fTestIb, 0, sizeof(fTestIb));
	memset(&fCopyIb, 0, sizeof(fCopyIb));
	memset(fFencePages, 0, sizeof(fFencePages));
	memset(&fConfig, 0, sizeof(fConfig));
	memset(fSubmissions, 0, sizeof(fSubmissions));
	recursive_lock_init(&fLock, "radeon_hd gfx engine");
	B_INITIALIZE_SPINLOCK(&fClockLock);

	// After a reset (build 16 rebooted during a VM fault test): AMD's
	// northbridge machine-check bank 4 keeps the cause and address of a
	// sync flood or MCE across a warm reset. Read-only; MCG_CAP says how
	// many banks there are, so a missing bank is never read.
#if defined(__i386__) || defined(__x86_64__)
	uint64 mcgCap = x86_read_msr(0x179);
	if ((mcgCap & 0xff) > 4) {
		uint64 status = x86_read_msr(0x411);
		Log("engine: MC4_STATUS 0x%016" B_PRIx64 "%s, MC4_ADDR 0x%016" B_PRIx64,
			status, (status >> 63) != 0 ? " (VALID)" : "",
			(status >> 58) & 1 ? x86_read_msr(0x412) : 0);
	}
#endif
}


Engine::~Engine()
{
	// Its memory stays with the engine's region; the context is disabled
	// after every VmTest().
	delete fTestVm;
	if (fTestSystemArea >= 0)
		delete_area(fTestSystemArea);
	recursive_lock_destroy(&fLock);
}


status_t
Engine::Test(uint32& steps, bigtime_t& fenceTime)
{
	RecursiveLocker locker(fLock);
	steps = 0;
	fenceTime = 0;

	if (fDead) {
		Log("engine: dead since an earlier failure, not touching the GPU");
		return B_DEV_NOT_READY;
	}

	bool started = false;
	if (!fRunning) {
		Log("engine: bringing up the gfx engine");
		_StopInterrupts();
		status_t status = _Start(steps);
		if (status != B_OK)
			return status;
		started = true;
	} else if (!GfxIsOurs(fGpu, fRing)) {
		Log("engine: the RLC or the CP was restarted by someone else, "
			"restarting them on our memory");
		_StopInterrupts();
		status_t status = _Start(steps);
		if (status != B_OK)
			return status;
		started = true;
	} else {
		Log("engine: already running, re-running the ring and fence tests");
		steps |= kStepFirmware | kStepStart;
	}

	status_t status = TestRing(fGpu, fRing);
	if (status != B_OK) {
		_Die("ring test failed");
		return status;
	}
	steps |= kStepRing;

	status = TestFence(fGpu, fRing, &fenceTime);
	if (status != B_OK) {
		_Die("fence test failed");
		return status;
	}
	steps |= kStepFence;

	// The GMC after each (re)start, before the IH takes over its fault
	// registers.
	if (started)
		_InitGmc();
	if (!fIhRunning)
		_StartInterrupts();
	return B_OK;
}


status_t
Engine::IrqTest(uint32 count, IrqTestResult& result)
{
	RecursiveLocker locker(fLock);
	memset(&result, 0, sizeof(result));

	if (fDead) {
		Log("engine: dead since an earlier failure, not touching the GPU");
		return B_DEV_NOT_READY;
	}

	if (!fRunning || !GfxIsOurs(fGpu, fRing)) {
		uint32 steps;
		bigtime_t fenceTime;
		status_t status = Test(steps, fenceTime);
		if (status != B_OK)
			return status;
	}

	if (!fIhRunning) {
		Log("engine: irq test: the IH is not running");
		return B_DEV_NOT_READY;
	}

	status_t status = B_OK;
	bigtime_t total = 0;
	// Holds the engine lock: bound the whole run, not only each fence.
	bigtime_t deadline = system_time() + kIrqTestDeadline;
	for (uint32 i = 0; i < count; i++) {
		if (system_time() >= deadline) {
			Log("engine: irq test: stopped after %" B_PRIu32 " fences, the "
				"run's time limit passed", i);
			status = B_TIMED_OUT;
			break;
		}
		bigtime_t start = system_time();
		bool idle = LastSignalled64() >= LastSubmitted64();
		uint32 sequence;
		status = submit_fence(fGpu, fRing, true, sequence);
		if (status != B_OK) {
			Log("engine: irq test: cannot submit fence %" B_PRIu32 ": %s",
				i, strerror(status));
			break;
		}
		_Submitted(0, idle);

		bigtime_t waited;
		status = fFences.Wait(sequence, kIrqFenceTimeout, &waited);
		bigtime_t latency = system_time() - start;
		if (status == B_OK && waited >= kIrqFenceTimeout) {
			// Signalled, but no interrupt woke us before the timeout.
			Log("engine: irq test: fence %" B_PRIu32 " signalled, but no "
				"interrupt woke the waiter", sequence);
			status = B_TIMED_OUT;
		} else if (status != B_OK) {
			Log("engine: irq test: fence %" B_PRIu32 " timed out, write-back "
				"has %" B_PRIu32, sequence, fFences.LastSignalled());
		}
		if (status != B_OK)
			break;

		if (result.completed == 0 || latency < result.latencyMin)
			result.latencyMin = latency;
		if (latency > result.latencyMax)
			result.latencyMax = latency;
		total += latency;
		result.completed++;
	}
	if (result.completed > 0)
		result.latencyAvg = total / result.completed;

	fIh.GetStats(result.stats);
	return status;
}


status_t
Engine::VmTest(VmTestResult& result)
{
	RecursiveLocker locker(fLock);
	memset(&result, 0, sizeof(result));

	if (fDead) {
		Log("engine: dead since an earlier failure, not touching the GPU");
		return B_DEV_NOT_READY;
	}

	if (!fRunning || !GfxIsOurs(fGpu, fRing)) {
		uint32 steps;
		bigtime_t fenceTime;
		status_t status = Test(steps, fenceTime);
		if (status != B_OK)
			return status;
	}

	if (!fGmcReady) {
		Log("engine: vm test: the GMC is not set up");
		return B_DEV_NOT_READY;
	}
	result.steps |= kVmStepGmc;

	if (!fIhRunning) {
		Log("engine: vm test: the IH is not running");
		return B_DEV_NOT_READY;
	}

	status_t status = _SetUpVmTest();
	if (status != B_OK)
		return status;
	fGmc.LogFaultRegisters("before the vm test");

	status = fGmc.EnableContext(kTestVmid, fTestVm->PageDirectoryMc(), 0,
		fTestVm->VaPages() - 1);
	if (status != B_OK) {
		Log("engine: vm test: cannot give VMID %" B_PRIu32 " the test VM: %s",
			kTestVmid, strerror(status));
		return status;
	}

	// 1. Writes through the mappings of a VRAM and a system page.
	volatile uint32* vram = (volatile uint32*)fTestVram.cpu;
	for (uint32 i = 0; i < B_PAGE_SIZE / 4; i++) {
		vram[i] = kTestBackground;
		fTestSystem[i] = kTestBackground;
	}

	uint32 packets[16];
	uint32 count = write_data(packets, 0, kTestVaVram + kTestWriteOffset,
		kTestVramValue);
	count = write_data(packets, count, kTestVaSystem + kTestWriteOffset,
		kTestSystemValue);
	status = _RunVmIb(packets, count, kTestIbMapped, "mapped",
		&result.latency);
	if (status == B_OK) {
		invalidate_hdp(fGpu);
		if (check_test_page("VRAM page", vram, kTestVramValue))
			result.steps |= kVmStepVramWrite;
		if (check_test_page("system page", fTestSystem, kTestSystemValue))
			result.steps |= kVmStepSystemWrite;
	}

	// 2. A write to an unmapped address: the fence must still come, and
	// the IH record the fault (and clear it).
	bool recorded = false;
	if (status == B_OK) {
		status = _RunFaultIb(kTestVaUnmapped, kTestIbFault, "unmapped",
			recorded);
	}
	if (status == B_OK) {
		result.steps |= kVmStepNoStall;

		IhRing::Stats stats;
		fIh.GetStats(stats);
		if (stats.vmFaults > 0) {
			result.faultVa = (uint64)stats.lastFaultAddr << 12;
			result.faultStatus = stats.lastFaultStatus;
			result.faultVmid = stats.lastFaultStatus != 0
				? fault_vmid(stats.lastFaultStatus) : stats.lastFaultVmid;
		}

		// The faulting write went to the dummy page, not to a test page.
		invalidate_hdp(fGpu);
		bool untouched = vram[kTestWriteOffset / 4] == kTestVramValue
			&& fTestSystem[kTestWriteOffset / 4] == kTestSystemValue;
		if (!untouched)
			Log("engine: vm test: the faulting write changed a mapped page");
		if (recorded && untouched)
			result.steps |= kVmStepFaultRaised;
	}

	// 3. The IH's clear: the registers read 0/0 now, and a second fault
	// (another page) is recorded afresh.
	if (status == B_OK && recorded) {
		uint32 faultStatus, faultPage, faultClient;
		fGmc.ReadFault(faultStatus, faultPage, faultClient);
		bool clear = faultStatus == 0 && faultPage == 0;
		if (!clear) {
			Log("engine: vm test: the fault registers did not clear: status %#"
				B_PRIx32 " page %#" B_PRIx32 " client %#" B_PRIx32,
				faultStatus, faultPage, faultClient);
		}

		bool again = false;
		status = _RunFaultIb(kTestVaUnmapped2, kTestIbFault2, "unmapped again",
			again);
		if (status == B_OK && clear && again)
			result.steps |= kVmStepFaultCleared;
	}

	// Nothing stays mapped between calls.
	fGmc.DisableContext(kTestVmid);

	if (status != B_OK) {
		_Die("a VM test IB did not finish");
		return status;
	}

	IhRing::Stats stats;
	fIh.GetStats(stats);
	result.vmFaults = stats.vmFaults;

	const uint32 all = kVmStepGmc | kVmStepVramWrite | kVmStepSystemWrite
		| kVmStepFaultRaised | kVmStepNoStall | kVmStepFaultCleared;
	return (result.steps & all) == all ? B_OK : B_ERROR;
}


status_t
Engine::BindVm(GpuVm& vm, uint32& vmid)
{
	RecursiveLocker locker(fLock);
	vmid = 0;

	status_t status = _BringUp("bind vm");
	if (status != B_OK)
		return status;

	uint32 free = 0;
	for (uint32 i = kFirstClientVmid; i < Gmc::kVmidCount; i++) {
		if ((fClientVmids & (1u << i)) == 0) {
			free = i;
			break;
		}
	}
	if (free == 0)
		return B_BUSY;

	// The copy IB page, for every client at the same VA. Mapping it again
	// in a VM that was bound before writes the same PTE.
	if (fCopyIb.size == 0) {
		status = fGpu.Allocate(B_PAGE_SIZE, fCopyIb);
		if (status != B_OK)
			return status;
	}
	status = vm.Map(kKernelVa, fCopyIb.gpu - fGpu.VramStart(), B_PAGE_SIZE,
		GpuVm::kVram | GpuVm::kReadable | GpuVm::kExecutable);
	if (status != B_OK) {
		Log("engine: bind vm: cannot map the copy IB page: %s",
			strerror(status));
		return status;
	}

	// The client's own fence IB page: it comes from `vm`'s allocator and
	// goes with `vm`. Not writeable through the VMID: the client's IBs
	// cannot change what the kernel runs in it.
	GpuVm::Memory fencePage;
	status = vm.AllocateKernelPage(fencePage);
	if (status == B_OK) {
		status = vm.Map(kFenceIbVa, fencePage.mc - fGpu.VramStart(),
			B_PAGE_SIZE, GpuVm::kVram | GpuVm::kReadable
				| GpuVm::kExecutable);
	}
	if (status != B_OK) {
		Log("engine: bind vm: cannot set up the fence IB page: %s",
			strerror(status));
		return status;
	}

	status = fGmc.EnableContext(free, vm.PageDirectoryMc(), 0,
		vm.VaPages() - 1);
	if (status != B_OK) {
		Log("engine: bind vm: cannot give VMID %" B_PRIu32 " the directory "
			"at MC %#" B_PRIx64 ": %s", free, vm.PageDirectoryMc(),
			strerror(status));
		return status;
	}

	fClientVmids |= 1u << free;
	fFencePages[free] = fencePage;
	atomic_and(&fGuiltyVmids, ~(int32)(1u << free));
	vmid = free;
	return B_OK;
}


void
Engine::UnbindVm(uint32 vmid)
{
	if (vmid < kFirstClientVmid || vmid >= Gmc::kVmidCount
		|| (fClientVmids & (1u << vmid)) == 0) {
		return;
	}

	// Logs a missing ack itself.
	fGmc.DisableContext(vmid);
	fClientVmids &= ~(1u << vmid);
	memset(&fFencePages[vmid], 0, sizeof(fFencePages[vmid]));
}


void
Engine::FlushVm(uint32 vmid)
{
	if (vmid < kFirstClientVmid || vmid >= Gmc::kVmidCount
		|| (fClientVmids & (1u << vmid)) == 0) {
		return;
	}

	if (fGmc.InvalidateMmio(vmid) == B_OK)
		return;

	// Linux never polls the ack; log the 1st, 2nd, 4th, ... timeout.
	fFlushTimeouts++;
	if ((fFlushTimeouts & (fFlushTimeouts - 1)) == 0) {
		Log("engine: warning: VMID %" B_PRIu32 " TLB invalidation not "
			"acknowledged (%" B_PRIu32 " time(s) so far)", vmid,
			fFlushTimeouts);
	}
}


uint32
Engine::FreeVmids() const
{
	if (fDead)
		return 0;

	uint32 free = 0;
	for (uint32 i = kFirstClientVmid; i < Gmc::kVmidCount; i++) {
		if ((fClientVmids & (1u << i)) == 0)
			free++;
	}
	return free;
}


/*!	The IB runs from the copy IB page, which BindVm() mapped at kKernelVa in
	the client's VM: the CP fetches an IB, and the IB's DMA_DATA reads and
	writes, through the VMID in the INDIRECT_BUFFER packet, while packets on
	the ring itself run in VMID 0. So the copy cannot be put on the ring.

	DMA_DATA as gfx8test's CP DMA copy (proven on Stoney) and Linux's vid.h
	have it: the ME (ENGINE 0), source and destination memory addresses
	(SRC_SEL/DST_SEL 0, through SAS/DAS: straight to memory, not the L2),
	CP_SYNC on the last piece so that the CP waits for all of them before
	the fence. The fence's EOP flushes and invalidates the caches; the HDP
	read cache is invalidated after it for VRAM read through the BAR.

	Ported-from: Linux v6.12 drivers/gpu/drm/amd/amdgpu/vid.h (DMA_DATA)
	Ported-from-license: MIT
*/
status_t
Engine::CopyTest(uint32 vmid, uint64 src, uint64 dst, uint64 size,
	bigtime_t& latency)
{
	latency = 0;

	if (vmid < kFirstClientVmid || vmid >= Gmc::kVmidCount
		|| (fClientVmids & (1u << vmid)) == 0 || size == 0
		|| size > kCopyTestMaxSize || ((src | dst | size) & 3) != 0
		|| src > VaSize() - size || dst > VaSize() - size
		|| (src < dst + size && dst < src + size)) {
		return B_BAD_VALUE;
	}

	RecursiveLocker locker(fLock);
	status_t status = _BringUp("copy test");
	if (status != B_OK)
		return status;

	uint32 ib[kCopyIbDwords];
	uint32 count = 0;
	for (uint64 done = 0; done < size; done += kCopyPiece) {
		uint64 piece = size - done < kCopyPiece ? size - done : kCopyPiece;
		bool last = done + piece == size;
		uint64 from = src + done;
		uint64 to = dst + done;
		ib[count++] = PACKET3(PACKET3_DMA_DATA, 5);
		ib[count++] = PACKET3_DMA_DATA_ENGINE(0) | PACKET3_DMA_DATA_DST_SEL(0)
			| PACKET3_DMA_DATA_SRC_SEL(0)
			| (last ? PACKET3_DMA_DATA_CP_SYNC : 0);
		ib[count++] = (uint32)from;
		ib[count++] = (uint32)(from >> 32);
		ib[count++] = (uint32)to;
		ib[count++] = (uint32)(to >> 32);
		ib[count++] = (uint32)piece;
	}
	count = pad_ib(ib, count);

	volatile uint32* copyIb = (volatile uint32*)fCopyIb.cpu;
	for (uint32 i = 0; i < count; i++)
		copyIb[i] = ib[i];
	// Also makes what the client wrote to VRAM through the BAR visible.
	flush_hdp(fGpu);

	IhRing::Stats before;
	fIh.GetStats(before);

	bigtime_t start = system_time();
	bool idle = LastSignalled64() >= LastSubmitted64();
	uint32 sequence;
	status = submit_indirect_buffer(fGpu, fRing, fGmc, vmid, kKernelVa,
		count, sequence);
	if (status != B_OK) {
		Log("engine: copy test: cannot submit the IB: %s", strerror(status));
		return status;
	}
	_Submitted(vmid, idle);

	status = fFences.Wait(sequence, kIrqFenceTimeout);
	latency = system_time() - start;
	if (status != B_OK) {
		Log("engine: copy test: fence %" B_PRIu32 " timed out, write-back "
			"has %" B_PRIu32, sequence, fFences.LastSignalled());
		_Die("a copy test IB did not finish");
		return status;
	}
	invalidate_hdp(fGpu);

	Log("engine: copy test: %" B_PRIu64 " bytes from VA %#" B_PRIx64 " to %#"
		B_PRIx64 " in VMID %" B_PRIu32 ", fence %" B_PRIu32 " after %"
		B_PRId64 " us", size, src, dst, vmid, sequence, latency);

	// The caller checked the mappings; a fault means it got them wrong.
	// (A fault's interrupt may trail the fence, so this can miss one.)
	IhRing::Stats after;
	fIh.GetStats(after);
	if (after.vmFaults != before.vmFaults) {
		Log("engine: copy test: %" B_PRIu64 " VM fault(s), last at page %#"
			B_PRIx32 ", status %#" B_PRIx32, after.vmFaults - before.vmFaults,
			after.lastFaultAddr, after.lastFaultStatus);
		return B_ERROR;
	}
	return B_OK;
}


/*!	The ring gets, per submission: a pipeline sync on the last fence (7
	dwords), the VM flush of `vmid` (19), an INDIRECT_BUFFER per IB with
	the VMID in its control dword (4 each), with a user fence one more for
	the fence IB (4), and the kernel fence EOP with interrupt (12): 38 + 4
	per IB dwords, padded to 256 by ring_commit(). The fence IB runs in the
	client's VMID, so its EOP writes the client's VA (any memory the client
	mapped writeable) and nothing else; it comes before the kernel fence,
	as amdgpu_ib_schedule() orders the two, and its write is confirmed
	before its EOP retires (build_fence_ib()), so a signalled kernel fence
	implies the user fence was written.

	The fence IB of sequence s is slot s % kFenceSlots of the VMID's fence
	IB page. The ring holds about 64 commits (64 KB, 256 dwords each), but
	its space frees as the CP fetches, not as fences signal, so the slot's
	previous user, sequence s - kFenceSlots, may still be pending for a
	moment: that is checked (B_BUSY: retry).
*/
status_t
Engine::Submit(uint32 vmid, const SubmitIb* ibs, uint32 count,
	uint64 userFenceVa, uint64& sequence)
{
	sequence = 0;
	RecursiveLocker locker(fLock);

	if (fDead)
		return B_DEV_NOT_READY;
	if (vmid < kFirstClientVmid || vmid >= Gmc::kVmidCount
		|| (fClientVmids & (1u << vmid)) == 0 || ibs == NULL || count == 0
		|| count > kMaxSubmitIbs || (userFenceVa & 7) != 0) {
		return B_BAD_VALUE;
	}
	for (uint32 i = 0; i < count; i++) {
		if (ibs[i].dwords == 0 || ibs[i].dwords > 0xfffff
			|| (ibs[i].va & 3) != 0) {
			return B_BAD_VALUE;
		}
	}

	// A fault no waiter has handled yet.
	if (atomic_get(&fPrivFault) != 0)
		_Recover("privileged access fault");
	if (fDead)
		return B_DEV_NOT_READY;
	if (IsGuilty(vmid))
		return B_NOT_ALLOWED;

	status_t status = _BringUp("submit");
	if (status != B_OK)
		return status;
	uint64 pageDirectoryMc = fGmc.DirectoryFor(vmid);
	const GpuVm::Memory& fencePage = fFencePages[vmid];
	if (pageDirectoryMc == 0 || (userFenceVa != 0 && fencePage.size == 0))
		return B_BAD_VALUE;

	uint32 dwords = 7 + 19 + 4 * count + (userFenceVa != 0 ? 4 : 0) + 12;
	status = ring_alloc(fGpu, fRing, dwords, kHangTimeout);
	if (status == B_TIMED_OUT) {
		// A deep ring that still makes progress is not a hang.
		if (!_HangSuspected(LastSignalled64()))
			return B_BUSY;
		_Recover("the ring stayed full");
		if (fDead)
			return B_DEV_NOT_READY;
		return IsGuilty(vmid) ? B_NOT_ALLOWED : B_BUSY;
	}
	if (status != B_OK)
		return status;

	bool idle = LastSignalled64() >= LastSubmitted64();
	uint64 next = (uint64)fRing.emitted + 1;

	uint32 fenceSlot = 0;
	uint32 fenceIbDwords = 0;
	if (userFenceVa != 0) {
		if (next > kFenceSlots && LastSignalled64() < next - kFenceSlots)
			return B_BUSY;
		fenceSlot = next % kFenceSlots;
		uint32 ib[kFenceSlotDwords];
		fenceIbDwords = build_fence_ib(ib, userFenceVa, next);
		volatile uint32* slot = (volatile uint32*)fencePage.cpu
			+ fenceSlot * kFenceSlotDwords;
		for (uint32 i = 0; i < fenceIbDwords; i++)
			slot[i] = ib[i];
		// drains the write-combining buffers, then the HDP
		flush_hdp(fGpu);
	}

	emit_pipeline_sync(fRing);
	emit_vm_flush(fRing, vmid, pageDirectoryMc);
	for (uint32 i = 0; i < count; i++)
		emit_indirect_buffer(fRing, ibs[i].va, ibs[i].dwords, vmid);
	if (userFenceVa != 0) {
		emit_indirect_buffer(fRing,
			kFenceIbVa + fenceSlot * kFenceSlotDwords * 4, fenceIbDwords,
			vmid);
	}
	emit_ring_fence(fRing, true);
	ring_commit(fGpu, fRing);

	_Submitted(vmid, idle);
	sequence = next;
	return B_OK;
}


status_t
Engine::QueryConfig(GfxConfig& config, const SmuMemory*& firmware)
{
	RecursiveLocker locker(fLock);
	firmware = NULL;

	status_t status = _BringUp("query config");
	if (status != B_OK)
		return status;
	if (!fConfig.valid)
		return B_DEV_NOT_READY;

	config = fConfig;
	firmware = &fSmu;
	return B_OK;
}


status_t
Engine::WaitSequence(uint64 sequence, bigtime_t deadline)
{
	if (sequence == 0)
		return B_OK;
	if (sequence > LastSubmitted64())
		return B_BAD_VALUE;

	while (true) {
		// A fault first: the faulting IB's fence may have signalled
		// already, and its client must still be found guilty.
		if (atomic_get(&fPrivFault) != 0) {
			RecursiveLocker locker(fLock);
			// Another thread may have recovered while we waited for the
			// lock: check again.
			if (!fDead && atomic_get(&fPrivFault) != 0)
				_Recover("privileged access fault");
		}
		if (fDead)
			return B_OK;
		uint64 signalled = LastSignalled64();
		if (signalled >= sequence)
			return B_OK;

		if (_HangSuspected(signalled)) {
			RecursiveLocker locker(fLock);
			if (!fDead && _HangSuspected(LastSignalled64())) {
				_Recover(atomic_get(&fPrivFault) != 0
					? "privileged access fault" : "hang");
			}
			if (fDead || LastSignalled64() >= sequence)
				return B_OK;
		}

		// Always reached unless done, so a recovery that changes nothing
		// cannot spin past the deadline.
		bigtime_t now = system_time();
		if (now >= deadline)
			return B_TIMED_OUT;
		bigtime_t slice = deadline - now;
		if (slice > kWaitSlice)
			slice = kWaitSlice;
		// Uninterruptible; ends early on the fence or a fault (fPrivFault).
		// Outstanding sequences are within 2^31 of the last emitted, so
		// the 32-bit compare is right.
		fFences.Wait((uint32)sequence, slice, NULL, &fPrivFault);
	}
}


/*!	Lock-free. The fence dword is read before the 64-bit count: the count
	is updated before a fence is committed, so the dword is never ahead of
	the count read after it, and the difference (at most 2^31) widens it
	correctly across the 32-bit wrap.
*/
uint64
Engine::LastSignalled64()
{
	if (fDead || fRing.writeBack.cpu == NULL)
		return LastSubmitted64();

	invalidate_hdp(fGpu);
	uint32 signalled = *fence_address(fRing);
	__sync_synchronize();
	uint64 emitted = LastSubmitted64();
	uint32 behind = (uint32)emitted - signalled;
	if ((int32)behind < 0)
		return emitted;
	return emitted - behind;
}


uint64
Engine::LastSubmitted64() const
{
	return (uint64)atomic_get64((int64*)&fRing.emitted);
}


bool
Engine::IsGuilty(uint32 vmid) const
{
	return vmid < Gmc::kVmidCount
		&& (atomic_get((int32*)&fGuiltyVmids) & (1 << vmid)) != 0;
}


status_t
Engine::ReadGpuClock(uint64& counter, bigtime_t& before, bigtime_t& after)
{
	counter = 0;
	before = after = 0;
	if (!fRunning || fDead)
		return B_DEV_NOT_READY;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&fClockLock);
	before = system_time();
	fGpu.Write(mmRLC_CAPTURE_GPU_CLOCK_COUNT, 1);
	uint32 low = fGpu.Read(mmRLC_GPU_CLOCK_COUNT_LSB);
	uint32 high = fGpu.Read(mmRLC_GPU_CLOCK_COUNT_MSB);
	after = system_time();
	release_spinlock(&fClockLock);
	restore_interrupts(state);

	counter = ((uint64)high << 32) | low;
	return B_OK;
}


uint32
Engine::ResetCount() const
{
	return (uint32)atomic_get((int32*)&fResetCount);
}


void
Engine::Shutdown()
{
	RecursiveLocker locker(fLock);
	_StopInterrupts();

	if (!fRunning || fDead)
		return;

	Log("engine: shutting down");
	StopGfx(fGpu, fRing);
	fRunning = false;
}


status_t
Engine::_Start(uint32& steps)
{
	fRunning = false;

	bool smuContacted;
	status_t status = LoadFirmwareThroughSmu(fGpu, fSmu, smuContacted);
	if (status != B_OK) {
		// Before the SMU was asked anything (a missing file, no memory),
		// nothing changed, and the next call may try again.
		if (smuContacted)
			_Die("the SMU firmware load failed");
		return status;
	}
	steps |= kStepFirmware;

	status = StartGfx(fGpu, fRing, fConfig);
	if (status != B_OK) {
		if (fRing.buffer.cpu == NULL || fRing.writeBack.cpu == NULL
			|| fRing.clearState.cpu == NULL) {
			// no memory: the CP and the RLC were not touched
			return status;
		}
		_Die("the gfx start failed");
		return status;
	}
	steps |= kStepStart;
	fRunning = true;
	return B_OK;
}


/*!	What BindVm() and CopyTest() need: the engine up and ours (brought up or
	restarted as IrqTest() does), the GMC set up and the IH running.
*/
status_t
Engine::_BringUp(const char* what)
{
	if (fDead) {
		Log("engine: dead since an earlier failure, not touching the GPU");
		return B_DEV_NOT_READY;
	}

	if (!fRunning || !GfxIsOurs(fGpu, fRing)) {
		uint32 steps;
		bigtime_t fenceTime;
		status_t status = Test(steps, fenceTime);
		if (status != B_OK)
			return status;
	}

	if (!fGmcReady) {
		Log("engine: %s: the GMC is not set up", what);
		return B_DEV_NOT_READY;
	}
	if (!fIhRunning) {
		Log("engine: %s: the IH is not running", what);
		return B_DEV_NOT_READY;
	}
	return B_OK;
}


status_t
Engine::RegionAllocator::Allocate(size_t size, size_t alignment,
	GpuVm::Memory& memory)
{
	GpuMemory region;
	status_t status = fGpu.Allocate(size, region,
		alignment < B_PAGE_SIZE ? B_PAGE_SIZE : alignment);
	if (status != B_OK)
		return status;
	memory.cpu = region.cpu;
	memory.mc = region.gpu;
	memory.size = region.size;
	return B_OK;
}


void
Engine::RegionAllocator::Free(const GpuVm::Memory& /*memory*/)
{
	// The engine's region is never freed; the test VM lives for the boot.
}

void
Engine::_InitGmc()
{
	// Gmc::Init() is idempotent; after a failure, the engine runs without
	// VM and the next Test() tries again.
	status_t status = fGmc.Init();
	if (status != B_OK) {
		Log("engine: cannot set up the GMC (%s), no GPU virtual memory",
			strerror(status));
		fGmcReady = false;
		return;
	}
	if (!fGmcReady)
		Log("engine: GMC set up, VM contexts 1-15 available");
	fGmcReady = true;
}


/*!	Makes the test VM and its pages on the first call; later calls return
	the first call's result.
*/
status_t
Engine::_SetUpVmTest()
{
	if (fTestVmStatus != 1)
		return fTestVmStatus;

	status_t status = B_OK;
	void* address;
	fTestSystemArea = create_area("radeon_hd vm test page", &address,
		B_ANY_KERNEL_ADDRESS, B_PAGE_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fTestSystemArea < 0)
		status = fTestSystemArea;
	physical_entry entry;
	if (status == B_OK)
		status = get_memory_map(address, B_PAGE_SIZE, &entry, 1);
	if (status == B_OK) {
		fTestSystem = (volatile uint32*)address;
		fTestSystemPhys = entry.address;
		status = fGpu.Allocate(B_PAGE_SIZE, fTestVram);
	}
	if (status == B_OK)
		status = fGpu.Allocate(B_PAGE_SIZE, fTestIb);
	if (status == B_OK) {
		fTestVm = new(std::nothrow) GpuVm(fGpu, fVmAllocator, fVramSize);
		if (fTestVm == NULL)
			status = B_NO_MEMORY;
	}
	if (status == B_OK)
		status = fTestVm->Init(VaSize());

	uint64 vramStart = fGpu.VramStart();
	if (status == B_OK) {
		status = fTestVm->Map(kTestVaVram, fTestVram.gpu - vramStart,
			B_PAGE_SIZE, GpuVm::kVram | GpuVm::kReadable | GpuVm::kWriteable);
	}
	if (status == B_OK) {
		status = fTestVm->Map(kTestVaSystem, fTestSystemPhys, B_PAGE_SIZE,
			GpuVm::kSystem | GpuVm::kSnooped | GpuVm::kReadable
				| GpuVm::kWriteable);
	}
	if (status == B_OK) {
		status = fTestVm->Map(kTestVaIb, fTestIb.gpu - vramStart,
			B_PAGE_SIZE, GpuVm::kVram | GpuVm::kReadable
				| GpuVm::kExecutable);
	}

	fTestVmStatus = status;
	if (status != B_OK) {
		Log("engine: vm test: cannot set up the test VM: %s",
			strerror(status));
		return status;
	}

	Log("engine: vm test: page directory at MC %#" B_PRIx64 ", %" B_PRIu64
		" pages; VRAM page MC %#" B_PRIx64 " at VA %#" B_PRIx64 ", system "
		"page %#" B_PRIxPHYSADDR " at VA %#" B_PRIx64 ", IB page MC %#"
		B_PRIx64 " at VA %#" B_PRIx64, fTestVm->PageDirectoryMc(),
		fTestVm->VaPages(), fTestVram.gpu, kTestVaVram, fTestSystemPhys,
		kTestVaSystem, fTestIb.gpu, kTestVaIb);
	return B_OK;
}


/*!	Puts the packets in the test IB page at `offset` (dwords), runs them in
	the test VMID and waits for the fence by interrupt.
*/
status_t
Engine::_RunVmIb(const uint32* packets, uint32 count, uint32 offset,
	const char* what, bigtime_t* _latency)
{
	uint32 padded[32];
	memcpy(padded, packets, count * 4);
	count = pad_ib(padded, count);

	volatile uint32* ib = (volatile uint32*)fTestIb.cpu + offset;
	for (uint32 i = 0; i < count; i++)
		ib[i] = padded[i];
	flush_hdp(fGpu);

	bigtime_t start = system_time();
	bool idle = LastSignalled64() >= LastSubmitted64();
	uint32 sequence;
	status_t status = submit_indirect_buffer(fGpu, fRing, fGmc, kTestVmid,
		kTestVaIb + offset * 4, count, sequence);
	if (status != B_OK) {
		Log("engine: vm test: %s: cannot submit the IB: %s", what,
			strerror(status));
		return status;
	}
	_Submitted(kTestVmid, idle);

	status = fFences.Wait(sequence, kIrqFenceTimeout);
	bigtime_t latency = system_time() - start;
	if (status != B_OK) {
		Log("engine: vm test: %s: fence %" B_PRIu32 " timed out, write-back "
			"has %" B_PRIu32, what, sequence, fFences.LastSignalled());
		return status;
	}
	Log("engine: vm test: %s: IB of %" B_PRIu32 " dwords at VA %#" B_PRIx64
		" in VMID %" B_PRIu32 ", fence %" B_PRIu32 " after %" B_PRId64 " us",
		what, count, kTestVaIb + offset * 4, kTestVmid, sequence, latency);
	if (_latency != NULL)
		*_latency = latency;
	return B_OK;
}

/*!	Runs an IB that writes to `va` (+kTestWriteOffset), which is unmapped,
	and waits for its fence; then waits briefly for the IH to record a fault
	there in VMID 1. Returns the fence's status (B_OK means no stall).
*/
status_t
Engine::_RunFaultIb(uint64 va, uint32 offset, const char* what,
	bool& _recorded)
{
	_recorded = false;

	IhRing::Stats before;
	fIh.GetStats(before);

	uint32 packets[8];
	uint32 count = write_data(packets, 0, va + kTestWriteOffset,
		kTestFaultValue);
	status_t status = _RunVmIb(packets, count, offset, what);
	if (status != B_OK)
		return status;

	// The fault's interrupt may trail the fence.
	uint32 expectedPage = (uint32)(va >> 12);
	IhRing::Stats after;
	bigtime_t end = system_time() + kFaultInterruptWait;
	while (true) {
		fIh.GetStats(after);
		if ((after.vmFaults > before.vmFaults
				&& after.lastFaultAddr == expectedPage)
			|| system_time() >= end) {
			break;
		}
		snooze(1000);
	}

	uint32 vmid = after.lastFaultStatus != 0
		? fault_vmid(after.lastFaultStatus) : after.lastFaultVmid;
	_recorded = after.vmFaults > before.vmFaults
		&& after.lastFaultAddr == expectedPage && vmid == kTestVmid;

	// Where the faulting write landed: the RAM page faults go to, at the
	// same offset. Then that dword is a NOP again, as the rest of the page.
	// Build 18: never at +0x100; so look through the whole page.
	int32 landedAt = -1;
	for (uint32 pageOffset = 0; pageOffset < B_PAGE_SIZE; pageOffset += 4) {
		if (fGmc.FaultPageDword(pageOffset) == kTestFaultValue) {
			landedAt = (int32)pageOffset;
			fGmc.ResetFaultPageDword(pageOffset);
			break;
		}
	}
	if (landedAt >= 0) {
		Log("engine: vm test: %s: the faulting write landed in the fault "
			"page at +%#" B_PRIx32, what, (uint32)landedAt);
	} else {
		Log("engine: vm test: %s: the faulting write is nowhere in the fault "
			"page (dropped, or sent elsewhere)", what);
	}

	// For information only: the IH owns (and has cleared) the registers.
	uint32 faultStatus, faultPage, faultClient;
	fGmc.ReadFault(faultStatus, faultPage, faultClient);
	Log("engine: vm test: %s: %" B_PRIu64 " VM fault vector(s); last fault "
		"page %#" B_PRIx32 " (want %#" B_PRIx32 "), status %#" B_PRIx32
		" (vmid %" B_PRIu32 "), client %#" B_PRIx32 "; registers now %#"
		B_PRIx32 "/%#" B_PRIx32 ": %s", what,
		after.vmFaults - before.vmFaults, after.lastFaultAddr, expectedPage,
		after.lastFaultStatus, vmid, after.lastFaultMcClient, faultStatus,
		faultPage, _recorded ? "recorded" : "NOT recorded");
	return B_OK;
}

void
Engine::_StartInterrupts()
{
	fFences.SetAddress(fence_address(fRing));

	// Init() allocates on the first call only, and programs the IH afresh
	// (also after the CP was restarted).
	status_t status = fIh.Init();
	if (status == B_OK) {
		fIh.SetEopHook(&FenceTimeline::EopHook, &fFences);
		fIh.SetFaultHook(&_PrivFaultHook, this);
		status = fIh.Start(fPci, fPciModule);
	}
	if (status != B_OK) {
		Log("engine: cannot start the IH (%s), fences stay polled",
			strerror(status));
		return;
	}

	fFences.SetInterrupts(true);
	enable_eop_interrupt(fGpu, true);
	fIhRunning = true;
	Log("engine: IH running, fences wake by interrupt");
}


void
Engine::_StopInterrupts()
{
	if (!fIhRunning)
		return;

	enable_eop_interrupt(fGpu, false);
	fFences.SetInterrupts(false);
	fIh.Stop();
	fIhRunning = false;
	Log("engine: IH stopped, fences are polled");
}


/*!	Gives up on the engine until the next boot. The CP and the RLC are
	left as they are after the state dump (halting a busy CP froze the
	machine; a stuck CP touches no memory). Every fence then reads as
	signalled: the
	fence dword gets the last emitted sequence, and LastSignalled64()
	returns LastSubmitted64() from now on; every waiter is woken.
*/
void
Engine::_Die(const char* why)
{
	Log("engine: %s; the engine is dead until the next boot", why);
	dump_state(fGpu, fRing, why);
	// The CP and the RLC are left as they are: halting a CP stuck on a
	// faulted packet and stopping the RLC froze the whole Stoney machine
	// (build 12). Linux's gfx_v8_0_hw_fini() skips both when they're busy;
	// its reset paths do halt them, but that reset was never shown to work
	// on Stoney (see RESET-RESEARCH.md in the test kit). A stuck CP
	// touches no memory; the interrupts stay on, so the IH keeps draining.
	fRunning = false;

	// Dead first: a reader that sees the forced sequence must also see
	// fDead, since the render node trusts no sequence signalled after it.
	fDead = true;
	__sync_synchronize();
	if (fRing.writeBack.cpu != NULL) {
		*fence_address(fRing) = fRing.fenceSequence;
		flush_hdp(fGpu);
	}
	atomic_add(&fResetCount, 1);
	fFences.NotifyAll();
}


//	#pragma mark - hang detection and recovery


/*!	Notes a fence just committed (fLock held). `wasIdle`: everything before
	it had signalled, so the hang clock starts now.
*/
void
Engine::_Submitted(uint32 vmid, bool wasIdle)
{
	bigtime_t now = system_time();
	uint64 sequence = LastSubmitted64();
	Submission& entry
		= fSubmissions[fSubmissionNext++ % kSubmissionLogSize];
	entry.sequence = sequence;
	entry.time = now;
	entry.vmid = vmid;

	if (wasIdle) {
		atomic_set64(&fProgressTime, now);
		atomic_set64(&fProgressSequence, (int64)(sequence - 1));
	}
}


const Engine::Submission*
Engine::_FindSubmission(uint64 sequence) const
{
	for (uint32 i = 0; i < kSubmissionLogSize; i++) {
		if (sequence != 0 && fSubmissions[i].sequence == sequence)
			return &fSubmissions[i];
	}
	return NULL;
}


const Engine::Submission*
Engine::_OldestOutstanding(uint64 signalled) const
{
	const Submission* oldest = NULL;
	for (uint32 i = 0; i < kSubmissionLogSize; i++) {
		const Submission& entry = fSubmissions[i];
		if (entry.sequence > signalled
			&& (oldest == NULL || entry.sequence < oldest->sequence)) {
			oldest = &entry;
		}
	}
	return oldest;
}


/*!	Lock-free: restarts the hang clock whenever the signalled sequence
	moved. Racing waiters may write slightly different times; that only
	delays the detection by a little.
*/
void
Engine::_NoteProgress(uint64 signalled)
{
	if ((uint64)atomic_get64(&fProgressSequence) != signalled) {
		atomic_set64(&fProgressTime, system_time());
		atomic_set64(&fProgressSequence, (int64)signalled);
	}
}


/*!	After a recovery that left the engine up: the hang clock restarts.
*/
void
Engine::_NoteRecovered()
{
	atomic_set64(&fProgressTime, system_time());
	atomic_set64(&fProgressSequence, (int64)LastSignalled64());
}


/*!	Lock-free: a privileged-access fault was flagged, or work is
	outstanding and the signalled sequence did not move for kHangTimeout
	(as Linux's scheduler timeout, restarted by every finished job).
*/
bool
Engine::_HangSuspected(uint64 signalled)
{
	if (atomic_get(&fPrivFault) != 0)
		return true;
	if (signalled >= LastSubmitted64())
		return false;
	_NoteProgress(signalled);
	return system_time() - atomic_get64(&fProgressTime) > kHangTimeout;
}


/*!	fLock held. Blames the hung submission (the oldest outstanding one, or
	for a fault the one running when it was raised), marks its VMID guilty,
	tries soft recovery (amdgpu_ring_soft_recovery()) and otherwise stops
	the engine cleanly. One log line per step, for the hardware runs.
*/
void
Engine::_Recover(const char* why)
{
	uint32 source = (uint32)atomic_get_and_set(&fPrivFault, 0);
	uint64 faultSequence = (uint64)atomic_get64(&fPrivFaultSequence);
	uint64 signalled = LastSignalled64();
	uint64 emitted = LastSubmitted64();

	// For a fault, only the submission that was running when it was
	// raised; never another one (it may belong to an innocent client).
	const Submission* guilty = source != 0
		? _FindSubmission(faultSequence) : _OldestOutstanding(signalled);

	Log("engine: recovery (%s, IH source %" B_PRIu32 "): signalled %" B_PRIu64
		" of %" B_PRIu64 "; blaming sequence %" B_PRIu64 " of VMID %" B_PRId32
		" (%" B_PRId64 " us old); CP_ME_CNTL %#" B_PRIx32 " CP_STAT %#"
		B_PRIx32 " GRBM_STATUS %#" B_PRIx32 " rptr %#" B_PRIx32 " wptr %#"
		B_PRIx32 " VM_CONTEXT1_PAGE_TABLE_BASE_ADDR %#" B_PRIx32, why,
		source, signalled, emitted,
		guilty != NULL ? guilty->sequence : 0,
		guilty != NULL ? (int32)guilty->vmid : -1,
		guilty != NULL ? system_time() - guilty->time : 0,
		fGpu.Read(mmCP_ME_CNTL), fGpu.Read(mmCP_STAT),
		fGpu.Read(mmGRBM_STATUS), fGpu.Read(mmCP_RB0_RPTR), fRing.wptr,
		fGpu.Read(mmVM_CONTEXT1_PAGE_TABLE_BASE_ADDR));

	if (guilty == NULL) {
		if (source != 0) {
			Log("engine: recovery: the faulting sequence %" B_PRIu64 " is not "
				"known, blaming no one; engine stays up", faultSequence);
		} else {
			Log("engine: recovery: nothing outstanding to blame, engine "
				"stays up");
		}
		_NoteRecovered();
		return;
	}

	uint32 vmid = guilty->vmid;
	uint64 guiltySequence = guilty->sequence;
	if (vmid >= kFirstClientVmid)
		atomic_or(&fGuiltyVmids, 1 << vmid);

	if (signalled >= guiltySequence) {
		// Only after a fault: the CP went on past the faulting submission.
		Log("engine: recovery: sequence %" B_PRIu64 " signalled already, the "
			"CP went on after the fault; engine stays up", guiltySequence);
		_NoteRecovered();
		return;
	}

	if (vmid != 0) {
		bigtime_t end = system_time() + kSoftRecoveryTime;
		do {
			kill_waves(fGpu, vmid);
			snooze(10);
		} while (LastSignalled64() < guiltySequence && system_time() < end);

		signalled = LastSignalled64();
		if (signalled >= guiltySequence) {
			Log("engine: recovery: killed VMID %" B_PRIu32 "'s waves, the ring "
				"went on to sequence %" B_PRIu64 "; engine stays up", vmid,
				signalled);
			_NoteRecovered();
			return;
		}
		Log("engine: recovery: killing VMID %" B_PRIu32 "'s waves for %"
			B_PRId64 " us did not finish sequence %" B_PRIu64 " (signalled %"
			B_PRIu64 ")", vmid, kSoftRecoveryTime, guiltySequence, signalled);
	}

	_Die("hang recovery failed, stopping the engine");
}


/*!	IhRing's fault hook, in interrupt context: remembers which sequence
	was running (the one after the last signalled), flags the fault and
	wakes the waiters; the next waiter (or Submit()) recovers.
*/
/*static*/ void
Engine::_PrivFaultHook(void* cookie, uint32 source)
{
	Engine* engine = (Engine*)cookie;
	// The interrupt may trail the faulting submission's fence: never name
	// a sequence that wasn't issued yet.
	uint64 running = engine->LastSignalled64() + 1;
	uint64 last = engine->LastSubmitted64();
	atomic_set64(&engine->fPrivFaultSequence,
		(int64)(running < last ? running : last));
	atomic_set(&engine->fPrivFault, source != 0 ? (int32)source : 1);
	engine->fFences.NotifyAll();
}


}	// namespace gfx8
