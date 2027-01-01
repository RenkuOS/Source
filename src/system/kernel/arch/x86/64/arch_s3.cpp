/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <arch/system_suspend.h>

#include <string.h>

#include <ACPI.h>
#include <KernelExport.h>
#include <system_suspend_defs.h>

#include <arch/cpu.h>
#include <arch/real_time_clock.h>
#include <arch/timer.h>
#include <arch/x86/apic.h>
#include <arch/x86/arch_cpu.h>
#include <arch/x86/arch_kernel.h>
#include <arch/x86/arch_smp.h>
#include <arch/x86/ioapic.h>
#include <boot/kernel_args.h>
#include <cpu.h>
#include <kdevice_manager.h>
#include <module.h>
#include <smp.h>
#include <util/AutoLock.h>
#include <vm/vm.h>

#include "s3_context.h"

extern bool gHasXsave;
extern uint64 gXsaveMask;
extern status_t __x86_patch_errata_percpu(int currentCPU);

extern "C" {
	extern char x86_64_s3_trampoline[];
	extern char x86_64_s3_trampoline_32[];
	extern char x86_64_s3_trampoline_64[];
	extern char x86_64_s3_trampoline_end[];

	status_t x86_64_s3_save_and_sleep(S3CpuContext* ctx,
		status_t (*enterFn)(void*), void* arg);
	int x86_64_s3_save_ap_context(S3CpuContext* ctx);
	void x86_64_s3_restore_context(S3CpuContext* ctx);
}

struct S3PerCpuState {
	S3CpuContext	ctx;
	uint64			efer;
	uint64			star;
	uint64			lstar;
	uint64			cstar;
	uint64			fmask;
	uint64			fsBase;
	uint64			kernelGsBase;
	uint64			pat;
	uint64			sysenterCs;
	uint64			sysenterEsp;
	uint64			sysenterEip;
	uint64			tscAux;
	uint64			tscAdjust;
	uint64			xcr0;
	uint64			deCfg;
	bool			hasTscAux;
	bool			hasTscAdjust;
	bool			hasDeCfg;
	uint8			fpuState[4096] __attribute__((aligned(64)));
};

static mutex sS3AllocLock = MUTEX_INITIALIZER("x86_64_s3_alloc");
static area_id sTrampolineArea = -1;
static uint8* sTrampolineVirt = NULL;
static phys_addr_t sTrampolinePhys = 0;
static phys_addr_t sBootTrampolinePhys = 0;
static bool sBootTrampolineUnavailable = false;


void
arch_s3_init(kernel_args* args)
{
	if (args == NULL)
		return;
	uint32 raw = args->arch_args.s3_trampoline_phys;
	if (raw == 0)
		return;
	if (raw == kS3NoSafeTrampolinePhys || !s3_is_valid_trampoline_phys(raw)) {
		sBootTrampolineUnavailable = true;
		dprintf("s3: rejecting unsafe/unavailable bootloader trampoline "
			"phys=0x%" B_PRIx32 "\n", raw);
		return;
	}
	sBootTrampolinePhys = (phys_addr_t)raw;
	dprintf("s3: bootloader selected trampoline phys=0x%" B_PRIxPHYSADDR "\n",
		sBootTrampolinePhys);
}

static S3PerCpuState sCpuState[SMP_MAX_CPUS];
static int32 sApParked[SMP_MAX_CPUS];
static int32 sApOnline[SMP_MAX_CPUS];
static uint64 sSavedBspTsc = 0;
static uint64 sWakeTscDelta = 0;
static uint32 sSavedLpcPmbase = 0;
static uint32 sSavedLpcAcpiCntl = 0;
static bool sHasSavedLpcAcpi = false;

static const uint16 kPciMech1ReqPort = 0xcf8;
static const uint16 kPciMech1DataPort = 0xcfc;
static const uint32 kVendorIntel = 0x8086;
static const uint32 kClassIsaBridge = 0x0601;
static const uint32 kLpcPmbaseOffset = 0x40;
static const uint32 kLpcAcpiCntlOffset = 0x44;
static const uint32 kLpcAcpiEnable = 0x80;

static uint32
pci_mech1_read32(uint8 bus, uint8 device, uint8 function, uint8 offset)
{
	uint32 addr = 0x80000000U | ((uint32)bus << 16) | ((uint32)device << 11)
		| ((uint32)function << 8) | (offset & 0xfc);
	out32(addr, kPciMech1ReqPort);
	return in32(kPciMech1DataPort);
}

static void
pci_mech1_write32(uint8 bus, uint8 device, uint8 function, uint8 offset,
	uint32 value)
{
	uint32 addr = 0x80000000U | ((uint32)bus << 16) | ((uint32)device << 11)
		| ((uint32)function << 8) | (offset & 0xfc);
	out32(addr, kPciMech1ReqPort);
	out32(value, kPciMech1DataPort);
}

static bool
is_intel_lpc_bridge()
{
	uint32 vendorDevice = pci_mech1_read32(0, 31, 0, 0x00);
	uint32 classRev = pci_mech1_read32(0, 31, 0, 0x08);
	return (vendorDevice & 0xffff) == kVendorIntel
		&& ((classRev >> 16) & 0xffff) == kClassIsaBridge;
}

static void
save_intel_lpc_acpi()
{
	sHasSavedLpcAcpi = false;
	if (!is_intel_lpc_bridge())
		return;

	uint32 pmbase = pci_mech1_read32(0, 31, 0, kLpcPmbaseOffset);
	uint32 acpiCntl = pci_mech1_read32(0, 31, 0, kLpcAcpiCntlOffset);
	if ((acpiCntl & kLpcAcpiEnable) != 0 && (pmbase & 0xff80) != 0) {
		sSavedLpcPmbase = pmbase;
		sSavedLpcAcpiCntl = acpiCntl;
		sHasSavedLpcAcpi = true;
	}
}

static void
restore_intel_lpc_acpi_if_needed()
{
	if (!sHasSavedLpcAcpi || !is_intel_lpc_bridge())
		return;

	uint32 curPmbase = pci_mech1_read32(0, 31, 0, kLpcPmbaseOffset);
	uint32 curAcpiCntl = pci_mech1_read32(0, 31, 0, kLpcAcpiCntlOffset);
	if ((curAcpiCntl & kLpcAcpiEnable) != 0 && curPmbase == sSavedLpcPmbase)
		return;

	dprintf("s3: restoring Intel LPC PMBASE/ACPI_CNTL "
		"(0x40: %#" B_PRIx32 "->%#" B_PRIx32
		", 0x44: %#" B_PRIx32 "->%#" B_PRIx32 ")\n",
		curPmbase, sSavedLpcPmbase, curAcpiCntl, sSavedLpcAcpiCntl);
	pci_mech1_write32(0, 31, 0, kLpcPmbaseOffset, sSavedLpcPmbase);
	pci_mech1_write32(0, 31, 0, kLpcAcpiCntlOffset, sSavedLpcAcpiCntl);
}

static inline bool
is_amd_de_cfg_supported()
{
	return gCPU[0].arch.vendor == VENDOR_AMD
		&& gCPU[0].arch.family >= 0x10 && gCPU[0].arch.family != 0x11;
}

static inline void
save_fpu_and_xcr0(S3PerCpuState* state)
{
	asm volatile("clts" : : : "memory");
	if (gHasXsave) {
		uint32 xcrLow = 0;
		uint32 xcrHigh = 0;
		asm volatile("xgetbv" : "=a"(xcrLow), "=d"(xcrHigh) : "c"(0));
		state->xcr0 = ((uint64)xcrHigh << 32) | xcrLow;
		asm volatile("xsave64 %0" : "=m"(state->fpuState)
			: "a"(xcrLow), "d"(xcrHigh) : "memory");
	} else {
		asm volatile("fxsave64 %0" : "=m"(state->fpuState) : : "memory");
	}
}

static inline void
restore_fpu_and_xcr0(const S3PerCpuState* state)
{
	asm volatile("clts" : : : "memory");
	if (gHasXsave) {
		uint32 xcrReg = 0;
		uint64 xcrVal = state->xcr0;
		xsetbv(xcrReg, xcrVal);
		uint32 maskLow = (uint32)state->xcr0;
		uint32 maskHigh = (uint32)(state->xcr0 >> 32);
		asm volatile("xrstor64 %0" : : "m"(state->fpuState),
			"a"(maskLow), "d"(maskHigh) : "memory");
	} else {
		asm volatile("fxrstor64 %0" : : "m"(state->fpuState) : "memory");
	}
}

static void
save_cpu_msrs_and_fpu(S3PerCpuState* state)
{
	state->efer = x86_read_msr(IA32_MSR_EFER);
	state->star = x86_read_msr(IA32_MSR_STAR);
	state->lstar = x86_read_msr(IA32_MSR_LSTAR);
	state->cstar = x86_read_msr(IA32_MSR_CSTAR);
	state->fmask = x86_read_msr(IA32_MSR_FMASK);
	state->fsBase = x86_read_msr(IA32_MSR_FS_BASE);
	state->ctx.gs_base = x86_read_msr(IA32_MSR_GS_BASE);
	state->kernelGsBase = x86_read_msr(IA32_MSR_KERNEL_GS_BASE);
	state->pat = x86_read_msr(IA32_MSR_PAT);
#ifdef _COMPAT_MODE
	state->sysenterCs = x86_read_msr(IA32_MSR_SYSENTER_CS);
	state->sysenterEsp = x86_read_msr(IA32_MSR_SYSENTER_ESP);
	state->sysenterEip = x86_read_msr(IA32_MSR_SYSENTER_EIP);
#endif
	state->hasTscAux = x86_check_feature(IA32_FEATURE_AMD_EXT_RDTSCP,
		FEATURE_EXT_AMD);
	if (state->hasTscAux)
		state->tscAux = x86_read_msr(IA32_MSR_TSC_AUX);
	state->hasTscAdjust = x86_check_feature(IA32_FEATURE_TSC_ADJUST,
		FEATURE_7_EBX);
	if (state->hasTscAdjust)
		state->tscAdjust = x86_read_msr(IA32_MSR_TSC_ADJUST);
	state->hasDeCfg = is_amd_de_cfg_supported();
	if (state->hasDeCfg)
		state->deCfg = x86_read_msr(MSR_F10H_DE_CFG);
	save_fpu_and_xcr0(state);
}

static void
restore_cpu_msrs_and_fpu(const S3PerCpuState* state, int cpu)
{
	x86_write_msr(IA32_MSR_EFER, state->efer);
	x86_write_msr(IA32_MSR_STAR, state->star);
	x86_write_msr(IA32_MSR_LSTAR, state->lstar);
	x86_write_msr(IA32_MSR_CSTAR, state->cstar);
	x86_write_msr(IA32_MSR_FMASK, state->fmask);
	x86_write_msr(IA32_MSR_FS_BASE, state->fsBase);
	x86_write_msr(IA32_MSR_GS_BASE, state->ctx.gs_base);
	x86_write_msr(IA32_MSR_KERNEL_GS_BASE, state->kernelGsBase);
	x86_write_msr(IA32_MSR_PAT, state->pat);
#ifdef _COMPAT_MODE
	x86_write_msr(IA32_MSR_SYSENTER_CS, state->sysenterCs);
	x86_write_msr(IA32_MSR_SYSENTER_ESP, state->sysenterEsp);
	x86_write_msr(IA32_MSR_SYSENTER_EIP, state->sysenterEip);
#endif
	if (state->hasTscAux)
		x86_write_msr(IA32_MSR_TSC_AUX, state->tscAux);
	if (sWakeTscDelta != 0) {
		if (state->hasTscAdjust) {
			x86_write_msr(IA32_MSR_TSC_ADJUST,
				x86_read_msr(IA32_MSR_TSC_ADJUST) + sWakeTscDelta);
		} else {
			x86_write_msr(IA32_MSR_TSC,
				x86_read_msr(IA32_MSR_TSC) + sWakeTscDelta);
		}
	} else if (state->hasTscAdjust) {
		x86_write_msr(IA32_MSR_TSC_ADJUST, state->tscAdjust);
	}
	if (state->hasDeCfg)
		x86_write_msr(MSR_F10H_DE_CFG, state->deCfg);
	asm volatile("wbinvd" : : : "memory");
	x86_write_cr3(x86_read_cr3());
	__x86_patch_errata_percpu(cpu);
	restore_fpu_and_xcr0(state);
}

static uint64*
tss_gdt_entry(const S3CpuContext* ctx)
{
	if ((ctx->tr & 4) != 0 || ctx->gdtr.base == 0)
		return NULL;
	uint16 index = ctx->tr & ~7;
	if (index == 0 || index + 15 > ctx->gdtr.limit)
		return NULL;
	return (uint64*)(ctx->gdtr.base + index);
}

static void
scrub_trampoline()
{
	if (sTrampolineVirt != NULL)
		memset(sTrampolineVirt, 0, S3_TRAMPOLINE_PAGES * B_PAGE_SIZE);
}

static status_t
ensure_trampoline_area()
{
	MutexLocker locker(sS3AllocLock);
	if (sTrampolineArea >= 0)
		return B_OK;

	size_t codeSize = (size_t)(x86_64_s3_trampoline_end - x86_64_s3_trampoline);
	if (codeSize > S3_HDR_OFFSET)
		return B_BUFFER_OVERFLOW;

	virtual_address_restrictions vRestr = {};
	vRestr.address_specification = B_ANY_KERNEL_ADDRESS;
	physical_address_restrictions pRestr = {};
	pRestr.low_address = kS3MinTrampolinePhys;
	pRestr.high_address = kS3MaxTrampolinePhys;
	pRestr.alignment = B_PAGE_SIZE;

	void* address = NULL;
	area_id area = create_area_etc(B_SYSTEM_TEAM, "s3_trampoline",
		S3_TRAMPOLINE_PAGES * B_PAGE_SIZE, B_CONTIGUOUS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, 0, 0, &vRestr, &pRestr,
		&address);
	phys_addr_t phys = 0;
	if (area >= 0) {
		physical_entry entry;
		status_t status = get_memory_map(address,
			S3_TRAMPOLINE_PAGES * B_PAGE_SIZE, &entry, 1);
		if (status != B_OK || entry.size < S3_TRAMPOLINE_PAGES * B_PAGE_SIZE) {
			delete_area(area);
			return status != B_OK ? status : B_NO_MEMORY;
		}
		phys = entry.address;
	} else {
		if (sBootTrampolineUnavailable)
			return B_NO_MEMORY;
		/* Legacy bootloaders leave s3_trampoline_phys == 0. */
		phys = (sBootTrampolinePhys != 0)
			? sBootTrampolinePhys : kS3DefaultFallbackTrampolinePhys;
		area = map_physical_memory("s3_trampoline", phys,
			S3_TRAMPOLINE_PAGES * B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
			B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
		if (area < 0)
			return area;
	}

	sTrampolineArea = area;
	sTrampolineVirt = (uint8*)address;
	sTrampolinePhys = phys;
	device_manager_suspend_trace("s3: trampoline phys=0x%" B_PRIxPHYSADDR
		" virt=%p", sTrampolinePhys, sTrampolineVirt);
	return B_OK;
}

static bool
setup_trampoline(uint64 kernelCr3, uint64 efer)
{
	scrub_trampoline();
	size_t codeSize = (size_t)(x86_64_s3_trampoline_end - x86_64_s3_trampoline);
	memcpy(sTrampolineVirt, x86_64_s3_trampoline, codeSize);

	uint64* pml4 = (uint64*)(sTrampolineVirt + 0x1000);
	uint64* pdpt = (uint64*)(sTrampolineVirt + 0x2000);
	uint64* pd = (uint64*)(sTrampolineVirt + 0x3000);
	const uint64* kernelPml4 = (const uint64*)(KERNEL_PMAP_BASE
		+ (kernelCr3 & 0x000ffffffffff000ULL));

	if (!s3_build_temp_page_tables(pml4, pdpt, pd, kernelPml4,
			(uint64)sTrampolinePhys)) {
		return false;
	}

	S3TrampolineHeader* hdr = (S3TrampolineHeader*)(sTrampolineVirt
		+ S3_HDR_OFFSET);
	hdr->gdt_limit = (uint16)(sizeof(hdr->gdt) - 1);
	hdr->gdt_base = (uint32)(sTrampolinePhys + S3_HDR_OFFSET + S3_HDR_GDT);
	hdr->temp_pml4 = (uint32)(sTrampolinePhys + 0x1000);
	hdr->efer_mask = (uint32)((1U << 8) | (efer & (1ULL << 11)));
	hdr->entry_32 = (uint32)(sTrampolinePhys
		+ (uint64)(x86_64_s3_trampoline_32 - x86_64_s3_trampoline));
	hdr->entry_64 = (uint32)(sTrampolinePhys
		+ (uint64)(x86_64_s3_trampoline_64 - x86_64_s3_trampoline));
	hdr->context_ptr = (uint64)&sCpuState[0].ctx;
	hdr->restore_fn = (uint64)&x86_64_s3_restore_context;
	hdr->gdt[0] = 0ULL;
	hdr->gdt[1] = 0x00cf9a000000ffffULL;
	hdr->gdt[2] = 0x00cf92000000ffffULL;
	hdr->gdt[3] = 0x00af9a000000ffffULL;
	return true;
}

static status_t
enter_acpi_s3(void* cookie)
{
	acpi_module_info* acpi = (acpi_module_info*)cookie;
	s3_clear_tss_busy_bit(tss_gdt_entry(&sCpuState[0].ctx));
	asm volatile("wbinvd" : : : "memory");
	return acpi->enter_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
}

static void
ap_park_for_s3(void* /*cookie*/, int cpu)
{
	if (cpu <= 0 || cpu >= SMP_MAX_CPUS)
		return;
	save_cpu_msrs_and_fpu(&sCpuState[cpu]);
	apic_suspend();
	if (x86_64_s3_save_ap_context(&sCpuState[cpu].ctx) != 0) {
		atomic_set(&sApParked[cpu], 1);
		for (;;)
			asm volatile("cli; hlt" : : : "memory");
	}
	restore_cpu_msrs_and_fpu(&sCpuState[cpu], cpu);
	x86_reload_microcode(cpu);
	apic_resume();
	atomic_set(&sApOnline[cpu], 1);
}

static bool
wait_icr_ready()
{
	for (int i = 0; i < 10000; i++) {
		if (apic_interrupt_delivered())
			return true;
		cpu_pause();
	}
	return false;
}

static status_t
wake_ap(int32 cpu)
{
	S3TrampolineHeader* hdr = (S3TrampolineHeader*)(sTrampolineVirt
		+ S3_HDR_OFFSET);
	s3_clear_tss_busy_bit(tss_gdt_entry(&sCpuState[cpu].ctx));
	hdr->context_ptr = (uint64)&sCpuState[cpu].ctx;
	atomic_set(&sApOnline[cpu], 0);
	asm volatile("mfence" : : : "memory");

	uint32 apicId = x86_get_cpu_apic_id(cpu);
	uint32 vector = (uint32)(sTrampolinePhys >> 12);
	if (!wait_icr_ready())
		return B_TIMED_OUT;
	apic_set_interrupt_command(apicId,
		APIC_DELIVERY_MODE_INIT | APIC_TRIGGER_MODE_LEVEL | (1 << 14));
	spin(10000);
	if (!x2apic_available()) {
		if (!wait_icr_ready())
			return B_TIMED_OUT;
		apic_set_interrupt_command(apicId,
			APIC_DELIVERY_MODE_INIT | APIC_TRIGGER_MODE_LEVEL);
		spin(200);
	}
	if (!wait_icr_ready())
		return B_TIMED_OUT;
	apic_set_interrupt_command(apicId, APIC_DELIVERY_MODE_STARTUP | vector);
	spin(200);
	if (!wait_icr_ready())
		return B_TIMED_OUT;
	apic_set_interrupt_command(apicId, APIC_DELIVERY_MODE_STARTUP | vector);

	for (int i = 0; i < 1000; i++) {
		if (atomic_get(&sApOnline[cpu]) != 0)
			return B_OK;
		spin(1000);
	}
	return B_TIMED_OUT;
}

static void
unwind_acpi_prepare(acpi_module_info* acpi)
{
	if (acpi->leave_sleep_state != NULL)
		acpi->leave_sleep_state(ACPI_POWER_STATE_SLEEP_S3);
	scrub_trampoline();
}

status_t
arch_system_suspend_s3(uint32 timeoutSeconds, uint32 flags, bool* _rtcWoke,
	bool* _apOnline)
{
	if (_rtcWoke != NULL)
		*_rtcWoke = false;
	int32 cpuCount = smp_get_num_cpus();
	if (_apOnline != NULL) {
		for (int32 cpu = 0; cpu < cpuCount; cpu++)
			_apOnline[cpu] = true;
	}

	acpi_module_info* acpi = NULL;
	status_t status = get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi);
	if (status != B_OK)
		return status;

	status = ensure_trampoline_area();
	if (status != B_OK
		|| !setup_trampoline(x86_read_cr3(), x86_read_msr(IA32_MSR_EFER))) {
		scrub_trampoline();
		put_module(B_ACPI_MODULE_NAME);
		return status != B_OK ? status : B_ERROR;
	}

	device_manager_suspend_trace("s3: calling acpi->prepare_sleep_state(S3) "
		"cpus=%" B_PRId32 " flags=%#" B_PRIx32, cpuCount, flags);
	status = acpi->prepare_sleep_state(ACPI_POWER_STATE_SLEEP_S3,
		(void (*)(void))sTrampolineVirt, B_PAGE_SIZE);
	device_manager_suspend_trace("s3: acpi->prepare_sleep_state returned %s",
		strerror(status));
	if (status != B_OK) {
		scrub_trampoline();
		put_module(B_ACPI_MODULE_NAME);
		return status;
	}

	if (timeoutSeconds > 0) {
		device_manager_suspend_trace("s3: setting RTC wake alarm %" B_PRIu32
			" s", timeoutSeconds);
		status = arch_rtc_set_wake_alarm(timeoutSeconds);
		device_manager_suspend_trace("s3: arch_rtc_set_wake_alarm returned %s",
			strerror(status));
		if (status != B_OK) {
			unwind_acpi_prepare(acpi);
			put_module(B_ACPI_MODULE_NAME);
			return status;
		}
	}

	bool parked[SMP_MAX_CPUS] = {};
	bool allParked = true;
	int32 parkedCount = 0;
	for (int32 cpu = 1; cpu < cpuCount; cpu++) {
		atomic_set(&sApParked[cpu], 0);
		atomic_set(&sApOnline[cpu], 0);
	}
	for (int32 cpu = 1; cpu < cpuCount; cpu++)
		call_single_cpu((uint32)cpu, ap_park_for_s3, NULL);
	for (int32 cpu = 1; cpu < cpuCount; cpu++) {
		for (int i = 0; i < 1000 && atomic_get(&sApParked[cpu]) == 0; i++)
			spin(1000);
		parked[cpu] = (atomic_get(&sApParked[cpu]) != 0);
		if (parked[cpu])
			parkedCount++;
		else
			allParked = false;
	}
	device_manager_suspend_trace("s3: AP park done allParked=%d "
		"parked=%" B_PRId32 "/%" B_PRId32,
		allParked ? 1 : 0, parkedCount, cpuCount > 1 ? cpuCount - 1 : 0);

	if (!allParked) {
		for (int32 cpu = 1; cpu < cpuCount; cpu++) {
			if (!parked[cpu])
				continue;
			status_t apStatus = wake_ap(cpu);
			if (apStatus != B_OK) {
				if (_apOnline != NULL) {
					for (int32 j = cpu; j < cpuCount; j++)
						_apOnline[j] = !parked[j];
				}
				break;
			}
		}
		if (timeoutSeconds > 0)
			arch_rtc_clear_wake_alarm();
		unwind_acpi_prepare(acpi);
		put_module(B_ACPI_MODULE_NAME);
		return B_TIMED_OUT;
	}

	cpu_status irqs = disable_interrupts();
	save_cpu_msrs_and_fpu(&sCpuState[0]);
	save_intel_lpc_acpi();
	sSavedBspTsc = x86_read_msr(IA32_MSR_TSC);
	sWakeTscDelta = 0;
	status_t ioapicStatus = ioapic_suspend();
	apic_suspend();

	bool wokeFromS3 = false;
	if ((flags & SYSTEM_SUSPEND_S3_TEST_PLATFORM) != 0) {
		device_manager_suspend_trace(
			"s3: test-platform: skipping AcpiEnterSleepState(3)");
		status = B_OK;
		wokeFromS3 = true;
	} else {
		status = x86_64_s3_save_and_sleep(&sCpuState[0].ctx, enter_acpi_s3,
			acpi);
		wokeFromS3 = (status == B_OK);
		if (!wokeFromS3)
			s3_set_tss_busy_bit(tss_gdt_entry(&sCpuState[0].ctx));
	}
	if (wokeFromS3) {
		restore_intel_lpc_acpi_if_needed();
		uint64 nowTsc = x86_read_msr(IA32_MSR_TSC);
		int64 delta = (int64)(sSavedBspTsc - nowTsc);
		if (delta > 0)
			sWakeTscDelta = (uint64)delta;
	}

	restore_cpu_msrs_and_fpu(&sCpuState[0], 0);
	if (wokeFromS3)
		x86_reload_microcode(0);
	if (ioapicStatus == B_OK)
		ioapic_resume();
	apic_resume();

	int32 wokenCount = 0;
	for (int32 cpu = 1; cpu < cpuCount; cpu++) {
		if (!parked[cpu])
			continue;
		status_t apStatus = wake_ap(cpu);
		if (apStatus != B_OK) {
			device_manager_suspend_trace("s3: AP %" B_PRId32
				" wake failed: %s", cpu, strerror(apStatus));
			if (_apOnline != NULL) {
				for (int32 j = cpu; j < cpuCount; j++)
					_apOnline[j] = false;
			}
			break;
		}
		wokenCount++;
	}
	device_manager_suspend_trace("s3: wake_ap done woken=%" B_PRId32
		"/%" B_PRId32 " ioapic=%s",
		wokenCount, parkedCount, strerror(ioapicStatus));

	scrub_trampoline();
	arch_timer_set_hardware_timer(1000);
	restore_interrupts(irqs);

	if (acpi->leave_sleep_state != NULL) {
		status_t leaveStatus = acpi->leave_sleep_state(
			ACPI_POWER_STATE_SLEEP_S3);
		device_manager_suspend_trace("s3: acpi->leave_sleep_state returned %s",
			strerror(leaveStatus));
	}
	if (timeoutSeconds > 0) {
		bool alarmFired = arch_rtc_clear_wake_alarm();
		if (_rtcWoke != NULL)
			*_rtcWoke = alarmFired;
	}

	put_module(B_ACPI_MODULE_NAME);
	return status;
}
