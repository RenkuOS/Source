/*
 * Copyright 2019-2021 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *   Alexander von Gluck IV <kallisti5@unixzen.com>
 */

#include <arch_cpu_defs.h>
#include <arch_dtb.h>
#include <arch_smp.h>
#include <boot/platform.h>
#include <boot/stage2.h>

extern "C" {
#include <libfdt.h>
}

#include "dtb.h"
#include "efi_platform.h"


const struct supported_interrupt_controllers {
	const char*	dtb_compat;
	const char*	kind;
} kSupportedInterruptControllers[] = {
	{ "arm,cortex-a9-gic", INTC_KIND_GICV1 },
	{ "arm,cortex-a15-gic", INTC_KIND_GICV2 },
	{ "arm,gic-400", INTC_KIND_GICV2 },
	{ "ti,omap3-intc", INTC_KIND_OMAP3 },
	{ "marvell,pxa-intc", INTC_KIND_PXA },
	{ "allwinner,sun4i-a10-ic", INTC_KIND_SUN4I },
};


const struct supported_timers {
	const char* dtb_compat;
	const char* kind;
} kSupportedTimers[] = {
	{ "arm,armv7-timer",	TIMER_KIND_ARMV7 },
	{ "ti,omap3430-timer",	TIMER_KIND_OMAP3 },
	{ "marvell,pxa-timers",	TIMER_KIND_PXA },
	{ "nvidia,tegra20-timer",	TIMER_KIND_TEGRA },
};


// The Cortex-A9 private timer (TWD) exists on every Cortex-A9 MPCore, but is
// only used when the device tree offers no better (SoC specific) timer.
static addr_range sTWDRegs;
static uint32 sTWDInterrupt;
static bool sHasTWD = false;

// the outer cache controller, if any
static addr_range sL2Regs;

// Tegra20 USB controllers and the clock and reset controller, to stop any
// controller the firmware left running before the kernel takes over memory
static addr_range sTegraUSBRegs[3];
static uint32 sTegraUSBCount;
static addr_range sTegraCARRegs;
static addr_range sTegraGPIORegs;
// GPIOs to drive active to switch a radio on (Tegra GPIO number, active low)
static struct {
	uint32 pin;
	bool activeLow;
} sRadioGPIOs[4];
static uint32 sRadioGPIOCount;
static bool sIsAC100;


/*!	The TWD runs at PERIPHCLK, whose rate the device tree usually doesn't
	describe, so measure it against the firmware's Stall().
*/
static uint32
calibrate_twd(addr_t base)
{
	enum { kLoad = 0, kCounter = 1, kControl = 2, kInterruptStatus = 3 };
	volatile uint32* twd = (volatile uint32*)base;
	const uint32 kCalibrationTime = 10000; // µs

	twd[kControl] = 0;
	twd[kLoad] = 0xffffffff;
	twd[kControl] = 1; // enabled, single shot, no interrupt, prescaler 0
	uint32 start = twd[kCounter];
	kBootServices->Stall(kCalibrationTime);
	uint32 end = twd[kCounter];
	twd[kControl] = 0;
	twd[kInterruptStatus] = 1;

	return (uint32)((uint64)(start - end) * 1000000 / kCalibrationTime);
}


void
arch_handle_fdt(const void* fdt, int node)
{
	const char* deviceType = (const char*)fdt_getprop(fdt, node,
		"device_type", NULL);

	if (deviceType != NULL) {
		if (strcmp(deviceType, "cpu") == 0) {
			platform_cpu_info* info;
			arch_smp_register_cpu(&info);
			if (info == NULL)
				return;
			info->id = fdt32_to_cpu(*(uint32*)fdt_getprop(fdt, node,
				"reg", NULL));
			const char* enableMethod = (const char*)fdt_getprop(fdt, node,
				"enable-method", NULL);
			info->psci = enableMethod != NULL
				&& strcmp(enableMethod, "psci") == 0;
			dprintf("cpu\n");
			dprintf("  id: %" B_PRIu32 "%s\n", info->id,
				info->psci ? ", PSCI" : "");

		}
	}

	int compatibleLen;
	const char* compatible = (const char*)fdt_getprop(fdt, node,
		"compatible", &compatibleLen);

	if (compatible == NULL)
		return;

	if (dtb_has_fdt_string(compatible, compatibleLen, "arm,psci")
		|| dtb_has_fdt_string(compatible, compatibleLen, "arm,psci-0.2")
		|| dtb_has_fdt_string(compatible, compatibleLen, "arm,psci-1.0")) {
		const char* method = (const char*)fdt_getprop(fdt, node, "method",
			NULL);
		if (method != NULL)
			arch_smp_set_psci_method(method);
	}

	intc_info &interrupt_controller = gKernelArgs.arch_args.interrupt_controller;
	if (interrupt_controller.kind[0] == 0) {
		for (uint32 i = 0; i < B_COUNT_OF(kSupportedInterruptControllers); i++) {
			if (dtb_has_fdt_string(compatible, compatibleLen,
				kSupportedInterruptControllers[i].dtb_compat)) {

				memcpy(interrupt_controller.kind, kSupportedInterruptControllers[i].kind,
					sizeof(interrupt_controller.kind));

				dtb_get_reg(fdt, node, 0, interrupt_controller.regs1);
				dtb_get_reg(fdt, node, 1, interrupt_controller.regs2);
			}
		}
	}

	if (!sHasTWD && dtb_has_fdt_string(compatible, compatibleLen,
			"arm,cortex-a9-twd-timer")) {
		dtb_get_reg(fdt, node, 0, sTWDRegs);
		sTWDInterrupt = dtb_get_interrupt(fdt, node);
		sHasTWD = true;
	}

	if (sTegraUSBCount < B_COUNT_OF(sTegraUSBRegs)
		&& dtb_has_fdt_string(compatible, compatibleLen, "nvidia,tegra20-ehci")) {
		dtb_get_reg(fdt, node, 0, sTegraUSBRegs[sTegraUSBCount++]);
	}
	if (sTegraCARRegs.start == 0
		&& dtb_has_fdt_string(compatible, compatibleLen, "nvidia,tegra20-car")) {
		dtb_get_reg(fdt, node, 0, sTegraCARRegs);
	}
	// the second CPU of a Tegra 2 is started through it and the clock and
	// reset controller
	if (dtb_has_fdt_string(compatible, compatibleLen, "nvidia,tegra20-flowctrl")) {
		addr_range flow;
		dtb_get_reg(fdt, node, 0, flow);
		arch_smp_set_tegra20((addr_t)flow.start);
	}
	if (sTegraGPIORegs.start == 0
		&& dtb_has_fdt_string(compatible, compatibleLen, "nvidia,tegra20-gpio")) {
		dtb_get_reg(fdt, node, 0, sTegraGPIORegs);
	}
	// U-Boot's own device tree of the Toshiba AC100 has no rfkill node: use
	// the GPIOs of Linux' one (reset PD1, shutdown PK5, both active high)
	if (dtb_has_fdt_string(compatible, compatibleLen, "compal,paz00"))
		sIsAC100 = true;

	// the wireless module stays in reset and powered down until its reset
	// and shutdown GPIOs are driven active (cells: controller, pin, flags)
	if (dtb_has_fdt_string(compatible, compatibleLen, "rfkill-gpio")) {
		static const char* const kProperties[] = { "reset-gpios",
			"shutdown-gpios" };
		for (uint32 i = 0; i < B_COUNT_OF(kProperties); i++) {
			int length;
			const uint32* cells = (const uint32*)fdt_getprop(fdt, node,
				kProperties[i], &length);
			if (cells == NULL || length < 12
				|| sRadioGPIOCount >= B_COUNT_OF(sRadioGPIOs)) {
				continue;
			}
			sRadioGPIOs[sRadioGPIOCount].pin = fdt32_to_cpu(cells[1]);
			sRadioGPIOs[sRadioGPIOCount].activeLow
				= (fdt32_to_cpu(cells[2]) & 1) != 0;
			sRadioGPIOCount++;
		}
	}

	// the kernel resets the machine through it
	if (gKernelArgs.arch_args.pmc.start == 0
		&& dtb_has_fdt_string(compatible, compatibleLen, "nvidia,tegra20-pmc")) {
		dtb_get_reg(fdt, node, 0, gKernelArgs.arch_args.pmc);
	}
	if (gKernelArgs.arch_args.rtc.start == 0
		&& dtb_has_fdt_string(compatible, compatibleLen, "nvidia,tegra20-rtc")) {
		dtb_get_reg(fdt, node, 0, gKernelArgs.arch_args.rtc);
	}
	// the power management IC behind it has the battery backed clock
	if (gKernelArgs.arch_args.pmicI2C.start == 0
		&& dtb_has_fdt_string(compatible, compatibleLen,
			"nvidia,tegra20-i2c-dvc")) {
		dtb_get_reg(fdt, node, 0, gKernelArgs.arch_args.pmicI2C);
	}

	if (sL2Regs.start == 0 && dtb_has_fdt_string(compatible, compatibleLen,
			"arm,pl310-cache")) {
		dtb_get_reg(fdt, node, 0, sL2Regs);
		gKernelArgs.arch_args.l2Cache = sL2Regs;

		// <read write setup> cycles, as the latency registers want them
		static const char* const kLatencies[] = { "arm,tag-latency",
			"arm,data-latency" };
		uint32* registers[] = { &gKernelArgs.arch_args.l2TagLatency,
			&gKernelArgs.arch_args.l2DataLatency };
		for (uint32 i = 0; i < 2; i++) {
			int length;
			const uint32* cells = (const uint32*)fdt_getprop(fdt, node,
				kLatencies[i], &length);
			if (cells == NULL || length < 12)
				continue;
			uint32 read = fdt32_to_cpu(cells[0]);
			uint32 write = fdt32_to_cpu(cells[1]);
			uint32 setup = fdt32_to_cpu(cells[2]);
			if (read == 0 || write == 0 || setup == 0)
				continue;
			*registers[i] = ((setup - 1) & 7) | (((read - 1) & 7) << 4)
				| (((write - 1) & 7) << 8);
		}
	}

	boot_timer_info &timer = gKernelArgs.arch_args.timer;
	if (timer.kind[0] == 0) {
		for (uint32 i = 0; i < B_COUNT_OF(kSupportedTimers); i++) {
			if (dtb_has_fdt_string(compatible, compatibleLen,
				kSupportedTimers[i].dtb_compat)) {

				memcpy(timer.kind, kSupportedTimers[i].kind,
					sizeof(timer.kind));

				dtb_get_reg(fdt, node, 0, timer.regs);
				timer.interrupt = dtb_get_interrupt(fdt, node);
			}
		}
	}
}


/*!	Stops the Tegra20 USB controllers the firmware left running: an active
	controller keeps writing transfer descriptors into memory the kernel will
	reuse. Must be called while the boot services are still available.
*/
void
arch_quiesce_usb(void)
{
	// clock enable bit / reset bit per controller (USBD, USB2, USB3)
	static const struct {
		uint32 base;
		uint32 enableRegister;
		uint32 resetRegister;
		uint32 bit;
	} kClocks[] = {
		{ 0xc5000000, 0x10, 0x04, 22 },
		{ 0xc5004000, 0x14, 0x08, 26 },
		{ 0xc5008000, 0x14, 0x08, 27 },
	};

	if (sTegraCARRegs.start == 0)
		return;

	for (uint32 i = 0; i < sTegraUSBCount; i++) {
		addr_t base = (addr_t)sTegraUSBRegs[i].start;
		uint32 slot = 3;
		for (uint32 j = 0; j < B_COUNT_OF(kClocks); j++) {
			if (kClocks[j].base == base)
				slot = j;
		}
		if (slot == 3)
			continue;

		addr_t car = (addr_t)sTegraCARRegs.start;
		uint32 enabled = *(volatile uint32*)(car + kClocks[slot].enableRegister);
		uint32 reset = *(volatile uint32*)(car + kClocks[slot].resetRegister);
		uint32 mask = 1U << kClocks[slot].bit;
		if ((enabled & mask) == 0 || (reset & mask) != 0) {
			dprintf("USB %#lx: clock off or in reset\n", base);
			continue;
		}

		addr_t capabilities = base + 0x100;
		addr_t operational = capabilities
			+ (*(volatile uint32*)capabilities & 0xff);
		volatile uint32* command = (volatile uint32*)operational;
		volatile uint32* status = (volatile uint32*)(operational + 4);
		uint32 mode = *(volatile uint32*)(operational + 0x68) & 3;
		dprintf("USB %#lx: USBCMD %#" B_PRIx32 ", USBSTS %#" B_PRIx32
			", mode %" B_PRIu32 "\n", base, *command, *status, mode);

		// stop the schedules, then the controller
		*command &= ~0x30U;
		for (int k = 0; k < 100 && (*status & 0xc000) != 0; k++)
			kBootServices->Stall(20);
		*command &= ~1U;
		for (int k = 0; k < 100 && (*status & 0x1000) == 0; k++)
			kBootServices->Stall(20);
		dprintf("USB %#lx: stopped, USBSTS %#" B_PRIx32 "\n", base, *status);
	}
}


/*!	Switches the radios of rfkill-gpio nodes on, as Linux does when they are
	not blocked: drives their GPIOs active, as outputs in GPIO mode.
*/
static void
enable_radio_gpios(void)
{
	if (sTegraGPIORegs.start == 0)
		return;

	if (sRadioGPIOCount == 0 && sIsAC100) {
		sRadioGPIOs[0].pin = 25;
		sRadioGPIOs[0].activeLow = false;
		sRadioGPIOs[1].pin = 85;
		sRadioGPIOs[1].activeLow = false;
		sRadioGPIOCount = 2;
	}

	for (uint32 i = 0; i < sRadioGPIOCount; i++) {
		uint32 pin = sRadioGPIOs[i].pin;
		// 32 GPIOs per bank, 8 per port; the masked registers at 0x800 take
		// the bits to change in their upper byte
		addr_t port = (addr_t)sTegraGPIORegs.start + (pin / 32) * 0x80
			+ ((pin % 32) / 8) * 4;
		uint32 bit = 1U << (pin % 8);
		uint32 value = sRadioGPIOs[i].activeLow ? 0 : bit;
		*(volatile uint32*)(port + 0x820) = (bit << 8) | value;	// output
		*(volatile uint32*)(port + 0x810) = (bit << 8) | bit;	// enable
		*(volatile uint32*)(port + 0x800) = (bit << 8) | bit;	// GPIO mode
		dprintf("radio: GPIO %" B_PRIu32 " set %s\n", pin,
			value != 0 ? "high" : "low");
	}
}


void
arch_dtb_set_kernel_args(void)
{
	enable_radio_gpios();
	intc_info &interrupt_controller = gKernelArgs.arch_args.interrupt_controller;
	dprintf("Chosen interrupt controller:\n");
	if (interrupt_controller.kind[0] == 0) {
		dprintf("kind: None!\n");
	} else {
		dprintf("  kind: %s\n", interrupt_controller.kind);
		dprintf("  regs: %#" B_PRIx64 ", %#" B_PRIx64 "\n",
			interrupt_controller.regs1.start,
			interrupt_controller.regs1.size);
		dprintf("        %#" B_PRIx64 ", %#" B_PRIx64 "\n",
			interrupt_controller.regs2.start,
			interrupt_controller.regs2.size);
	}

	boot_timer_info &timer = gKernelArgs.arch_args.timer;
	if (timer.kind[0] == 0 && sHasTWD) {
		strlcpy(timer.kind, TIMER_KIND_A9_TWD, sizeof(timer.kind));
		timer.regs = sTWDRegs;
		timer.interrupt = sTWDInterrupt;
		gKernelArgs.arch_args.timerFrequency = calibrate_twd(sTWDRegs.start);
	} else if (sHasTWD) {
		// the private timers give each CPU of a multiprocessor its own events
		gKernelArgs.arch_args.twd = sTWDRegs;
		gKernelArgs.arch_args.twdInterrupt = sTWDInterrupt;
		gKernelArgs.arch_args.timerFrequency = calibrate_twd(sTWDRegs.start);
		dprintf("Private timers: %#" B_PRIx64 ", IRQ %" B_PRIu32 ", %" B_PRIu32
			" Hz\n", sTWDRegs.start, sTWDInterrupt,
			gKernelArgs.arch_args.timerFrequency);
	}

	dprintf("Chosen timer:\n");
	if (timer.kind[0] == 0) {
		dprintf("kind: None!\n");
	} else {
		dprintf("  kind: %s\n", timer.kind);
		dprintf("  regs: %#" B_PRIx64 ", %#" B_PRIx64 "\n",
			timer.regs.start,
			timer.regs.size);
		dprintf("  irq: %" B_PRIu32 "\n", timer.interrupt);
		if (gKernelArgs.arch_args.timerFrequency != 0) {
			dprintf("  frequency: %" B_PRIu32 " Hz\n",
				gKernelArgs.arch_args.timerFrequency);
		}
	}
}
