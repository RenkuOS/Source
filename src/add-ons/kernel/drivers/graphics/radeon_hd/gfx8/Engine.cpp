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

#include "RingInternal.h"

#include "vid.h"


// From Linux's gmc/gmc_8_1_sh_mask.h.
#ifndef VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID_MASK
#	define VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID_MASK	0x1e000000
#	define VM_CONTEXT1_PROTECTION_FAULT_STATUS__VMID__SHIFT	25
#endif


namespace gfx8 {


static const bigtime_t kIrqFenceTimeout = 1000000;
static const bigtime_t kIrqTestDeadline = 20000000;	// 20 s

// The VM test: VM context 1, 16 MB of address space, three mapped pages.
static const uint32 kTestVmid = 1;
static const uint64 kTestVaSize = 16 * 1024 * 1024;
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
	fTestSystemArea(-1),
	fTestSystem(NULL),
	fTestSystemPhys(0),
	fPci(pci),
	fPciModule(pciModule),
	fRunning(false),
	fDead(false),
	fIhRunning(false),
	fGmcReady(false)
{
	memset(&fSmu, 0, sizeof(fSmu));
	memset(&fRing, 0, sizeof(fRing));
	memset(&fTestVram, 0, sizeof(fTestVram));
	memset(&fTestIb, 0, sizeof(fTestIb));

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
}


status_t
Engine::Test(uint32& steps, bigtime_t& fenceTime)
{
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
		uint32 sequence;
		status = submit_fence(fGpu, fRing, true, sequence);
		if (status != B_OK) {
			Log("engine: irq test: cannot submit fence %" B_PRIu32 ": %s",
				i, strerror(status));
			break;
		}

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

void
Engine::Shutdown()
{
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

	status = StartGfx(fGpu, fRing);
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
		status = fTestVm->Init(kTestVaSize);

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
	uint32 sequence;
	status_t status = submit_indirect_buffer(fGpu, fRing, fGmc, kTestVmid,
		kTestVaIb + offset * 4, count, sequence);
	if (status != B_OK) {
		Log("engine: vm test: %s: cannot submit the IB: %s", what,
			strerror(status));
		return status;
	}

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


void
Engine::_Die(const char* why)
{
	Log("engine: %s; the engine is dead until the next boot", why);
	dump_state(fGpu, fRing, why);
	_StopInterrupts();
	fRunning = false;
	fDead = true;
}


}	// namespace gfx8
