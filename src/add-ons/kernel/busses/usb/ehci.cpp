/*
 * Copyright 2006-2011, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Lotz <mmlr@mlotz.ch>
 *		Jérôme Duval <korli@users.berlios.de>
 */


#include <stdio.h>

#include <driver_settings.h>
#include <ByteOrder.h>
#include <bus/FDT.h>
#include <bus/PCI.h>
#include <USB3.h>
#include <KernelExport.h>
#include <debug.h>
#include <util/AutoLock.h>

#include "ehci.h"


// How long the cleanup thread gathers unlinked queue heads before it asks the
// controller whether it is done with them.
static const bigtime_t kCleanupDelay = 2000;


#define CALLED(x...)	TRACE_MODULE("CALLED %s\n", __PRETTY_FUNCTION__)

#define USB_MODULE_NAME	"ehci"


device_manager_info* gDeviceManager;
static usb_for_controller_interface* gUSB;


#define EHCI_PCI_DEVICE_MODULE_NAME "busses/usb/ehci/pci/driver_v1"
#define EHCI_PCI_USB_BUS_MODULE_NAME "busses/usb/ehci/device_v1"


typedef struct {
	EHCI* ehci;
	pci_device_module_info* pci;
	pci_device* device;

	pci_info pciinfo;

	device_node* node;
	device_node* driver_node;

	// for controllers on a device tree (FDT) bus
	bool is_fdt;
	phys_addr_t registers;
	size_t registers_size;
	size_t capability_offset;
	uint32 irq;
	uint32 flags;
} ehci_pci_sim_info;


// #pragma mark - NVIDIA Tegra 2 UTMI PHY


#define TEGRA20_CAR_BASE				0x60006000
#define TEGRA20_AHB_BASE				0x6000c000
#define TEGRA20_AHB_REGISTERS			0x004	// the TRM's offsets start here
#define AHB_ARBITRATION_PRIORITY_CTRL	0x004
#define AHB_PRIORITY_WEIGHT(x)			((uint32)(x) << 29)
#define AHB_GIZMO_AHB_MEM				0x00c
#define AHB_GIZMO_ENB_FAST_REARBITRATE	(1 << 2)
#define AHB_GIZMO_IMMEDIATE				(1 << 18)
#define AHB_PREFETCH_ENABLE				(1U << 31)
#define AHB_PREFETCH_MST_ID(x)			((uint32)(x) << 26)
#define AHB_PREFETCH_MST_ID_MASK		(0x1fU << 26)
#define AHB_PREFETCH_ADDR_BNDRY(x)		((uint32)(x) << 21)
#define AHB_PREFETCH_INACTIVITY_TIMEOUT(x)	((uint32)(x) & 0xffff)
// these change single bits: other drivers use the same registers
#define TEGRA_CAR_RST_DEV_SET(bank)		(0x300 + (bank) * 8)
#define TEGRA_CAR_RST_DEV_CLR(bank)		(0x304 + (bank) * 8)
#define TEGRA_CAR_CLK_ENB_SET(bank)		(0x320 + (bank) * 8)
#define TEGRA_CAR_OSC_CTRL				0x50
#define TEGRA_CLOCK_USBD				22
	// the first controller, which also holds the shared UTMI pad registers

// controller registers, from the start of the controller
#define TEGRA_USB_ICUSB_CTRL			0x16c
#define TEGRA_USB_PORTSC1				0x184
#define TEGRA_USB_SUSP_CTRL				0x400
#define TEGRA_USB_PHY_VBUS_SENSORS		0x404
#define TEGRA_UTMIP_PLL_CFG1			0x804
#define TEGRA_UTMIP_XCVR_CFG0			0x808
#define TEGRA_UTMIP_BIAS_CFG0			0x80c
#define TEGRA_UTMIP_HSRX_CFG0			0x810
#define TEGRA_UTMIP_HSRX_CFG1			0x814
#define TEGRA_UTMIP_TX_CFG0				0x820
#define TEGRA_UTMIP_MISC_CFG1			0x828
#define TEGRA_UTMIP_DEBOUNCE_CFG0		0x82c
#define TEGRA_UTMIP_BAT_CHRG_CFG0		0x830
#define TEGRA_UTMIP_SPARE_CFG0			0x834
#define TEGRA_UTMIP_XCVR_CFG1			0x838
#define TEGRA_UTMIP_BIAS_CFG1			0x83c

#define UTMIP_PHY_ENB					(1 << 12)
#define UTMIP_RESET						(1 << 11)
#define USB_PHY_CLK_VALID				(1 << 7)
#define VBUS_B_SESS_VLD_SW_VALUE		(1 << 12)
#define VBUS_B_SESS_VLD_SW_EN			(1 << 11)
#define UTMIP_PHY_XTAL_CLOCKEN			(1 << 30)
#define UTMIP_OTGPD						(1 << 11)
#define UTMIP_BIASPD					(1 << 10)
#define UTMIP_FS_PREAMBLE_J				(1 << 19)
#define UTMIP_PD_CHRG					(1 << 0)
#define FUSE_SETUP_SEL					(1 << 3)
#define UTMIP_XCVR_LSBIAS_SE			(1 << 21)
#define UTMIP_FORCE_PD_POWERDOWN		(1 << 14)
#define UTMIP_FORCE_PD2_POWERDOWN		(1 << 16)
#define UTMIP_FORCE_PDZI_POWERDOWN		(1 << 18)
#define UTMIP_FORCE_PDDISC_POWERDOWN	(1 << 0)
#define UTMIP_FORCE_PDCHRP_POWERDOWN	(1 << 2)
#define UTMIP_FORCE_PDDR_POWERDOWN		(1 << 4)
#define IC_ENB1							(1 << 3)
#define UTMIP_XCVR_SETUP(x)				((x) & 0xf)
#define UTMIP_XCVR_SETUP_MSB(x)			((((x) & 0x70) >> 4) << 22)
#define UTMIP_XCVR_LSRSLEW(x)			(((x) & 0x3) << 8)
#define UTMIP_XCVR_LSFSLEW(x)			(((x) & 0x3) << 10)
#define UTMIP_XCVR_TERM_RANGE_ADJ(x)	(((x) & 0xf) << 18)
#define TEGRA_PORTSC_PTS_MASK			(3U << 30)
#define TEGRA_PORTSC_STS				(1 << 29)

// ULPI (USB2 with an external PHY)
#define TEGRA20_APB_MISC_BASE			0x70000000
#define TEGRA20_GPIO_BASE				0x6000d000
#define TEGRA_CAR_PLLP_OUTB				0x0a8
#define TEGRA_CAR_SCLK_BURST_POLICY		0x028
#define TEGRA_SCLK_SOURCE_PLLP_OUT4		2
#define TEGRA_SCLK_SOURCE_PLLP_OUT3		3
#define TEGRA_CLOCK_CDEV2				(64 + 29)	// CLK_ENB_DEV2_OUT
#define TEGRA_TRISTATE_REG_A			0x014
#define TEGRA_TRISTATE_REG_B			0x018
#define TEGRA_TRISTATE_REG_D			0x020
#define TEGRA_PIN_MUX_CTL_A				0x080
#define TEGRA_PIN_MUX_CTL_C				0x088
#define TEGRA_GPIO_REG(gpio, reg)		(((gpio) / 32) * 0x80 \
	+ (((gpio) / 8) % 4) * 4 + (reg))
#define TEGRA_GPIO_MSK_CNF				0x800
#define TEGRA_GPIO_MSK_OE				0x810
#define TEGRA_GPIO_MSK_OUT				0x820
#define TEGRA_USB_ULPI_VIEWPORT			0x170
#define TEGRA_ULPI_TIMING_CTRL_0		0x424
#define TEGRA_ULPI_TIMING_CTRL_1		0x428
#define USB_SUSP_CLR					(1 << 5)
#define ULPI_PHY_ENB					(1 << 13)
#define UHSIC_RESET						(1 << 14)
#define ULPI_OUTPUT_PINMUX_BYP			(1 << 10)
#define ULPI_CLKOUT_PINMUX_BYP			(1 << 11)
#define ULPI_DATA_TRIMMER_LOAD			(1 << 0)
#define ULPI_DATA_TRIMMER_SEL(x)		(((x) & 0x7) << 1)
#define ULPI_STPDIRNXT_TRIMMER_LOAD		(1 << 16)
#define ULPI_STPDIRNXT_TRIMMER_SEL(x)	(((x) & 0x7) << 17)
#define ULPI_DIR_TRIMMER_LOAD			(1 << 24)
#define ULPI_DIR_TRIMMER_SEL(x)			(((x) & 0x7) << 25)
#define ULPI_VIEW_WAKEUP				(1U << 31)
#define ULPI_VIEW_RUN					(1 << 30)
#define ULPI_VIEW_WRITE					(1 << 29)
#define ULPI_VIEW_ADDR(x)				(((x) & 0xff) << 16)

// PLL-U delays per oscillator frequency (OSC_CTRL[31:30]: 13, 19.2, 12 and
// 26 MHz): enable delay, stable count, active delay, crystal frequency count,
// debounce time, bias time
static const uint32 kTegra20UTMITimings[4][6] = {
	{ 0x02, 0x33, 0x05, 0x7f, 0x7ef4, 5 },
	{ 0x03, 0x4b, 0x06, 0xbb, 0xbb80, 7 },
	{ 0x02, 0x2f, 0x04, 0x76, 0x7530, 5 },
	{ 0x04, 0x66, 0x09, 0xfe, 0xfde8, 9 },
};


// The controllers share the pads, the pin multiplexer, clocks and the AHB
// settings: one is set up at a time. The registers for pins and the AHB have
// no variants that change single bits, unlike those for clocks and resets, and
// other drivers change pins in three of them: tegra_audio in TRISTATE_A and
// PIN_MUX_CTL_C, nvec in TRISTATE_D. This lock doesn't cover them, but all of
// it happens in init_driver() hooks, which the device manager calls one at a
// time. A driver that changes pins later than that needs a common lock.
static mutex sTegraSetupLock = MUTEX_INITIALIZER("tegra usb setup");


static inline void
tegra_set_bits(volatile uint32* reg, uint32 mask, uint32 value)
{
	*reg = (*reg & ~mask) | value;
}


/*!	The AHB settings the Tegra 2 TRM asks for before a USB controller runs
	(26.3.6 "Performance Settings for USB Controllers"): fast re-arbitration
	on the memory port, IMMEDIATE on the controller's gizmo, the controller
	as a high priority master with weight 7, and a prefetch channel for it.
	Without them the controller can lose the bus to other masters for long
	enough to miss split transaction slots.
*/
static void
tegra20_usb_ahb_setup(phys_addr_t registers)
{
	// gizmo register, AHB master number, prefetch channel register
	uint32 gizmo, master, prefetch;
	switch (registers) {
		case 0xc5000000:
			gizmo = 0x01c; master = 6; prefetch = 0x0f0;	// USB1, CFG2
			break;
		case 0xc5004000:
			gizmo = 0x078; master = 18; prefetch = 0x0e4;	// USB2, CFG4
			break;
		case 0xc5008000:
			gizmo = 0x07c; master = 17; prefetch = 0x0e0;	// USB3, CFG3
			break;
		default:
			return;
	}

	void* address;
	area_id area = map_physical_memory("tegra ahb", TEGRA20_AHB_BASE,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &address);
	if (area < B_OK)
		return;
#define AHB_REG(offset) \
	((volatile uint32*)((uint8*)address + TEGRA20_AHB_REGISTERS + (offset)))

	tegra_set_bits(AHB_REG(AHB_GIZMO_AHB_MEM), AHB_GIZMO_ENB_FAST_REARBITRATE,
		AHB_GIZMO_ENB_FAST_REARBITRATE);
	tegra_set_bits(AHB_REG(gizmo), AHB_GIZMO_IMMEDIATE, AHB_GIZMO_IMMEDIATE);
	tegra_set_bits(AHB_REG(AHB_ARBITRATION_PRIORITY_CTRL),
		AHB_PRIORITY_WEIGHT(7) | (1U << master),
		AHB_PRIORITY_WEIGHT(7) | (1U << master));
	// 64 KB boundary, the inactivity timeout the TRM asks for
	*AHB_REG(prefetch) = AHB_PREFETCH_ENABLE | AHB_PREFETCH_MST_ID(master)
		| AHB_PREFETCH_ADDR_BNDRY(12) | AHB_PREFETCH_INACTIVITY_TIMEOUT(0x800);

#undef AHB_REG
	delete_area(area);
}


static status_t
tegra_ulpi_wait(volatile uint32* view, uint32 mask)
{
	bigtime_t start = system_time();
	while ((*view & mask) != 0) {
		if (system_time() - start > 2000)
			return B_TIMED_OUT;
		spin(1);
	}
	return B_OK;
}


//!	Reads a register of the external PHY through the ULPI viewport.
static int32
tegra_ulpi_read(volatile uint32* view, uint8 reg)
{
	*view = ULPI_VIEW_WAKEUP | ULPI_VIEW_WRITE;
	if (tegra_ulpi_wait(view, ULPI_VIEW_WAKEUP) != B_OK)
		return B_TIMED_OUT;
	*view = ULPI_VIEW_RUN | ULPI_VIEW_ADDR(reg);
	if (tegra_ulpi_wait(view, ULPI_VIEW_RUN) != B_OK)
		return B_TIMED_OUT;
	return (*view >> 8) & 0xff;
}


static status_t
tegra_ulpi_write(volatile uint32* view, uint8 reg, uint8 value)
{
	*view = ULPI_VIEW_WAKEUP | ULPI_VIEW_WRITE;
	if (tegra_ulpi_wait(view, ULPI_VIEW_WAKEUP) != B_OK)
		return B_TIMED_OUT;
	*view = ULPI_VIEW_RUN | ULPI_VIEW_WRITE | ULPI_VIEW_ADDR(reg) | value;
	return tegra_ulpi_wait(view, ULPI_VIEW_RUN);
}


/*!	Returns the reset GPIO of the external ULPI PHY ("nvidia,phy-reset-gpio"
	of the node "nvidia,phy" points to), or -1.
*/
static int32
tegra_ulpi_reset_gpio(fdt_device_module_info* fdt, fdt_device* fdtDevice,
	bool* _activeLow)
{
	// older device trees have the GPIO in the controller's node
	int length;
	const uint32* gpio = (const uint32*)fdt->get_prop(fdtDevice,
		"nvidia,phy-reset-gpio", &length);
	if (gpio != NULL && length >= 12) {
		*_activeLow = (B_BENDIAN_TO_HOST_INT32(gpio[2]) & 1) != 0;
		return B_BENDIAN_TO_HOST_INT32(gpio[1]);
	}

	const uint32* phy = (const uint32*)fdt->get_prop(fdtDevice, "nvidia,phy",
		&length);
	if (phy == NULL || length < 4)
		return -1;

	device_node* busNode = fdt->get_bus(fdtDevice);
	fdt_bus_module_info* busModule;
	struct fdt_bus* bus;
	if (busNode == NULL || gDeviceManager->get_driver(busNode,
			(driver_module_info**)&busModule, (void**)&bus) != B_OK) {
		return -1;
	}
	device_node* phyNode = busModule->node_by_phandle(bus,
		B_BENDIAN_TO_HOST_INT32(phy[0]));
	if (phyNode == NULL)
		return -1;

	// nothing may have initialized a driver for the PHY's node
	gpio = (const uint32*)fdt->get_node_prop(phyNode, "nvidia,phy-reset-gpio",
		&length);
	if (gpio == NULL || length < 12)
		return -1;
	*_activeLow = (B_BENDIAN_TO_HOST_INT32(gpio[2]) & 1) != 0;
	return B_BENDIAN_TO_HOST_INT32(gpio[1]);
}


/*!	Brings up a Tegra 2 USB controller with an external ULPI PHY (the USB2
	controller), following the TRM (26.3.3) and Linux: the 24 MHz link clock
	on the CDEV2 pad, the ULPI pins, the PHY reset GPIO, then the link.
*/
static status_t
tegra20_ulpi_phy_init(fdt_device_module_info* fdt, fdt_device* fdtDevice,
	phys_addr_t registers, uint32 clock)
{
	bool activeLow = true;
	int32 resetGPIO = tegra_ulpi_reset_gpio(fdt, fdtDevice, &activeLow);

	volatile uint32* car;
	area_id carArea = map_physical_memory("tegra car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&car);
	volatile uint8* misc;
	area_id miscArea = map_physical_memory("tegra apb misc",
		TEGRA20_APB_MISC_BASE, B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&misc);
	volatile uint8* gpio;
	area_id gpioArea = map_physical_memory("tegra gpio", TEGRA20_GPIO_BASE,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&gpio);
	volatile uint8* usb;
	area_id usbArea = map_physical_memory("tegra usb phy", registers,
		0x1000, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&usb);
	if (carArea < B_OK || miscArea < B_OK || gpioArea < B_OK
		|| usbArea < B_OK) {
		delete_area(carArea);
		delete_area(miscArea);
		delete_area(gpioArea);
		delete_area(usbArea);
		return B_NO_MEMORY;
	}
#define MISC_REG(offset)	((volatile uint32*)(misc + (offset)))
#define GPIO_REG(offset)	((volatile uint32*)(gpio + (offset)))
#define USB_REG(offset)		((volatile uint32*)(usb + (offset)))

	// The link clock: PLLP_OUT4 at 24 MHz (216 / 9) out of the CDEV2 pad.
	// The boot firmware may run the system clock from PLLP_OUT4 (108 MHz):
	// move it to PLLP_OUT3 (72 MHz, left as it is) first, as Linux moves it
	// away (to PLLC_OUT1) before setting PLLP_OUT4 to 24 MHz. No other driver
	// uses PLLP_OUT4 or depends on the rate of the system clock.
	uint32 sclk = car[TEGRA_CAR_SCLK_BURST_POLICY / 4];
	uint32 newSclk = sclk;
	for (int shift = 0; shift < 16; shift += 4) {
		if (((sclk >> shift) & 0xf) == TEGRA_SCLK_SOURCE_PLLP_OUT4) {
			newSclk = (newSclk & ~(0xfU << shift))
				| (TEGRA_SCLK_SOURCE_PLLP_OUT3 << shift);
		}
	}
	uint32 outb = car[TEGRA_CAR_PLLP_OUTB / 4];
	if (newSclk != sclk && (outb >> 24) != 16) {
		if ((outb & 3) != 3) {
			TRACE_MODULE_ERROR("ULPI: the system clock runs from PLLP_OUT4 "
				"and PLLP_OUT3 is off, no USB2\n");
			delete_area(carArea);
			delete_area(miscArea);
			delete_area(gpioArea);
			delete_area(usbArea);
			return B_NOT_SUPPORTED;
		}
		car[TEGRA_CAR_SCLK_BURST_POLICY / 4] = newSclk;
		spin(10);
	}
	if ((outb >> 24) != 16 || (outb & (7 << 16)) != (7 << 16)) {
		outb &= 0xffff;
		car[TEGRA_CAR_PLLP_OUTB / 4] = outb | (16 << 24) | (1 << 18);
		spin(2);
		car[TEGRA_CAR_PLLP_OUTB / 4] = outb | (16 << 24) | (7 << 16);
	}
	tegra_set_bits(MISC_REG(TEGRA_PIN_MUX_CTL_C), 3 << 4, 3 << 4);
	tegra_set_bits(MISC_REG(TEGRA_TRISTATE_REG_A), 1 << 5, 0);

	// the ULPI pins: UAA, UAB and UDA
	tegra_set_bits(MISC_REG(TEGRA_PIN_MUX_CTL_A), (3 << 8) | (3 << 2) | 3,
		(3 << 8) | (3 << 2) | 3);
	tegra_set_bits(MISC_REG(TEGRA_TRISTATE_REG_B), (1 << 19) | (1 << 18), 0);
	tegra_set_bits(MISC_REG(TEGRA_TRISTATE_REG_D), 1 << 13, 0);

	// Reset the controller, with its clock running
	uint32 bank = clock / 32;
	uint32 bit = 1U << (clock % 32);
	car[TEGRA_CAR_CLK_ENB_SET(bank) / 4] = bit;
	car[TEGRA_CAR_RST_DEV_SET(bank) / 4] = bit;
	spin(2);
	car[TEGRA_CAR_RST_DEV_CLR(bank) / 4] = bit;
	spin(2);

	// Hold the PHY in reset while its clock starts. The pin is not taken from
	// the tegra_gpio module, which may not be there yet: this is a boot module,
	// that one need not be. The registers used here change a single pin.
	uint32 gpioBit = 0;
	if (resetGPIO >= 0) {
		gpioBit = 1U << (resetGPIO % 8);
		*GPIO_REG(TEGRA_GPIO_REG(resetGPIO, TEGRA_GPIO_MSK_OUT))
			= (gpioBit << 8) | (activeLow ? 0 : gpioBit);
		*GPIO_REG(TEGRA_GPIO_REG(resetGPIO, TEGRA_GPIO_MSK_OE))
			= (gpioBit << 8) | gpioBit;
		*GPIO_REG(TEGRA_GPIO_REG(resetGPIO, TEGRA_GPIO_MSK_CNF))
			= (gpioBit << 8) | gpioBit;
	}
	uint32 cdev2 = 1U << (TEGRA_CLOCK_CDEV2 % 32);
	car[TEGRA_CAR_CLK_ENB_SET(TEGRA_CLOCK_CDEV2 / 32) / 4] = cdev2;
	snooze(5000);
	if (resetGPIO >= 0) {
		*GPIO_REG(TEGRA_GPIO_REG(resetGPIO, TEGRA_GPIO_MSK_OUT))
			= (gpioBit << 8) | (activeLow ? gpioBit : 0);
	}
	snooze(2000);

	// Select the ULPI link
	*USB_REG(TEGRA_USB_SUSP_CTRL) |= UHSIC_RESET;
	*USB_REG(TEGRA_ULPI_TIMING_CTRL_0)
		|= ULPI_OUTPUT_PINMUX_BYP | ULPI_CLKOUT_PINMUX_BYP;
	*USB_REG(TEGRA_USB_SUSP_CTRL) |= ULPI_PHY_ENB;

	uint32 trimmers = ULPI_DATA_TRIMMER_SEL(4) | ULPI_STPDIRNXT_TRIMMER_SEL(4)
		| ULPI_DIR_TRIMMER_SEL(4);
	*USB_REG(TEGRA_ULPI_TIMING_CTRL_1) = 0;
	*USB_REG(TEGRA_ULPI_TIMING_CTRL_1) = trimmers;
	spin(10);
	*USB_REG(TEGRA_ULPI_TIMING_CTRL_1) = trimmers | ULPI_DATA_TRIMMER_LOAD
		| ULPI_STPDIRNXT_TRIMMER_LOAD | ULPI_DIR_TRIMMER_LOAD;

	// Talk to the PHY: its IDs, then the VBUS fix-up Linux applies (VBUS is
	// floating: use the external VBUS indicator)
	volatile uint32* view = USB_REG(TEGRA_USB_ULPI_VIEWPORT);
	status_t status = B_OK;
	uint8 id[4] = {};
	for (int i = 0; i < 4 && status == B_OK; i++) {
		int32 value = tegra_ulpi_read(view, i);
		if (value < 0)
			status = value;
		else
			id[i] = value;
	}
	if (status == B_OK)
		status = tegra_ulpi_write(view, 0x08, 0x40);
	if (status == B_OK)
		status = tegra_ulpi_write(view, 0x0b, 0x80);
	if (status != B_OK) {
		// Go on in this case: the IDs are only for the log, and a hub may work
		// without the VBUS fix-up. What must not happen is that the controller
		// is used without a clock, and that is checked below.
		TRACE_MODULE_ERROR("ULPI PHY %02x%02x:%02x%02x: setup failed: %s\n",
			id[1], id[0], id[3], id[2], strerror(status));
	}

	*USB_REG(TEGRA_USB_SUSP_CTRL) |= USB_SUSP_CLR;
	snooze(500);
	*USB_REG(TEGRA_USB_SUSP_CTRL) &= ~USB_SUSP_CLR;

	bigtime_t start = system_time();
	while ((*USB_REG(TEGRA_USB_SUSP_CTRL) & USB_PHY_CLK_VALID) == 0
		&& system_time() - start < 100000) {
		spin(10);
	}
	bool valid = (*USB_REG(TEGRA_USB_SUSP_CTRL) & USB_PHY_CLK_VALID) != 0;
#undef MISC_REG
#undef GPIO_REG
#undef USB_REG

	delete_area(usbArea);
	delete_area(gpioArea);
	delete_area(miscArea);
	delete_area(carArea);

	if (!valid)
		return B_TIMED_OUT;

	tegra20_usb_ahb_setup(registers);
	return B_OK;
}


/*!	Brings the UTMI PHY of a Tegra 2 USB controller up, the way the boot
	firmware and Linux do. The firmware may have used the controller, but left
	it in a state where the PHY clock is not valid, and accessing the
	controller then stalls the CPU.
*/
static status_t
tegra20_utmi_phy_init(fdt_device_module_info* fdt, fdt_device* fdtDevice,
	phys_addr_t registers)
{
	int length;
	const char* phyType = (const char*)fdt->get_prop(fdtDevice, "phy_type",
		&length);
	if (phyType == NULL)
		return B_OK;

	MutexLocker locker(sTegraSetupLock);

	const uint32* clocks = (const uint32*)fdt->get_prop(fdtDevice, "clocks",
		&length);
	if (clocks == NULL || length < 8)
		return B_BAD_DATA;
	uint32 clock = B_BENDIAN_TO_HOST_INT32(clocks[1]);

	if (strcmp(phyType, "ulpi") == 0)
		return tegra20_ulpi_phy_init(fdt, fdtDevice, registers, clock);
	if (strcmp(phyType, "utmi") != 0)
		return B_OK;

	volatile uint32* car;
	area_id carArea = map_physical_memory("tegra car", TEGRA20_CAR_BASE,
		B_PAGE_SIZE, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&car);
	if (carArea < B_OK)
		return carArea;

	volatile uint8* usb;
	area_id usbArea = map_physical_memory("tegra usb phy", registers,
		0x1000, B_ANY_KERNEL_ADDRESS, B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void**)&usb);
	volatile uint8* usb1;
	area_id usb1Area = map_physical_memory("tegra usb1 pads",
		registers & ~(phys_addr_t)0xffff, 0x1000, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, (void**)&usb1);
	if (usbArea < B_OK || usb1Area < B_OK) {
		delete_area(carArea);
		delete_area(usbArea);
		delete_area(usb1Area);
		return B_NO_MEMORY;
	}
#define USB_REG(offset)		((volatile uint32*)(usb + (offset)))

	const uint32* timing
		= kTegra20UTMITimings[car[TEGRA_CAR_OSC_CTRL / 4] >> 30];

	// The shared UTMI pads are controlled through the first controller,
	// whose clock must be running
	uint32 usbdBit = 1U << TEGRA_CLOCK_USBD;
	car[TEGRA_CAR_CLK_ENB_SET(0) / 4] = usbdBit;
	car[TEGRA_CAR_RST_DEV_CLR(0) / 4] = usbdBit;

	// Reset the controller, with its clock running. The reset of the first
	// one also resets the shared pads: once a PHY uses them, it would take
	// the other controller's away.
	static bool sPadsInUse = false;
	uint32 bank = clock / 32;
	uint32 bit = 1U << (clock % 32);
	car[TEGRA_CAR_CLK_ENB_SET(bank) / 4] = bit;
	if (!sPadsInUse || clock != TEGRA_CLOCK_USBD) {
		car[TEGRA_CAR_RST_DEV_SET(bank) / 4] = bit;
		spin(2);
		car[TEGRA_CAR_RST_DEV_CLR(bank) / 4] = bit;
		spin(2);
	}

	// Power the shared pads up
	*(volatile uint32*)(usb1 + TEGRA_UTMIP_BIAS_CFG0)
		&= ~(UTMIP_OTGPD | UTMIP_BIASPD);

	*USB_REG(TEGRA_USB_SUSP_CTRL) |= UTMIP_RESET | UTMIP_PHY_ENB;

	// Stop the crystal clock while the PHY is configured
	*USB_REG(TEGRA_UTMIP_MISC_CFG1) &= ~UTMIP_PHY_XTAL_CLOCKEN;
	spin(1);

	*USB_REG(TEGRA_USB_PHY_VBUS_SENSORS)
		&= ~(VBUS_B_SESS_VLD_SW_VALUE | VBUS_B_SESS_VLD_SW_EN);

	tegra_set_bits(USB_REG(TEGRA_UTMIP_MISC_CFG1), (0xfff << 6) | (0x1f << 18),
		(timing[1] << 6) | (timing[2] << 18));
	tegra_set_bits(USB_REG(TEGRA_UTMIP_PLL_CFG1), (0x1f << 27) | 0xfff,
		(timing[0] << 27) | timing[3]);
	tegra_set_bits(USB_REG(TEGRA_UTMIP_BIAS_CFG1), 0x1f << 3, timing[5] << 3);
	tegra_set_bits(USB_REG(TEGRA_UTMIP_DEBOUNCE_CFG0), 0xffff, timing[4]);

	*USB_REG(TEGRA_UTMIP_TX_CFG0) |= UTMIP_FS_PREAMBLE_J;
	*USB_REG(TEGRA_UTMIP_BAT_CHRG_CFG0) |= UTMIP_PD_CHRG;
	*USB_REG(TEGRA_UTMIP_XCVR_CFG0) &= ~UTMIP_XCVR_LSBIAS_SE;
	*USB_REG(TEGRA_UTMIP_SPARE_CFG0) &= ~FUSE_SETUP_SEL;

	// idle wait, elastic limit and HS sync start delay, the values all Tegra 2
	// device trees use
	tegra_set_bits(USB_REG(TEGRA_UTMIP_HSRX_CFG0), (0x1f << 15) | (0x1f << 10),
		(17 << 15) | (16 << 10));
	tegra_set_bits(USB_REG(TEGRA_UTMIP_HSRX_CFG1), 0x1f << 1, 9 << 1);

	spin(1);
	*USB_REG(TEGRA_UTMIP_MISC_CFG1) |= UTMIP_PHY_XTAL_CLOCKEN;

	// Take the PHY out of reset and wait for its clock
	*USB_REG(TEGRA_USB_SUSP_CTRL) &= ~UTMIP_RESET;
	bigtime_t start = system_time();
	while ((*USB_REG(TEGRA_USB_SUSP_CTRL) & USB_PHY_CLK_VALID) == 0
		&& system_time() - start < 100000) {
		spin(10);
	}
	bool valid = (*USB_REG(TEGRA_USB_SUSP_CTRL) & USB_PHY_CLK_VALID) != 0;

	if (valid) {
		sPadsInUse = true;
		*USB_REG(TEGRA_USB_ICUSB_CTRL) &= ~IC_ENB1;

		// UTMI parallel interface
		*USB_REG(TEGRA_USB_PORTSC1)
			&= ~(TEGRA_PORTSC_PTS_MASK | TEGRA_PORTSC_STS);

		// The controller reset put the transceiver settings back to their
		// defaults: use the values of the Tegra 2 device trees (HS drive
		// strength, FS/LS slew rates, termination), as Linux does
		tegra_set_bits(USB_REG(TEGRA_UTMIP_XCVR_CFG0),
			UTMIP_FORCE_PD_POWERDOWN | UTMIP_FORCE_PD2_POWERDOWN
				| UTMIP_FORCE_PDZI_POWERDOWN | UTMIP_XCVR_SETUP(0xf)
				| UTMIP_XCVR_SETUP_MSB(0x7f) | UTMIP_XCVR_LSRSLEW(3)
				| UTMIP_XCVR_LSFSLEW(3),
			UTMIP_XCVR_SETUP(9) | UTMIP_XCVR_SETUP_MSB(9)
				| UTMIP_XCVR_LSRSLEW(1) | UTMIP_XCVR_LSFSLEW(1));
		tegra_set_bits(USB_REG(TEGRA_UTMIP_XCVR_CFG1),
			UTMIP_FORCE_PDDISC_POWERDOWN | UTMIP_FORCE_PDCHRP_POWERDOWN
				| UTMIP_FORCE_PDDR_POWERDOWN | UTMIP_XCVR_TERM_RANGE_ADJ(0xf),
			UTMIP_XCVR_TERM_RANGE_ADJ(6));
	}
#undef USB_REG

	delete_area(usb1Area);
	delete_area(usbArea);
	delete_area(carArea);

	if (!valid) {
		TRACE_MODULE_ERROR("Tegra UTMI PHY clock did not become valid\n");
		return B_TIMED_OUT;
	}

	tegra20_usb_ahb_setup(registers);
	return B_OK;
}


// Device tree controllers we support
static const struct {
	const char* compatible;
	size_t capability_offset;
	uint32 flags;
	status_t (*setup_phy)(fdt_device_module_info* fdt, fdt_device* device,
		phys_addr_t registers);
} kFDTControllers[] = {
	// NVIDIA Tegra 2 (ChipIdea core)
	{ "nvidia,tegra20-ehci", 0x100, EHCI::kIntegratedTT,
		&tegra20_utmi_phy_init },
};


static int32
find_fdt_controller(device_node* node)
{
	const char* compatible;
	if (gDeviceManager->get_attr_string(node, "fdt/compatible", &compatible,
			false) != B_OK) {
		return -1;
	}

	for (size_t i = 0; i < B_COUNT_OF(kFDTControllers); i++) {
		if (strcmp(compatible, kFDTControllers[i].compatible) == 0)
			return i;
	}
	return -1;
}


//	#pragma mark -


static status_t
init_bus(device_node* node, void** bus_cookie)
{
	CALLED();

	driver_module_info* driver;
	ehci_pci_sim_info* bus;
	device_node* parent = gDeviceManager->get_parent_node(node);
	gDeviceManager->get_driver(parent, &driver, (void**)&bus);
	gDeviceManager->put_node(parent);

	Stack *stack;
	if (gUSB->get_stack((void**)&stack) != B_OK)
		return B_ERROR;

	EHCI *ehci;
	if (bus->is_fdt) {
		ehci = new(std::nothrow) EHCI(bus->registers, bus->registers_size,
			bus->capability_offset, bus->irq, bus->flags, stack, node);
	} else {
		ehci = new(std::nothrow) EHCI(&bus->pciinfo, bus->pci, bus->device,
			stack, node);
	}
	if (ehci == NULL) {
		return B_NO_MEMORY;
	}

	if (ehci->InitCheck() < B_OK) {
		TRACE_MODULE_ERROR("bus failed init check\n");
		delete ehci;
		return B_ERROR;
	}

	if (ehci->Start() != B_OK) {
		delete ehci;
		return B_ERROR;
	}

	*bus_cookie = ehci;

	return B_OK;
}


static void
uninit_bus(void* bus_cookie)
{
	CALLED();
	EHCI* ehci = (EHCI*)bus_cookie;
	delete ehci;
}


static status_t
register_child_devices(void* cookie)
{
	CALLED();
	ehci_pci_sim_info* bus = (ehci_pci_sim_info*)cookie;
	device_node* node = bus->driver_node;

	char prettyName[25];
	sprintf(prettyName, "EHCI Controller %" B_PRIu16, 0);

	device_attr attrs[] = {
		// properties of this controller for the usb bus manager
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = prettyName }},
		{ B_DEVICE_FIXED_CHILD, B_STRING_TYPE,
			{ .string = USB_FOR_CONTROLLER_MODULE_NAME }},

		// private data to identify the device
		{ NULL }
	};

	return gDeviceManager->register_node(node, EHCI_PCI_USB_BUS_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
init_device(device_node* node, void** device_cookie)
{
	CALLED();
	ehci_pci_sim_info* bus = (ehci_pci_sim_info*)calloc(1,
		sizeof(ehci_pci_sim_info));
	if (bus == NULL)
		return B_NO_MEMORY;

	bus->driver_node = node;

	device_node* parent = gDeviceManager->get_parent_node(node);
	const char* busType;
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &busType, false)
			== B_OK && strcmp(busType, "fdt") == 0) {
		int32 index = find_fdt_controller(parent);
		fdt_device_module_info* fdt;
		fdt_device* fdtDevice;
		status_t status = gDeviceManager->get_driver(parent,
			(driver_module_info**)&fdt, (void**)&fdtDevice);
		gDeviceManager->put_node(parent);

		uint64 registers, registersSize, irq;
		if (index < 0 || status != B_OK
			|| !fdt->get_reg(fdtDevice, 0, &registers, &registersSize)
			|| !fdt->get_interrupt(fdtDevice, 0, NULL, &irq)) {
			free(bus);
			return B_ERROR;
		}

		if (kFDTControllers[index].setup_phy != NULL) {
			status_t phyStatus = kFDTControllers[index].setup_phy(fdt,
				fdtDevice, registers);
			if (phyStatus != B_OK) {
				free(bus);
				return B_ERROR;
			}
		}

		bus->is_fdt = true;
		bus->registers = registers;
		bus->registers_size = registersSize;
		bus->capability_offset = kFDTControllers[index].capability_offset;
		bus->irq = irq;
		bus->flags = kFDTControllers[index].flags;

		*device_cookie = bus;
		return B_OK;
	}

	pci_device_module_info* pci;
	pci_device* device;
	gDeviceManager->get_driver(parent, (driver_module_info**)&pci,
		(void**)&device);
	gDeviceManager->put_node(parent);

	bus->pci = pci;
	bus->device = device;

	pci_info *pciInfo = &bus->pciinfo;
	pci->get_pci_info(device, pciInfo);

	*device_cookie = bus;
	return B_OK;
}


static void
uninit_device(void* device_cookie)
{
	CALLED();
	ehci_pci_sim_info* bus = (ehci_pci_sim_info*)device_cookie;
	free(bus);

}


static status_t
register_device(device_node* parent)
{
	CALLED();
	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE, {.string = "EHCI"}},
		{}
	};

	return gDeviceManager->register_node(parent,
		EHCI_PCI_DEVICE_MODULE_NAME, attrs, NULL, NULL);
}


static float
supports_device(device_node* parent)
{
	CALLED();
	const char* bus;
	uint16 type, subType, api;

	// make sure parent is a EHCI PCI or device tree node
	if (gDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
		< B_OK) {
		return -1;
	}

	if (strcmp(bus, "fdt") == 0) {
		if (find_fdt_controller(parent) < 0)
			return 0.0f;

		fdt_device_module_info* fdt;
		fdt_device* fdtDevice;
		if (gDeviceManager->get_driver(parent, (driver_module_info**)&fdt,
				(void**)&fdtDevice) != B_OK) {
			return 0.0f;
		}

		int length;
		const char* status = (const char*)fdt->get_prop(fdtDevice, "status",
			&length);
		if (status != NULL && strcmp(status, "okay") != 0
			&& strcmp(status, "ok") != 0) {
			return 0.0f;
		}

		// A dual role controller can also be wired as a device port (e.g. the
		// USB recovery port of a Tegra), which is no host controller
		const char* mode = (const char*)fdt->get_prop(fdtDevice, "dr_mode",
			&length);
		if (mode != NULL && strcmp(mode, "host") != 0)
			return 0.0f;

		TRACE_MODULE("EHCI device tree controller found!\n");
		return 0.8f;
	}

	if (strcmp(bus, "pci") != 0)
		return 0.0f;

	if (gDeviceManager->get_attr_uint16(parent, B_DEVICE_SUB_TYPE, &subType,
			false) < B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_TYPE, &type,
			false) < B_OK
		|| gDeviceManager->get_attr_uint16(parent, B_DEVICE_INTERFACE, &api,
			false) < B_OK) {
		TRACE_MODULE("Could not find type/subtype/interface attributes\n");
		return -1;
	}

	if (type == PCI_serial_bus && subType == PCI_usb && api == PCI_usb_ehci) {
		pci_device_module_info* pci;
		pci_device* device;
		gDeviceManager->get_driver(parent, (driver_module_info**)&pci,
			(void**)&device);
		TRACE_MODULE("EHCI Device found!\n");

		return 0.8f;
	}

	return 0.0f;
}


module_dependency module_dependencies[] = {
	{ USB_FOR_CONTROLLER_MODULE_NAME, (module_info**)&gUSB },
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&gDeviceManager },
	{}
};


static usb_bus_interface gEHCIPCIDeviceModule = {
	{
		{
			EHCI_PCI_USB_BUS_MODULE_NAME,
			0,
			NULL
		},
		NULL,  // supports device
		NULL,  // register device
		init_bus,
		uninit_bus,
		NULL,  // register child devices
		NULL,  // rescan
		NULL,  // device removed
	},
};

// Root device that binds to the PCI bus. It will register an usb_bus_interface
// node for each device.
static driver_module_info sEHCIDevice = {
	{
		EHCI_PCI_DEVICE_MODULE_NAME,
		0,
		NULL
	},
	supports_device,
	register_device,
	init_device,
	uninit_device,
	register_child_devices,
	NULL, // rescan
	NULL, // device removed
};

module_info* modules[] = {
	(module_info* )&sEHCIDevice,
	(module_info* )&gEHCIPCIDeviceModule,
	NULL
};


//
// #pragma mark -
//


#ifdef TRACE_USB

void
print_descriptor_chain(ehci_qtd *descriptor)
{
	while (descriptor) {
		dprintf(" %08" B_PRIx32 " n%08" B_PRIx32 " a%08" B_PRIx32 " t%08"
			B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32 " %08"
			B_PRIx32 " %08" B_PRIx32 " s%" B_PRIuSIZE "\n",
			descriptor->this_phy, descriptor->next_phy,
			descriptor->alt_next_phy, descriptor->token,
			descriptor->buffer_phy[0], descriptor->buffer_phy[1],
			descriptor->buffer_phy[2], descriptor->buffer_phy[3],
			descriptor->buffer_phy[4], descriptor->buffer_size);

		if (descriptor->next_phy & EHCI_ITEM_TERMINATE)
			break;

		descriptor = descriptor->next_log;
	}
}


void
print_queue(ehci_qh *queueHead)
{
	dprintf("queue:    t%08" B_PRIx32 " n%08" B_PRIx32 " ch%08" B_PRIx32
		" ca%08" B_PRIx32 " cu%08" B_PRIx32 "\n",
		queueHead->this_phy, queueHead->next_phy, queueHead->endpoint_chars,
		queueHead->endpoint_caps, queueHead->current_qtd_phy);
	dprintf("overlay:  n%08" B_PRIx32 " a%08" B_PRIx32 " t%08" B_PRIx32
		" %08" B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32 " %08" B_PRIx32
		" %08" B_PRIx32 "\n", queueHead->overlay.next_phy,
		queueHead->overlay.alt_next_phy, queueHead->overlay.token,
		queueHead->overlay.buffer_phy[0], queueHead->overlay.buffer_phy[1],
		queueHead->overlay.buffer_phy[2], queueHead->overlay.buffer_phy[3],
		queueHead->overlay.buffer_phy[4]);
	print_descriptor_chain(queueHead->element_log);
}


#endif // TRACE_USB


//
// #pragma mark -
//


EHCI::EHCI(Stack *stack, device_node* node)
	:	BusManager(stack, node),
		fCapabilityRegisters(NULL),
		fOperationalRegisters(NULL),
		fRegisterArea(-1),
		fPCIInfo(NULL),
		fPci(NULL),
		fDevice(NULL),
		fStack(stack),
		fEnabledInterrupts(0),
		fThreshold(0),
		fPeriodicFrameListArea(-1),
		fPeriodicFrameList(NULL),
		fInterruptEntries(NULL),
		fItdEntries(NULL),
		fSitdEntries(NULL),
		fAsyncQueueHead(NULL),
		fAsyncAdvanceSem(-1),
		fFirstTransfer(NULL),
		fLastTransfer(NULL),
		fFinishTransfersSem(-1),
		fFinishThread(-1),
		fProcessingPipe(NULL),
		fFreeListHead(NULL),
		fCleanupSem(-1),
		fCleanupThread(-1),
		fStopThreads(false),
		fNextStartingFrame(-1),
		fIsoAnchorEvict(0),
		fFrameBandwidth(NULL),
		fFirstIsochronousTransfer(NULL),
		fLastIsochronousTransfer(NULL),
		fFinishIsochronousTransfersSem(-1),
		fFinishIsochronousThread(-1),
		fRootHub(NULL),
		fRootHubAddress(0),
		fPortCount(0),
		fPortResetChange(0),
		fPortSuspendChange(0),
		fInterruptPollThread(-1),
		fIRQ(0),
		fUseMSI(false),
		fFlags(0)
{
	// Initialized here rather than in the member list because
	// B_SPINLOCK_INITIALIZER is a brace initializer whose shape changes
	// with B_DEBUG_SPINLOCK_CONTENTION.
	B_INITIALIZE_SPINLOCK(&fInterruptLock);

	memset(fIsoAnchors, 0, sizeof(fIsoAnchors));

	// Create a lock for the isochronous transfer list
	mutex_init(&fIsochronousLock, "EHCI isochronous lock");
}


EHCI::EHCI(pci_info *info, pci_device_module_info* pci, pci_device* device, Stack *stack,
	device_node* node)
	:
	EHCI(stack, node)
{
	fPCIInfo = info;
	fPci = pci;
	fDevice = device;

	if (BusManager::InitCheck() != B_OK) {
		TRACE_ERROR("bus manager failed to init\n");
		return;
	}

	TRACE("constructing new EHCI host controller driver\n");
	fInitOK = false;

	// ATI/AMD SB600/SB700 periodic list cache workaround
	// Logic kindly borrowed from NetBSD PR 40056
	if (fPCIInfo->vendor_id == AMD_SBX00_VENDOR) {
		bool applyWorkaround = false;

		if (fPCIInfo->device_id == AMD_SB600_EHCI_CONTROLLER) {
			// always apply on SB600
			applyWorkaround = true;
		} else if (fPCIInfo->device_id == AMD_SB700_SB800_EHCI_CONTROLLER) {
			// only apply on certain chipsets, determined by SMBus revision
			device_node *pciNode = NULL;
			device_node* deviceRoot = gDeviceManager->get_root_node();
			device_attr acpiAttrs[] = {
				{ B_DEVICE_BUS, B_STRING_TYPE, { .string = "pci" }},
				{ B_DEVICE_VENDOR_ID, B_UINT16_TYPE, { .ui16 = AMD_SBX00_VENDOR }},
				{ B_DEVICE_ID, B_UINT16_TYPE, { .ui16 = AMD_SBX00_SMBUS_CONTROLLER }},
				{ NULL }
			};
			if (gDeviceManager->find_child_node(deviceRoot, acpiAttrs,
					&pciNode) == B_OK) {
				pci_device_module_info *pci;
				pci_device *pciDevice;
				if (gDeviceManager->get_driver(pciNode, (driver_module_info **)&pci,
					(void **)&pciDevice) == B_OK) {

					pci_info smbus;
					pci->get_pci_info(pciDevice, &smbus);
					// Only applies to chipsets < SB710 (rev A14)
					if (smbus.revision == 0x3a || smbus.revision == 0x3b)
						applyWorkaround = true;
				}
			}
		}

		if (applyWorkaround) {
			// According to AMD errata of SB700 and SB600 register documentation
			// this disables the Periodic List Cache on SB600 and the Advanced
			// Periodic List Cache on early SB700. Both the BSDs and Linux use
			// this workaround.

			TRACE_ALWAYS("disabling SB600/SB700 periodic list cache\n");
			uint32 workaround = fPci->read_pci_config(fDevice,
				AMD_SBX00_EHCI_MISC_REGISTER, 4);

			fPci->write_pci_config(fDevice, AMD_SBX00_EHCI_MISC_REGISTER, 4,
				workaround | AMD_SBX00_EHCI_MISC_DISABLE_PERIODIC_LIST_CACHE);
		}
	}

	// Refuse a BAR that cannot be a register window before the device is
	// touched at all. BAR 0 is otherwise mapped unconditionally, and nothing
	// below reads anything that identifies the controller before the first
	// write -- so a BAR the firmware never assigned turns the halt/reset
	// writes into writes to whatever the address really is, including RAM.
	if ((fPCIInfo->u.h0.base_register_flags[0] & PCI_address_space) != 0
		|| fPCIInfo->u.h0.base_registers[0] == 0
		|| fPCIInfo->u.h0.base_register_sizes[0] < EHCI_HCSP_PORTROUTE) {
		TRACE_ERROR("BAR 0 is not a usable register window (address 0x%08"
			B_PRIx32 ", size 0x%" B_PRIx32 ", flags 0x%02x)\n",
			fPCIInfo->u.h0.base_registers[0],
			fPCIInfo->u.h0.base_register_sizes[0],
			fPCIInfo->u.h0.base_register_flags[0]);
		return;
	}

	// enable busmaster and memory mapped access
	uint16 command = fPci->read_pci_config(fDevice, PCI_command, 2);
	command &= ~PCI_command_io;
	command |= PCI_command_master | PCI_command_memory;

	fPci->write_pci_config(fDevice, PCI_command, 2, command);

	// map the registers
	uint32 offset = fPCIInfo->u.h0.base_registers[0] & (B_PAGE_SIZE - 1);
	phys_addr_t physicalAddress = fPCIInfo->u.h0.base_registers[0] - offset;
	size_t mapSize = (fPCIInfo->u.h0.base_register_sizes[0] + offset
		+ B_PAGE_SIZE - 1) & ~(B_PAGE_SIZE - 1);

	TRACE("map physical memory 0x%08" B_PRIx32 " (base: 0x%08" B_PRIxPHYSADDR
		"; offset: %" B_PRIx32 "); size: %" B_PRIu32 "\n",
		fPCIInfo->u.h0.base_registers[0], physicalAddress, offset,
		fPCIInfo->u.h0.base_register_sizes[0]);

	if (_MapRegisters(physicalAddress, mapSize, offset) != B_OK)
		return;

	if (_CheckCapabilities(fPCIInfo->u.h0.base_registers[0],
			fPCIInfo->u.h0.base_register_sizes[0]) != B_OK) {
		return;
	}

	_ReadCapabilities();

	uint32 extendedCapPointer = ReadCapReg32(EHCI_HCCPARAMS) >> EHCI_ECP_SHIFT;
	extendedCapPointer &= EHCI_ECP_MASK;
	if (extendedCapPointer > 0) {
		TRACE("extended capabilities register at %" B_PRIu32 "\n",
			extendedCapPointer);

		uint32 legacySupport = fPci->read_pci_config(fDevice, extendedCapPointer, 4);
		if ((legacySupport & EHCI_LEGSUP_CAPID_MASK) == EHCI_LEGSUP_CAPID) {
			if ((legacySupport & EHCI_LEGSUP_BIOSOWNED) != 0) {
				TRACE_ALWAYS("the host controller is bios owned, claiming"
					" ownership\n");

				fPci->write_pci_config(fDevice, extendedCapPointer + 3, 1, 1);

				for (int32 i = 0; i < 20; i++) {
					legacySupport = fPci->read_pci_config(fDevice,
						extendedCapPointer, 4);

					if ((legacySupport & EHCI_LEGSUP_BIOSOWNED) == 0)
						break;

					TRACE_ALWAYS("controller is still bios owned, waiting\n");
					snooze(50000);
				}
			}

			if (legacySupport & EHCI_LEGSUP_BIOSOWNED) {
				TRACE_ERROR("bios won't give up control over the host "
					"controller (ignoring)\n");
			} else if (legacySupport & EHCI_LEGSUP_OSOWNED) {
				TRACE_ALWAYS(
					"successfully took ownership of the host controller\n");
			}

			// Force off the BIOS owned flag, and clear all SMIs. Some BIOSes
			// do indicate a successful handover but do not remove their SMIs
			// and then freeze the system when interrupts are generated.
			fPci->write_pci_config(fDevice, extendedCapPointer + 2, 1, 0);
			fPci->write_pci_config(fDevice, extendedCapPointer + 4, 4, 0);
		} else {
			TRACE_ALWAYS(
				"extended capability is not a legacy support register\n");
		}
	} else {
		TRACE_ALWAYS("no extended capabilities register\n");
	}

	if (_PrepareController() != B_OK)
		return;

	// set up interrupts or interrupt polling now that the controller is ready
	bool polling = _UsePolling();

	if (polling) {
		// create and run the polling thread
		TRACE_ALWAYS("enabling ehci polling\n");
		fInterruptPollThread = spawn_kernel_thread(InterruptPollThread,
			"ehci interrupt poll thread", B_URGENT_PRIORITY, (void *)this);
		resume_thread(fInterruptPollThread);
	} else {
		// Find the right interrupt vector, using MSIs if available.
		fIRQ = fPCIInfo->u.h0.interrupt_line;
		if (fIRQ == 0xFF)
			fIRQ = 0;

		if (fPci->get_msi_count(fDevice) >= 1) {
			uint32 msiVector = 0;
			if (fPci->configure_msi(fDevice, 1, &msiVector) == B_OK
				&& fPci->enable_msi(fDevice) == B_OK) {
				TRACE_ALWAYS("using message signaled interrupts\n");
				fIRQ = msiVector;
				fUseMSI = true;
			}
		}

		if (fIRQ == 0) {
			TRACE_MODULE_ERROR("device PCI:%d:%d:%d was assigned an invalid IRQ\n",
				fPCIInfo->bus, fPCIInfo->device, fPCIInfo->function);
			return;
		}

		// install the interrupt handler and enable interrupts
		install_io_interrupt_handler(fIRQ, InterruptHandler,
			(void *)this, 0);
	}

	// ensure that interrupts are en-/disabled on the PCI device
	command = fPci->read_pci_config(fDevice, PCI_command, 2);
	if ((polling || fUseMSI) == ((command & PCI_command_int_disable) == 0)) {
		if (polling || fUseMSI)
			command &= ~PCI_command_int_disable;
		else
			command |= PCI_command_int_disable;

		fPci->write_pci_config(fDevice, PCI_command, 2, command);
	}

	_FinishInit();
}


/*!	Constructor for controllers that are not on a PCI bus, e.g. described by a
	device tree. \a capabilityOffset is the offset of the capability registers
	from \a registers.
*/
EHCI::EHCI(phys_addr_t registers, size_t registersSize, size_t capabilityOffset,
	uint32 irq, uint32 flags, Stack *stack, device_node* node)
	:
	EHCI(stack, node)
{
	fFlags = flags;

	if (BusManager::InitCheck() != B_OK) {
		TRACE_ERROR("bus manager failed to init\n");
		return;
	}

	TRACE("constructing new EHCI host controller driver\n");
	fInitOK = false;

	size_t offset = registers % B_PAGE_SIZE;
	if (_MapRegisters(registers - offset,
			ROUNDUP(registersSize + offset, B_PAGE_SIZE),
			offset + capabilityOffset) != B_OK) {
		return;
	}

	// a wrong "reg", or a controller whose clock is off
	if (registersSize <= capabilityOffset
		|| _CheckCapabilities(registers + capabilityOffset,
			registersSize - capabilityOffset) != B_OK) {
		return;
	}

	_ReadCapabilities();

	if (_PrepareController() != B_OK)
		return;

	if (_UsePolling()) {
		TRACE_ALWAYS("enabling ehci polling\n");
		fInterruptPollThread = spawn_kernel_thread(InterruptPollThread,
			"ehci interrupt poll thread", B_URGENT_PRIORITY, (void *)this);
		resume_thread(fInterruptPollThread);
	} else {
		fIRQ = irq;
		install_io_interrupt_handler(fIRQ, InterruptHandler, (void *)this, 0);
	}

	_FinishInit();
}


status_t
EHCI::_MapRegisters(phys_addr_t physicalAddress, size_t mapSize,
	size_t offset)
{
	fRegisterArea = map_physical_memory("EHCI memory mapped registers",
		physicalAddress, mapSize, B_ANY_KERNEL_BLOCK_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA,
		(void **)&fCapabilityRegisters);
	if (fRegisterArea < 0) {
		TRACE_ERROR("failed to map register memory\n");
		return fRegisterArea;
	}

	fCapabilityRegisters += offset;
	TRACE("mapped capability registers: 0x%p\n", fCapabilityRegisters);
	return B_OK;
}


/*!	Confirms an EHCI controller actually answers at this address before the
	first write, reading only the capability registers. OHCI and XHCI get
	this from their revision checks; EHCI had none. A defective card whose
	BAR 0 came up inside system RAM had USBINTR and USBCMD written into that
	RAM before reset failed. Every field checked here is fixed by the EHCI
	specification, so random memory is very unlikely to pass. The extended
	capability pointer is checked too, because on PCI it is used as an
	offset for config-space WRITES: below 0x40 it would land in the
	standard header (command register, BARs).
	Only when all is well are the operational registers set: without them,
	nothing is written to the controller, not even by the destructor.
*/
status_t
EHCI::_CheckCapabilities(phys_addr_t address, size_t size)
{
	uint8 capLength = ReadCapReg8(EHCI_CAPLENGTH);
	uint16 interfaceVersion = ReadCapReg16(EHCI_HCIVERSION);
	uint32 portCount = ReadCapReg32(EHCI_HCSPARAMS) & 0x0f;
	uint32 capPointer = (ReadCapReg32(EHCI_HCCPARAMS) >> EHCI_ECP_SHIFT)
		& EHCI_ECP_MASK;
	uint32 registerSpan = capLength + EHCI_PORTSC + 4 * portCount;
	if (interfaceVersion < 0x0095 || interfaceVersion > 0x01ff
		|| capLength < EHCI_HCSP_PORTROUTE || portCount == 0
		|| registerSpan > size
		|| (capPointer != 0 && capPointer < 0x40)) {
		TRACE_ERROR("no EHCI controller answers at 0x%08" B_PRIxPHYSADDR
			" (HCIVERSION 0x%04x, CAPLENGTH 0x%02x, ports %" B_PRIu32
			", EECP 0x%02" B_PRIx32 ", size 0x%" B_PRIxSIZE ")\n",
			address, interfaceVersion, capLength, portCount, capPointer, size);
		return B_DEVICE_NOT_FOUND;
	}

	fOperationalRegisters = fCapabilityRegisters + capLength;
	TRACE("mapped operational registers: 0x%p\n", fOperationalRegisters);
	return B_OK;
}


void
EHCI::_ReadCapabilities()
{
	TRACE("structural parameters: 0x%08" B_PRIx32 "\n",
		ReadCapReg32(EHCI_HCSPARAMS));
	TRACE("capability parameters: 0x%08" B_PRIx32 "\n",
		ReadCapReg32(EHCI_HCCPARAMS));

	if (EHCI_HCCPARAMS_FRAME_CACHE(ReadCapReg32(EHCI_HCCPARAMS)))
		fThreshold = 2 + 8;
	else
		fThreshold = 2 + EHCI_HCCPARAMS_IPT(ReadCapReg32(EHCI_HCCPARAMS));

	// read port count from capability register
	fPortCount = ReadCapReg32(EHCI_HCSPARAMS) & 0x0f;
}


status_t
EHCI::_PrepareController()
{
	// disable interrupts
	WriteOpReg(EHCI_USBINTR, 0);

	// reset the host controller
	if (ControllerReset() != B_OK) {
		TRACE_ERROR("host controller failed to reset\n");
		return B_ERROR;
	}

	// reset the segment register
	WriteOpReg(EHCI_CTRDSSEGMENT, 0);

	// create semaphores the finisher thread will wait for
	fAsyncAdvanceSem = create_sem(0, "EHCI Async Advance");
	fFinishTransfersSem = create_sem(0, "EHCI Finish Transfers");
	fCleanupSem = create_sem(0, "EHCI Cleanup");
	if (fFinishTransfersSem < 0 || fAsyncAdvanceSem < 0 || fCleanupSem < 0) {
		TRACE_ERROR("failed to create semaphores\n");
		return B_ERROR;
	}

	// create finisher service thread
	// At xHCI's priority: the threads waiting for transfers are woken from
	// here. Below the real-time priorities the scheduler lowers the
	// effective priority of a thread that blocks before its quantum ends,
	// as this one does after each batch, until busy threads of a lower
	// priority keep it from running for a whole quantum.
	fFinishThread = spawn_kernel_thread(FinishThread, "ehci finish thread",
		B_URGENT_PRIORITY, (void *)this);
	resume_thread(fFinishThread);

	// Create semaphore the isochronous finisher thread will wait for
	fFinishIsochronousTransfersSem = create_sem(0,
		"EHCI Isochronous Finish Transfers");
	if (fFinishIsochronousTransfersSem < 0) {
		TRACE_ERROR("failed to create isochronous finisher semaphore\n");
		return B_ERROR;
	}

	// Create the isochronous finisher service thread
	// Above the real-time threads of media applications (audio runs at up
	// to 115, MIDI at 120), as xHCI's finisher: this thread runs the
	// completions that queue the next isochronous transfers (streams
	// requeue from their callback), and while it waits the endpoint has
	// holes of several milliseconds that a camera fills with lost data.
	fFinishIsochronousThread = spawn_kernel_thread(FinishIsochronousThread,
		"ehci isochronous finish thread", B_URGENT_PRIORITY - 1,
		(void *)this);
	resume_thread(fFinishIsochronousThread);

	// create cleanup service thread
	fCleanupThread = spawn_kernel_thread(CleanupThread, "ehci cleanup thread",
		B_URGENT_PRIORITY, (void *)this);
	resume_thread(fCleanupThread);

	return B_OK;
}


bool
EHCI::_UsePolling()
{
	bool polling = false;
	void *settings = load_driver_settings(B_SAFEMODE_DRIVER_SETTINGS);
	if (settings != NULL) {
		polling = get_driver_boolean_parameter(settings, "ehci_polling", false,
			false);
		unload_driver_settings(settings);
	}

	return polling;
}


status_t
EHCI::_FinishInit()
{
	phys_addr_t physicalAddress;

	fEnabledInterrupts = EHCI_USBINTR_HOSTSYSERR | EHCI_USBINTR_USBERRINT
		| EHCI_USBINTR_USBINT | EHCI_USBINTR_INTONAA;
	WriteOpReg(EHCI_USBINTR, fEnabledInterrupts);

	// The controller needs each descriptor 32-byte aligned, and the entries
	// below are laid out back to back, so their sizes must keep that.
	STATIC_ASSERT(sizeof(interrupt_entry) % 32 == 0);
	STATIC_ASSERT(sizeof(itd_entry) == 128);
	STATIC_ASSERT(sizeof(sitd_entry) % 32 == 0);

	// structures don't span page boundaries
	size_t itdListSize = EHCI_VFRAMELIST_ENTRIES_COUNT
		/ (B_PAGE_SIZE / sizeof(itd_entry)) * B_PAGE_SIZE;
	size_t sitdListSize = EHCI_VFRAMELIST_ENTRIES_COUNT
		/ (B_PAGE_SIZE / sizeof(sitd_entry)) * B_PAGE_SIZE;
	size_t frameListSize = B_PAGE_SIZE + B_PAGE_SIZE + itdListSize
		+ sitdListSize;

	// allocate the periodic frame list
	fPeriodicFrameListArea = fStack->AllocateArea((void **)&fPeriodicFrameList,
		&physicalAddress, frameListSize, "USB EHCI Periodic Framelist");
	if (fPeriodicFrameListArea < 0) {
		TRACE_ERROR("unable to allocate periodic framelist\n");
		return B_ERROR;
	}

	if ((physicalAddress & 0xfff) != 0) {
		panic("EHCI_PERIODICLISTBASE not aligned on 4k: 0x%" B_PRIxPHYSADDR
			"\n", physicalAddress);
	}

	// set the periodic frame list base on the controller
	WriteOpReg(EHCI_PERIODICLISTBASE, (uint32)physicalAddress);

	// create the interrupt entries to support different polling intervals
	TRACE("creating interrupt entries\n");
	uint32_t physicalBase = physicalAddress + B_PAGE_SIZE;
	uint8 *logicalBase = (uint8 *)fPeriodicFrameList + B_PAGE_SIZE;
	memset(logicalBase, 0, B_PAGE_SIZE);

	fInterruptEntries = (interrupt_entry *)logicalBase;
	for (int32 i = 0; i < EHCI_INTERRUPT_ENTRIES_COUNT; i++) {
		ehci_qh *queueHead = &fInterruptEntries[i].queue_head;
		queueHead->this_phy = physicalBase | EHCI_ITEM_TYPE_QH;
		queueHead->current_qtd_phy = 0;
		queueHead->overlay.next_phy = EHCI_ITEM_TERMINATE;
		queueHead->overlay.alt_next_phy = EHCI_ITEM_TERMINATE;
		queueHead->overlay.token = EHCI_QTD_STATUS_HALTED;

		// set dummy endpoint information
		queueHead->endpoint_chars = EHCI_QH_CHARS_EPS_HIGH
			| (3 << EHCI_QH_CHARS_RL_SHIFT) | (64 << EHCI_QH_CHARS_MPL_SHIFT)
			| EHCI_QH_CHARS_TOGGLE;
		queueHead->endpoint_caps = (1 << EHCI_QH_CAPS_MULT_SHIFT)
			| (0xff << EHCI_QH_CAPS_ISM_SHIFT);

		physicalBase += sizeof(interrupt_entry);
		if ((physicalBase & 0x1f) != 0) {
			panic("physical base for interrupt entry %" B_PRId32
				" not aligned on 32, interrupt entry structure size %lu\n",
					i, sizeof(interrupt_entry));
		}
	}

	// create the itd and sitd entries
	TRACE("build up iso entries\n");
	uint32_t itdPhysicalBase = physicalAddress + B_PAGE_SIZE + B_PAGE_SIZE;
	itd_entry* itds = (itd_entry *)((uint8 *)fPeriodicFrameList + B_PAGE_SIZE
		+ B_PAGE_SIZE);
	memset(itds, 0, itdListSize);

	uint32_t sitdPhysicalBase = itdPhysicalBase + itdListSize;
	sitd_entry* sitds = (sitd_entry *)((uint8 *)fPeriodicFrameList + B_PAGE_SIZE
		+ B_PAGE_SIZE + itdListSize);
	memset(sitds, 0, sitdListSize);

	fItdEntries = new(std::nothrow) ehci_itd *[EHCI_VFRAMELIST_ENTRIES_COUNT];
	fSitdEntries = new(std::nothrow) ehci_sitd *[EHCI_VFRAMELIST_ENTRIES_COUNT];

	dprintf("sitd entry size %lu, itd entry size %lu\n", sizeof(sitd_entry),
		sizeof(itd_entry));
	for (int32 i = 0; i < EHCI_VFRAMELIST_ENTRIES_COUNT; i++) {
		ehci_sitd *sitd = &sitds[i].sitd;
		sitd->this_phy = sitdPhysicalBase | EHCI_ITEM_TYPE_SITD;
		sitd->back_phy = EHCI_ITEM_TERMINATE;
		fSitdEntries[i] = sitd;
		TRACE("sitd entry %" B_PRId32 " %p 0x%" B_PRIx32 "\n", i, sitd,
			sitd->this_phy);

		ehci_itd *itd = &itds[i].itd;
		itd->this_phy = itdPhysicalBase | EHCI_ITEM_TYPE_ITD;
		itd->next_phy = sitd->this_phy;
		fItdEntries[i] = itd;
		TRACE("itd entry %" B_PRId32 " %p 0x%" B_PRIx32 "\n", i, itd,
			itd->this_phy);

		sitdPhysicalBase += sizeof(sitd_entry);
		itdPhysicalBase += sizeof(itd_entry);
		if ((sitdPhysicalBase % 32) != 0 || (itdPhysicalBase % 32) != 0)
			panic("physical base for entry %" B_PRId32 " not aligned on 32\n", i);
	}

	// build flat interrupt tree
	TRACE("build up interrupt links\n");
	uint32 interval = EHCI_VFRAMELIST_ENTRIES_COUNT;
	uint32 intervalIndex = EHCI_INTERRUPT_ENTRIES_COUNT - 1;
	while (interval > 1) {
		for (uint32 insertIndex = interval / 2;
			insertIndex < EHCI_VFRAMELIST_ENTRIES_COUNT;
			insertIndex += interval) {
			fSitdEntries[insertIndex]->next_phy
				= fInterruptEntries[intervalIndex].queue_head.this_phy;
		}

		intervalIndex--;
		interval /= 2;
	}

	// setup the empty slot in the list and linking of all -> first
	ehci_qh *firstLogical = &fInterruptEntries[0].queue_head;
	fSitdEntries[0]->next_phy = firstLogical->this_phy;
	for (int32 i = 1; i < EHCI_INTERRUPT_ENTRIES_COUNT; i++) {
		fInterruptEntries[i].queue_head.next_phy = firstLogical->this_phy;
		fInterruptEntries[i].queue_head.next_log = firstLogical;
		fInterruptEntries[i].queue_head.prev_log = NULL;
	}

	// terminate the first entry
	firstLogical->next_phy = EHCI_ITEM_TERMINATE;
	firstLogical->next_log = NULL;
	firstLogical->prev_log = NULL;

	for (int32 i = 0; i < EHCI_FRAMELIST_ENTRIES_COUNT; i++) {
		fPeriodicFrameList[i]
			= fItdEntries[i & (EHCI_VFRAMELIST_ENTRIES_COUNT - 1)]->this_phy;
		TRACE("periodic entry %" B_PRId32 " linked to 0x%" B_PRIx32 "\n", i,
			fPeriodicFrameList[i]);
	}

	// Create the array that will keep bandwidth information
	fFrameBandwidth = new(std::nothrow) uint16[EHCI_VFRAMELIST_ENTRIES_COUNT];
	for (int32 i = 0; i < EHCI_VFRAMELIST_ENTRIES_COUNT; i++) {
		fFrameBandwidth[i] = MAX_AVAILABLE_BANDWIDTH;
	}

	// allocate a queue head that will always stay in the async frame list
	fAsyncQueueHead = CreateQueueHead();
	if (!fAsyncQueueHead) {
		TRACE_ERROR("unable to allocate stray async queue head\n");
		return B_ERROR;
	}

	fAsyncQueueHead->next_phy = fAsyncQueueHead->this_phy;
	fAsyncQueueHead->next_log = fAsyncQueueHead;
	fAsyncQueueHead->prev_log = fAsyncQueueHead;
	fAsyncQueueHead->endpoint_chars = EHCI_QH_CHARS_EPS_HIGH
		| EHCI_QH_CHARS_RECHEAD;
	fAsyncQueueHead->endpoint_caps = 1 << EHCI_QH_CAPS_MULT_SHIFT;
	fAsyncQueueHead->overlay.next_phy = EHCI_ITEM_TERMINATE;

	WriteOpReg(EHCI_ASYNCLISTADDR, (uint32)fAsyncQueueHead->this_phy);
	TRACE("set the async list addr to 0x%08" B_PRIx32 "\n",
		ReadOpReg(EHCI_ASYNCLISTADDR));

	fInitOK = true;
	TRACE("EHCI host controller driver constructed\n");
	return B_OK;
}


EHCI::~EHCI()
{
	TRACE("tear down EHCI host controller driver\n");

	if (fOperationalRegisters != NULL) {
		WriteOpReg(EHCI_USBCMD, 0);
		WriteOpReg(EHCI_CONFIGFLAG, 0);
	}
	CancelAllPendingTransfers();

	int32 result = 0;
	fStopThreads = true;
	delete_sem(fAsyncAdvanceSem);
	delete_sem(fFinishTransfersSem);
	delete_sem(fFinishIsochronousTransfersSem);
	delete_sem(fCleanupSem);
	wait_for_thread(fFinishThread, &result);
	wait_for_thread(fCleanupThread, &result);
	wait_for_thread(fFinishIsochronousThread, &result);

	if (fInterruptPollThread >= 0)
		wait_for_thread(fInterruptPollThread, &result);
	else
		remove_io_interrupt_handler(fIRQ, InterruptHandler, (void *)this);

	LockIsochronous();
	isochronous_transfer_data *isoTransfer = fFirstIsochronousTransfer;
	while (isoTransfer) {
		isochronous_transfer_data *next = isoTransfer->link;
		delete isoTransfer;
		isoTransfer = next;
	}
	mutex_destroy(&fIsochronousLock);

	delete fRootHub;
	delete [] fFrameBandwidth;
	delete [] fItdEntries;
	delete [] fSitdEntries;
	delete_area(fPeriodicFrameListArea);
	delete_area(fRegisterArea);

	if (fUseMSI) {
		fPci->disable_msi(fDevice);
		fPci->unconfigure_msi(fDevice);
	}

}


status_t
EHCI::Start()
{
	TRACE("starting EHCI host controller\n");
	TRACE("usbcmd: 0x%08" B_PRIx32 "; usbsts: 0x%08" B_PRIx32 "\n",
		ReadOpReg(EHCI_USBCMD), ReadOpReg(EHCI_USBSTS));

	bool hasPerPortChangeEvent = (ReadCapReg32(EHCI_HCCPARAMS)
		& EHCI_HCCPARAMS_PPCEC) != 0;

	uint32 config = ReadOpReg(EHCI_USBCMD);
	config &= ~((EHCI_USBCMD_ITC_MASK << EHCI_USBCMD_ITC_SHIFT)
		| EHCI_USBCMD_PPCEE);
	uint32 frameListSize = (config >> EHCI_USBCMD_FLS_SHIFT)
		& EHCI_USBCMD_FLS_MASK;

	WriteOpReg(EHCI_USBCMD, config | EHCI_USBCMD_RUNSTOP
		| (hasPerPortChangeEvent ? EHCI_USBCMD_PPCEE : 0)
		| EHCI_USBCMD_ASENABLE | EHCI_USBCMD_PSENABLE
		| (frameListSize << EHCI_USBCMD_FLS_SHIFT)
		| (1 << EHCI_USBCMD_ITC_SHIFT));

	switch (frameListSize) {
		case 0:
			TRACE("frame list size 1024\n");
			break;
		case 1:
			TRACE("frame list size 512\n");
			break;
		case 2:
			TRACE("frame list size 256\n");
			break;
		default:
			TRACE_ALWAYS("unknown frame list size\n");
	}

	bool running = false;
	for (int32 i = 0; i < 10; i++) {
		uint32 status = ReadOpReg(EHCI_USBSTS);
		TRACE("try %" B_PRId32 ": status 0x%08" B_PRIx32 "\n", i, status);

		if (status & EHCI_USBSTS_HCHALTED) {
			snooze(10000);
		} else {
			running = true;
			break;
		}
	}

	if (!running) {
		TRACE_ERROR("host controller didn't start\n");
		return B_ERROR;
	}

	// route all ports to us
	WriteOpReg(EHCI_CONFIGFLAG, EHCI_CONFIGFLAG_FLAG);
	snooze(10000);

	fRootHubAddress = AllocateAddress();
	fRootHub = new(std::nothrow) EHCIRootHub(RootObject(), fRootHubAddress);
	if (!fRootHub) {
		TRACE_ERROR("no memory to allocate root hub\n");
		return B_NO_MEMORY;
	}

	if (fRootHub->InitCheck() != B_OK) {
		TRACE_ERROR("root hub failed init check\n");
		return fRootHub->InitCheck();
	}

	SetRootHub(fRootHub);

	fRootHub->RegisterNode(Node());

	TRACE_ALWAYS("successfully started the controller\n");
	return BusManager::Start();
}


status_t
EHCI::StartDebugTransfer(Transfer *transfer)
{
	static transfer_data transferData;

	transferData.queue_head = CreateQueueHead();
	if (transferData.queue_head == NULL)
		return B_NO_MEMORY;

	Pipe *pipe = transfer->TransferPipe();
	status_t result = InitQueueHead(transferData.queue_head, pipe);
	if (result != B_OK) {
		FreeQueueHead(transferData.queue_head);
		return result;
	}

	if ((pipe->Type() & USB_OBJECT_CONTROL_PIPE) != 0) {
		result = FillQueueWithRequest(transfer, transferData.queue_head,
			&transferData.data_descriptor, &transferData.incoming, false);
	} else {
		result = FillQueueWithData(transfer, transferData.queue_head,
			&transferData.data_descriptor, &transferData.incoming, false);
	}

	if (result != B_OK) {
		FreeQueueHead(transferData.queue_head);
		return result;
	}

	if ((pipe->Type() & USB_OBJECT_INTERRUPT_PIPE) != 0)
		LinkPeriodicDebugQueueHead(transferData.queue_head, pipe);
	else
		LinkAsyncDebugQueueHead(transferData.queue_head);

	// we abuse the callback cookie to hold our transfer data
	transfer->SetCallback(NULL, &transferData);
	return B_OK;
}


void
EHCI::LinkAsyncDebugQueueHead(ehci_qh *queueHead)
{
	ehci_qh *prevHead = fAsyncQueueHead->prev_log;
	queueHead->next_phy = fAsyncQueueHead->this_phy;
	queueHead->next_log = fAsyncQueueHead;
	queueHead->prev_log = prevHead;
	fAsyncQueueHead->prev_log = queueHead;
	prevHead->next_log = queueHead;
	prevHead->next_phy = queueHead->this_phy;
}


void
EHCI::LinkPeriodicDebugQueueHead(ehci_qh *queueHead, Pipe *pipe)
{
	if (pipe->Speed() == USB_SPEED_HIGHSPEED)
		queueHead->endpoint_caps |= (0xff << EHCI_QH_CAPS_ISM_SHIFT);
	else {
		queueHead->endpoint_caps |= (0x01 << EHCI_QH_CAPS_ISM_SHIFT);
		queueHead->endpoint_caps |= (0x1c << EHCI_QH_CAPS_SCM_SHIFT);
	}

	ehci_qh *interruptQueue = &fInterruptEntries[0].queue_head;
	queueHead->next_phy = interruptQueue->next_phy;
	queueHead->next_log = interruptQueue->next_log;
	queueHead->prev_log = interruptQueue;
	if (interruptQueue->next_log)
		interruptQueue->next_log->prev_log = queueHead;
	interruptQueue->next_log = queueHead;
	interruptQueue->next_phy = queueHead->this_phy;
}


status_t
EHCI::CheckDebugTransfer(Transfer *transfer)
{
	bool transferOK = false;
	bool transferError = false;
	transfer_data *transferData = (transfer_data *)transfer->CallbackCookie();
	ehci_qtd *descriptor = transferData->queue_head->element_log;

	while (descriptor) {
		uint32 status = descriptor->token;
		if ((status & EHCI_QTD_STATUS_ACTIVE) != 0) {
			// still in progress
			break;
		}

		if ((status & EHCI_QTD_STATUS_ERRMASK) != 0) {
			transferError = true;
			break;
		}

		if ((descriptor->next_phy & EHCI_ITEM_TERMINATE) != 0) {
			// we arrived at the last (stray) descriptor, we're done
			transferOK = true;
			break;
		}

		if (((status >> EHCI_QTD_PID_SHIFT) & EHCI_QTD_PID_MASK)
				== EHCI_QTD_PID_IN
			&& ((status >> EHCI_QTD_BYTES_SHIFT) & EHCI_QTD_BYTES_MASK) != 0) {
			// a short packet condition existed on this descriptor
			if (descriptor->alt_next_log != NULL) {
				descriptor = descriptor->alt_next_log;
				continue;
			}

			transferOK = true;
			break;
		}

		descriptor = descriptor->next_log;
	}

	if (!transferOK && !transferError) {
		spin(75);
		return B_DEV_PENDING;
	}

	if (transferOK) {
		bool nextDataToggle = false;
		if (transferData->data_descriptor != NULL && transferData->incoming) {
			// data to read out
			generic_io_vec *vector = transfer->Vector();
			size_t vectorCount = transfer->VectorCount();

			ReadDescriptorChain(transferData->data_descriptor,
				vector, vectorCount, transfer->IsPhysical(), &nextDataToggle);
		} else if (transferData->data_descriptor != NULL)
			ReadActualLength(transferData->data_descriptor, &nextDataToggle);

		transfer->TransferPipe()->SetDataToggle(nextDataToggle);
	}

	CleanupDebugTransfer(transfer);
	return transferOK ? B_OK : B_IO_ERROR;
}


void
EHCI::CancelDebugTransfer(Transfer *transfer)
{
	transfer_data *transferData = (transfer_data *)transfer->CallbackCookie();

	// clear the active bit so the descriptors are canceled
	ehci_qtd *descriptor = transferData->queue_head->element_log;
	while (descriptor != NULL) {
		descriptor->token &= ~EHCI_QTD_STATUS_ACTIVE;
		descriptor = descriptor->next_log;
	}

	transfer->Finished(B_CANCELED, 0);
	CleanupDebugTransfer(transfer);
}


void
EHCI::CleanupDebugTransfer(Transfer *transfer)
{
	transfer_data *transferData = (transfer_data *)transfer->CallbackCookie();
	ehci_qh *queueHead = transferData->queue_head;
	ehci_qh *prevHead = queueHead->prev_log;
	if (prevHead != NULL) {
		prevHead->next_phy = queueHead->next_phy;
		prevHead->next_log = queueHead->next_log;
	}

	ehci_qh *nextHead = queueHead->next_log;
	if (nextHead != NULL)
		nextHead->prev_log = queueHead->prev_log;

	queueHead->next_phy = fAsyncQueueHead->this_phy;
	queueHead->prev_log = NULL;
	queueHead->next_log = NULL;

	// wait for async advance to ensure the controller does not access this
	// queue head anymore.
	spin(125);

	FreeQueueHead(queueHead);
}


status_t
EHCI::SubmitTransfer(Transfer *transfer)
{
	// short circuit the root hub
	if (transfer->TransferPipe()->DeviceAddress() == fRootHubAddress)
		return fRootHub->ProcessTransfer(this, transfer);

	Pipe *pipe = transfer->TransferPipe();
	if ((pipe->Type() & USB_OBJECT_ISO_PIPE) != 0)
		return SubmitIsochronous(transfer);

	status_t result = transfer->InitKernelAccess();
	if (result != B_OK)
		return result;

	ehci_qh *queueHead = CreateQueueHead();
	if (!queueHead) {
		TRACE_ERROR("failed to allocate queue head\n");
		return B_NO_MEMORY;
	}

	result = InitQueueHead(queueHead, pipe);
	if (result != B_OK) {
		TRACE_ERROR("failed to init queue head\n");
		FreeQueueHead(queueHead);
		return result;
	}

	bool directionIn;
	ehci_qtd *dataDescriptor;
	if ((pipe->Type() & USB_OBJECT_CONTROL_PIPE) != 0) {
		result = FillQueueWithRequest(transfer, queueHead, &dataDescriptor,
			&directionIn, true);
	} else {
		result = FillQueueWithData(transfer, queueHead, &dataDescriptor,
			&directionIn, true);
	}

	if (result != B_OK) {
		TRACE_ERROR("failed to fill transfer queue with data\n");
		FreeQueueHead(queueHead);
		return result;
	}

	result = AddPendingTransfer(transfer, queueHead, dataDescriptor,
		directionIn);
	if (result != B_OK) {
		TRACE_ERROR("failed to add pending transfer\n");
		FreeQueueHead(queueHead);
		return result;
	}

#ifdef TRACE_USB
	TRACE("linking queue\n");
	print_queue(queueHead);
#endif

	if ((pipe->Type() & USB_OBJECT_INTERRUPT_PIPE) != 0)
		result = LinkInterruptQueueHead(queueHead, pipe);
	else
		result = LinkQueueHead(queueHead);

	if (result != B_OK) {
		TRACE_ERROR("failed to link queue head\n");
		FreeQueueHead(queueHead);
		return result;
	}

	return B_OK;
}


// Microframe slots between consecutive packets within an iTD, derived from the
// endpoint's bInterval (2^(bInterval-1) microframes, capped at the 8 an iTD
// spans). Every walk over an iTD's tokens must use the same stride the fill
// used, or unprogrammed slots are mapped onto packet descriptors and reported
// as failed packets.
static inline uint32
itd_slot_stride(Pipe *pipe)
{
	uint32 stride = 1;
	if (pipe != NULL && pipe->Interval() > 1)
		stride = 1u << (pipe->Interval() - 1);
	return stride > 8 ? 8 : stride;
}


status_t
EHCI::SubmitIsochronous(Transfer *transfer)
{
	Pipe *pipe = transfer->TransferPipe();
	bool directionIn = (pipe->Direction() == Pipe::In);
	usb_isochronous_data *isochronousData = transfer->IsochronousData();
	size_t packetSize = transfer->DataLength();
#ifdef TRACE_USB
	size_t restSize = packetSize % isochronousData->packet_count;
#endif
	packetSize /= isochronousData->packet_count;
	uint16 currentFrame;

	// A high bandwidth endpoint moves up to three packets in a microframe:
	// that is what one of its iTD transactions may carry.
	const size_t maxTransactionSize
		= pipe->MaxPacketSize() * (pipe->MaxBurst() + 1);
	if (packetSize > maxTransactionSize) {
		TRACE_ERROR("isochronous packetSize %" B_PRIuSIZE " is bigger than "
			"the %" B_PRIuSIZE " bytes the pipe moves in a microframe\n",
			packetSize, maxTransactionSize);
		return B_BAD_VALUE;
	}

	// Honour the caller's per-packet request_length values instead of
	// flattening the transfer into packet_count equal slices. Variable-length
	// packets are how USB audio reaches a fractional data rate -- 44.1 kHz
	// over 1 ms service intervals is 44 frames in some packets and 45 in
	// others -- and slicing uniformly shifts the device's frame alignment on
	// every such transfer. The sizes are only trusted when they are
	// consistent: each within wMaxPacketSize, and together covering exactly
	// the data being sent. Anything else keeps the uniform behaviour.
	// OUT only: ReadIsochronousDescriptorChain() still walks the buffer in
	// uniform packetSize steps, so an IN transfer laid out by request_length
	// would be read back from the wrong offsets.
	const usb_iso_packet_descriptor *packetDescriptors
		= isochronousData->packet_descriptors;
	bool usePacketLengths = false;
	if (!directionIn && packetDescriptors != NULL) {
		size_t lengthSum = 0;
		size_t maxLength = 0;
		for (uint32 i = 0; i < isochronousData->packet_count; i++) {
			size_t length = packetDescriptors[i].request_length;
			lengthSum += length;
			if (length > maxLength)
				maxLength = length;
		}
		usePacketLengths = lengthSum == transfer->DataLength()
			&& lengthSum > 0 && maxLength <= maxTransactionSize;
	}

	status_t result = transfer->InitKernelAccess();
	if (result != B_OK)
		return result;

	// Ignore the fact that the last descriptor might need less bandwidth.
	// The overhead is not worthy.
	uint16 bandwidth = transfer->Bandwidth() / isochronousData->packet_count;

	TRACE("isochronous transfer descriptor bandwidth %d\n", bandwidth);

	// The following holds the list of transfer descriptor of the
	// isochronous request. It is used to quickly remove all the isochronous
	// descriptors from the frame list, as descriptors are not link to each
	// other in a queue like for every other transfer.
	// Size this by the descriptors the fill loop below will actually create,
	// not by packet_count. packetSize is an integer division, so a length that
	// is not a multiple of packet_count leaves a remainder that becomes one
	// extra short packet -- and with one packet per service interval that
	// extra packet needs an extra iTD. (Stock placed 8 packets per iTD, where
	// the spare slots absorbed it.)
	const uint32 packetsPerItd = 8 / itd_slot_stride(pipe);
	const size_t packetsNeeded = packetSize > 0
		? (transfer->DataLength() + packetSize - 1) / packetSize
		: isochronousData->packet_count;
	const uint32 itdCount
		= (uint32)((packetsNeeded + packetsPerItd - 1) / packetsPerItd);

	ehci_itd **isoRequest
		= new(std::nothrow) ehci_itd *[itdCount];
	if (isoRequest == NULL) {
		TRACE("failed to create isoRequest array!\n");
		return B_NO_MEMORY;
	}

	TRACE("isochronous submitted size=%" B_PRIuSIZE " bytes, TDs=%" B_PRIu32
		", maxPacketSize=%" B_PRIuSIZE ", packetSize=%" B_PRIuSIZE
		", restSize=%" B_PRIuSIZE "\n", transfer->DataLength(),
		isochronousData->packet_count, pipe->MaxPacketSize(), packetSize,
		restSize);

	// Find the entry where to start inserting the first Isochronous descriptor
	if ((isochronousData->flags & USB_ISO_ASAP) != 0 ||
		isochronousData->starting_frame_number == NULL) {

		// Chain off THIS pipe's previous transfer, not a controller-global
		// anchor: see the iso_anchor comment in the header.
		//
		// The frame a new transfer would start at: one frame more than the
		// threshold, because the descriptors are linked after this read,
		// and a controller that caches a whole frame (IST) had often fetched
		// the first one's frame already, so its first packet never ran (a
		// fifth of a microphone's transactions on an AC100, whose transfers
		// are four packets).
		uint32 frameIndex = ReadOpReg(EHCI_FRINDEX);
		uint32 now = (frameIndex / 8) & (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
		uint32 firstFree = ((frameIndex + fThreshold) / 8 + 1)
			& (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
		TRACE("threshold: %" B_PRIu32 "\n", fThreshold);

		int32 anchor = GetIsoAnchor(pipe);
		if (anchor != -1 && fFirstIsochronousTransfer != NULL) {
			// The anchor must not be before the frame a new transfer would
			// start at. A transfer queued after its predecessor's last frame
			// had passed was linked into frames the controller had left: its
			// first descriptors stayed active, were not seen by the
			// finisher, which only looks a few frames back, and ran a whole
			// frame list later into the buffer of a transfer that was long
			// finished.
			// Frames are counted modulo the whole frame list, so a transfer
			// queued up to a virtual frame list ahead (128 ms; a sound card
			// keeps about 100 ms queued) is not mistaken for one whose
			// frames have passed.
			uint32 ahead = ((uint32)anchor - now)
				& (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
			uint32 margin = (firstFree - now)
				& (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
			if (ahead < margin || ahead >= EHCI_VFRAMELIST_ENTRIES_COUNT)
				anchor = -1;
		}

		// find the first available frame with enough bandwidth.
		// This should always be the case, as defining the starting frame
		// number in the driver makes no sense for many reason, one of which
		// is that frame numbers value are host controller specific, and the
		// driver does not know which host controller is running.
		if (fFirstIsochronousTransfer != NULL && anchor != -1)
			currentFrame = anchor;
		else
			currentFrame = firstFree;
	} else {
		// Find out if the frame number specified has enough bandwidth,
		// otherwise find the first next available frame with enough bandwidth
		currentFrame = *isochronousData->starting_frame_number
			& (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
	}

	// currentFrame counts frames modulo the whole frame list, so the anchor
	// it leaves tells which turn of the controller the transfer belongs to;
	// only the virtual frame list's tables are indexed modulo their size.

	TRACE("isochronous starting frame=%d\n", currentFrame);

	uint16 itdIndex = 0;
	size_t dataLength = transfer->DataLength();
	void* bufferLog;
	phys_addr_t bufferPhy;
	if (fStack->AllocateChunk(&bufferLog, &bufferPhy, dataLength) != B_OK) {
		TRACE_ERROR("unable to allocate itd buffer\n");
		delete[] isoRequest;
		return B_NO_MEMORY;
	}

	// Only an OUT buffer needs clearing, so that nothing stale is sent where
	// the caller's vectors fall short of the length. An IN buffer is never
	// read beyond what the controller stored in it: for an IN transaction
	// the controller writes the number of bytes it received into the
	// length field, and ReadIsochronousDescriptorChain() copies only those.
	// On ARM the pool is mapped uncached, where clearing cost about 5 ms per
	// MB on an AC100: a webcam queues 92 KB transfers for 10 KB of data, and
	// the memset was nine tenths of the time spent queuing them.
	if (!directionIn)
		memset(bufferLog, 0, dataLength);

	// Copy the caller's payload into the bounce buffer before any descriptor
	// goes live in the periodic schedule. The iTDs below point only at this
	// buffer, and nothing else ever fills it for an OUT transfer:
	// WriteIsochronousDescriptorChain(), which is meant to, returns 0 without
	// doing anything. Every isochronous OUT transfer has therefore sent the
	// zeros from the memset above.
	if (!directionIn) {
		// Make the caller's vectors reachable from kernel space before
		// copying: a user-space isochronous OUT (via usb_raw, say) is
		// otherwise an unmapped source address. usb_audio hands over kernel
		// buffers, where this is a no-op, but the copy has to be correct for
		// any submitter.
		status_t accessStatus = transfer->PrepareKernelAccess();
		if (accessStatus != B_OK) {
			TRACE_ERROR("failed to prepare kernel access for isochronous "
				"out data\n");
			fStack->FreeChunk(bufferLog, bufferPhy, dataLength);
			delete[] isoRequest;
			return accessStatus;
		}

		generic_io_vec *vector = transfer->Vector();
		size_t vectorCount = transfer->VectorCount();
		const bool physical = transfer->IsPhysical();
		size_t bufferOffset = 0;
		for (size_t i = 0; i < vectorCount && bufferOffset < dataLength; i++) {
			size_t length = min_c((size_t)vector[i].length,
				dataLength - bufferOffset);
			status_t copyStatus = generic_memcpy(
				(generic_addr_t)bufferLog + bufferOffset, false,
				vector[i].base, physical, length);
			if (copyStatus != B_OK) {
				TRACE_ERROR("failed to copy isochronous out data\n");
				fStack->FreeChunk(bufferLog, bufferPhy, dataLength);
				delete[] isoRequest;
				return copyStatus;
			}
			bufferOffset += length;
		}
	}

	phys_addr_t currentPhy = bufferPhy;
	// Place one packet per SERVICE INTERVAL rather than one per microframe. An
	// iTD spans 8 microframes, so an endpoint with bInterval 4 (2^3 = 8
	// microframes = 1 ms) gets a single packet in slot 0 and its next packet
	// goes in the next frame-list frame. Filling all 8 slots regardless hands
	// such a device eight packets per service interval and leaves its clock
	// recovery to reassemble them. bInterval 0 or 1 keeps all 8 slots, which is
	// byte-identical to the previous behaviour.
	uint32 uframeStride = itd_slot_stride(pipe);
	uint32 frameStride = 1;
	if (pipe->Interval() > 1 && (1u << (pipe->Interval() - 1)) > 8) {
		// Longer than one frame-list frame: one packet per iTD, and whole
		// frames are skipped between descriptors.
		frameStride = (1u << (pipe->Interval() - 1)) / 8;
	}

	uint32 frameCount = 0;
	uint32 packetIndex = 0;
	while (dataLength > 0 && itdIndex < itdCount) {
		ehci_itd* itd = CreateItdDescriptor();
		isoRequest[itdIndex++] = itd;
		uint16 pg = 0;
		itd->buffer_phy[pg] = currentPhy & 0xfffff000;
		uint32 offset = currentPhy & 0xfff;
		TRACE("isochronous created itd, filling it with phy %" B_PRIxPHYSADDR
			"\n", currentPhy);
		for (int32 i = 0; i < 8 && dataLength > 0;
				i += (int32)uframeStride) {
			size_t length = usePacketLengths
				&& packetIndex < isochronousData->packet_count
				? min_c(dataLength,
					(size_t)packetDescriptors[packetIndex].request_length)
				: min_c(dataLength, packetSize);
			packetIndex++;
			itd->token[i] = EHCI_ITD_STATUS(EHCI_ITD_STATUS_ACTIVE)
				| EHCI_ITD_TLENGTH(length) | EHCI_ITD_PG(pg) | EHCI_ITD_TOFFSET(offset);
			itd->last_token = i;
			TRACE("isochronous filled slot %" B_PRId32 " 0x%" B_PRIx32 "\n", i,
				itd->token[i]);
			dataLength -= length;
			offset += length;
			if (offset > 0xfff && pg < 6) {
				// The packet runs into the next page, and the controller
				// continues it at the next page pointer. That holds for the
				// transfer's last packet as well: leaving its pointer unset
				// sent the end of that packet to physical address 0, over
				// whatever the kernel keeps there.
				itd->buffer_phy[pg + 1]
					= (currentPhy + B_PAGE_SIZE) & 0xfffff000;
			}
			if (dataLength > 0 && offset > 0xfff) {
				offset -= B_PAGE_SIZE;
				currentPhy += B_PAGE_SIZE;
				pg++;
			}
			if (dataLength <= 0)
				itd->token[i] |= EHCI_ITD_IOC;
		}

		currentPhy += (offset & 0xfff) - (currentPhy & 0xfff);

		itd->buffer_phy[0] |= EHCI_ITD_ENDPOINT(pipe->EndpointAddress())
			| EHCI_ITD_ADDRESS(pipe->DeviceAddress());
		itd->buffer_phy[1] |= EHCI_ITD_MAXPACKETSIZE(pipe->MaxPacketSize())
				| EHCI_ITD_DIR(directionIn);
		itd->buffer_phy[2] |= EHCI_ITD_MUL(pipe->MaxBurst() + 1);

		TRACE("isochronous filled itd buffer_phy[0,1,2] 0x%" B_PRIx32 ", 0x%"
			B_PRIx32 " 0x%" B_PRIx32 "\n",
			itd->buffer_phy[0], itd->buffer_phy[1], itd->buffer_phy[2]);

		if (!LockIsochronous())
			continue;
		uint16 virtualFrame
			= currentFrame & (EHCI_VFRAMELIST_ENTRIES_COUNT - 1);
		itd->frame = virtualFrame;
		LinkITDescriptors(itd, &fItdEntries[virtualFrame]);
		UnlockIsochronous();
		fFrameBandwidth[virtualFrame] -= bandwidth;
		currentFrame = (currentFrame + frameStride)
			& (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
		frameCount++;
	}

	TRACE("isochronous filled itds count %d\n", itdIndex);

	// Add transfer to the list
	result = AddPendingIsochronousTransfer(transfer, isoRequest,
		itdIndex - 1, directionIn, bufferPhy, bufferLog,
		transfer->DataLength());
	if (result != B_OK) {
		TRACE_ERROR("failed to add pending isochronous transfer\n");
		for (uint32 i = 0; i < itdIndex; i++)
			FreeDescriptor(isoRequest[i]);
		delete[] isoRequest;
		return result;
	}

	TRACE("appended isochronous transfer by starting at frame number %d\n",
		currentFrame);
	// currentFrame already names the first frame this transfer did not use:
	// the fill loop advances it after linking each descriptor. Stock added a
	// further +1 here, which left one idle frame between consecutive
	// transfers. That was invisible while every transfer was packed eight
	// packets to an iTD and spanned only a few frames, but once packets are
	// placed one per service interval a transfer spans exactly as many frames
	// as it has packets, and the extra frame becomes a permanent rate error:
	// 20 ms of audio delivered every 21 ms, i.e. 44.1 kHz played at 42 kHz.
	SetIsoAnchor(pipe, currentFrame);

	// Wake up the isochronous finisher thread
	release_sem_etc(fFinishIsochronousTransfersSem, 1 /*frameCount*/,
		B_DO_NOT_RESCHEDULE);

	return B_OK;
}


isochronous_transfer_data *
EHCI::FindIsochronousTransfer(ehci_itd *itd)
{
	// Simply check every last descriptor of the isochronous transfer list
	isochronous_transfer_data *transfer = fFirstIsochronousTransfer;
	if (transfer) {
		while (transfer->descriptors[transfer->last_to_process]
			!= itd) {
			transfer = transfer->link;
			if (!transfer)
				break;
		}
	}
	return transfer;
}


status_t
EHCI::NotifyPipeChange(Pipe *pipe, usb_change change)
{
	TRACE("pipe change %d for pipe %p\n", change, pipe);
	switch (change) {
		case USB_CHANGE_CREATED:
		case USB_CHANGE_DESTROYED: {
			// ToDo: we should create and keep a single queue head
			// for all transfers to/from this pipe
			break;
		}

		case USB_CHANGE_PIPE_POLICY_CHANGED: {
			// ToDo: for isochronous pipes we might need to adapt to new
			// pipe policy settings here
			break;
		}
	}

	return B_OK;
}


status_t
EHCI::GetPortStatus(uint8 index, usb_port_status *status)
{
	if (index >= fPortCount)
		return B_BAD_INDEX;

	status->status = status->change = 0;
	uint32 portStatus = ReadOpReg(EHCI_PORTSC + index * sizeof(uint32));

	// build the status
	if (portStatus & EHCI_PORTSC_CONNSTATUS)
		status->status |= PORT_STATUS_CONNECTION;
	if (portStatus & EHCI_PORTSC_ENABLE)
		status->status |= PORT_STATUS_ENABLE;
	if ((fFlags & kIntegratedTT) != 0) {
		// the integrated transaction translator handles all speeds
		switch ((portStatus >> EHCI_PORTSC_PSPD_SHIFT) & EHCI_PORTSC_PSPD_MASK) {
			case EHCI_PORTSC_PSPD_HIGH:
				status->status |= PORT_STATUS_HIGH_SPEED;
				break;
			case EHCI_PORTSC_PSPD_LOW:
				status->status |= PORT_STATUS_LOW_SPEED;
				break;
		}
	} else if (portStatus & EHCI_PORTSC_ENABLE)
		status->status |= PORT_STATUS_HIGH_SPEED;
	if (portStatus & EHCI_PORTSC_OCACTIVE)
		status->status |= PORT_STATUS_OVER_CURRENT;
	if (portStatus & EHCI_PORTSC_PORTRESET)
		status->status |= PORT_STATUS_RESET;
	if (portStatus & EHCI_PORTSC_PORTPOWER)
		status->status |= PORT_STATUS_POWER;
	if (portStatus & EHCI_PORTSC_SUSPEND)
		status->status |= PORT_STATUS_SUSPEND;
	if ((fFlags & kIntegratedTT) == 0 && (portStatus & EHCI_PORTSC_DMINUS))
		status->status |= PORT_STATUS_LOW_SPEED;

	// build the change
	if (portStatus & EHCI_PORTSC_CONNCHANGE)
		status->change |= PORT_STATUS_CONNECTION;
	if (portStatus & EHCI_PORTSC_ENABLECHANGE)
		status->change |= PORT_STATUS_ENABLE;
	if (portStatus & EHCI_PORTSC_OCCHANGE)
		status->change |= PORT_STATUS_OVER_CURRENT;

	// there are no bits to indicate suspend and reset change
	if (fPortResetChange & (1 << index))
		status->change |= PORT_STATUS_RESET;
	if (fPortSuspendChange & (1 << index))
		status->change |= PORT_STATUS_SUSPEND;

	return B_OK;
}


status_t
EHCI::SetPortFeature(uint8 index, uint16 feature)
{
	if (index >= fPortCount)
		return B_BAD_INDEX;

	uint32 portRegister = EHCI_PORTSC + index * sizeof(uint32);
	uint32 portStatus = ReadOpReg(portRegister) & EHCI_PORTSC_DATAMASK;

	switch (feature) {
		case PORT_SUSPEND:
			return SuspendPort(index);

		case PORT_RESET:
			return ResetPort(index);

		case PORT_POWER:
			WriteOpReg(portRegister, portStatus | EHCI_PORTSC_PORTPOWER);
			return B_OK;
	}

	return B_BAD_VALUE;
}


status_t
EHCI::ClearPortFeature(uint8 index, uint16 feature)
{
	if (index >= fPortCount)
		return B_BAD_INDEX;

	uint32 portRegister = EHCI_PORTSC + index * sizeof(uint32);
	uint32 portStatus = ReadOpReg(portRegister) & EHCI_PORTSC_DATAMASK;

	switch (feature) {
		case PORT_ENABLE:
			WriteOpReg(portRegister, portStatus & ~EHCI_PORTSC_ENABLE);
			return B_OK;

		case PORT_POWER:
			WriteOpReg(portRegister, portStatus & ~EHCI_PORTSC_PORTPOWER);
			return B_OK;

		case C_PORT_CONNECTION:
			WriteOpReg(portRegister, portStatus | EHCI_PORTSC_CONNCHANGE);
			return B_OK;

		case C_PORT_ENABLE:
			WriteOpReg(portRegister, portStatus | EHCI_PORTSC_ENABLECHANGE);
			return B_OK;

		case C_PORT_OVER_CURRENT:
			WriteOpReg(portRegister, portStatus | EHCI_PORTSC_OCCHANGE);
			return B_OK;

		case C_PORT_RESET:
			fPortResetChange &= ~(1 << index);
			return B_OK;

		case C_PORT_SUSPEND:
			fPortSuspendChange &= ~(1 << index);
			return B_OK;
	}

	return B_BAD_VALUE;
}


status_t
EHCI::ResetPort(uint8 index)
{
	TRACE("reset port %d\n", index);
	uint32 portRegister = EHCI_PORTSC + index * sizeof(uint32);
	uint32 portStatus = ReadOpReg(portRegister) & EHCI_PORTSC_DATAMASK;

	if ((fFlags & kIntegratedTT) == 0 && (portStatus & EHCI_PORTSC_DMINUS)) {
		TRACE_ALWAYS("lowspeed device connected, giving up port ownership\n");
		// there is a lowspeed device connected.
		// we give the ownership to a companion controller.
		WriteOpReg(portRegister, portStatus | EHCI_PORTSC_PORTOWNER);
		fPortResetChange |= (1 << index);
		// The device is now on a companion controller which this explore
		// pass may already have walked (UHCI sorts before EHCI in
		// fBusManagers on ICH-class chipsets), so without this it waits out a
		// full USB_DELAY_HUB_EXPLORE before anyone looks at it.
		fStack->TriggerExplore();
		return B_OK;
	}

	// enable reset signaling
	WriteOpReg(portRegister, (portStatus & ~EHCI_PORTSC_ENABLE)
		| EHCI_PORTSC_PORTRESET);
	snooze(50000);

	// disable reset signaling
	portStatus = ReadOpReg(portRegister) & EHCI_PORTSC_DATAMASK;
	WriteOpReg(portRegister, portStatus & ~EHCI_PORTSC_PORTRESET);
	snooze(2000);

	portStatus = ReadOpReg(portRegister) & EHCI_PORTSC_DATAMASK;
	if (portStatus & EHCI_PORTSC_PORTRESET) {
		TRACE_ERROR("port reset won't complete\n");
		return B_ERROR;
	}

	if ((fFlags & kIntegratedTT) == 0 && (portStatus & EHCI_PORTSC_ENABLE) == 0) {
		TRACE_ALWAYS("fullspeed device connected, giving up port ownership\n");
		// the port was not enabled, this means that no high speed device is
		// attached to this port. we give up ownership to a companion controler
		WriteOpReg(portRegister, portStatus | EHCI_PORTSC_PORTOWNER);
		// Same as the lowspeed path above: the device has just moved to a
		// companion controller that this explore pass has probably already
		// visited, so ask for another pass rather than letting it wait a full
		// second. Some devices do not survive that wait: a cold MidiSport 2x2
		// gives the host only ~780 ms after its warm re-attach before it
		// re-asserts DISCON.
		fStack->TriggerExplore();
	}

	fPortResetChange |= (1 << index);
	return B_OK;
}


status_t
EHCI::SuspendPort(uint8 index)
{
	uint32 portRegister = EHCI_PORTSC + index * sizeof(uint32);
	uint32 portStatus = ReadOpReg(portRegister) & EHCI_PORTSC_DATAMASK;
	WriteOpReg(portRegister, portStatus | EHCI_PORTSC_SUSPEND);
	fPortSuspendChange |= (1 << index);
	return B_OK;
}


status_t
EHCI::ControllerReset()
{
	// halt the controller first
	WriteOpReg(EHCI_USBCMD, 0);
	snooze(10000);

	// then reset it
	WriteOpReg(EHCI_USBCMD, EHCI_USBCMD_HCRESET);

	int32 tries = 5;
	while (ReadOpReg(EHCI_USBCMD) & EHCI_USBCMD_HCRESET) {
		snooze(10000);
		if (tries-- < 0)
			return B_ERROR;
	}

	if ((fFlags & kIntegratedTT) != 0) {
		// the reset put the dual role controller back into idle mode
		WriteOpReg(EHCI_USBMODE, (ReadOpReg(EHCI_USBMODE)
			& ~EHCI_USBMODE_CM_MASK) | EHCI_USBMODE_CM_HOST);

		// The reset also cleared the TX FIFO fill threshold, which Linux'
		// ehci-tegra.c sets to 10 on Tegra 2
		WriteOpReg(EHCI_TXFILLTUNING, 10 << EHCI_TXFILLTUNING_THRES_SHIFT);
		// bursts of 8 words both ways, as the Tegra 2 TRM asks (26.3.6)
		WriteOpReg(EHCI_BURSTSIZE, (8 << 8) | 8);
	}

	return B_OK;
}


status_t
EHCI::LightReset()
{
	return B_ERROR;
}


int32
EHCI::InterruptHandler(void *data)
{
	return ((EHCI *)data)->Interrupt();
}


int32
EHCI::Interrupt()
{
	acquire_spinlock(&fInterruptLock);

	// check if any interrupt was generated
	uint32 status = ReadOpReg(EHCI_USBSTS) & EHCI_USBSTS_INTMASK;
	if ((status & fEnabledInterrupts) == 0) {
		if (status != 0) {
			TRACE("discarding not enabled interrupts 0x%08" B_PRIx32 "\n",
				status);
			WriteOpReg(EHCI_USBSTS, status);
		}

		release_spinlock(&fInterruptLock);
		return B_UNHANDLED_INTERRUPT;
	}

	bool asyncAdvance = false;
	bool finishTransfers = false;
	int32 result = B_HANDLED_INTERRUPT;

	if (status & EHCI_USBSTS_USBINT) {
		TRACE("transfer finished\n");
		result = B_INVOKE_SCHEDULER;
		finishTransfers = true;
	}

	if (status & EHCI_USBSTS_USBERRINT) {
		TRACE("transfer error\n");
		result = B_INVOKE_SCHEDULER;
		finishTransfers = true;
	}

	if (status & EHCI_USBSTS_FLROLLOVER)
		TRACE("frame list rollover\n");

	if (status & EHCI_USBSTS_PORTCHANGE)
		TRACE("port change detected\n");

	if (status & EHCI_USBSTS_INTONAA) {
		TRACE("interrupt on async advance\n");
		asyncAdvance = true;
		result = B_INVOKE_SCHEDULER;
	}

	if (status & EHCI_USBSTS_HOSTSYSERR)
		TRACE_ERROR("host system error!\n");

	WriteOpReg(EHCI_USBSTS, status);
	release_spinlock(&fInterruptLock);

	if (asyncAdvance)
		release_sem_etc(fAsyncAdvanceSem, 1, B_DO_NOT_RESCHEDULE);
	if (finishTransfers)
		release_sem_etc(fFinishTransfersSem, 1, B_DO_NOT_RESCHEDULE);

	return result;
}


int32
EHCI::InterruptPollThread(void *data)
{
	EHCI *ehci = (EHCI *)data;

	while (!ehci->fStopThreads) {
		// TODO: this could be handled much better by only polling when there
		// are actual transfers going on...
		snooze(1000);

		cpu_status status = disable_interrupts();
		ehci->Interrupt();
		restore_interrupts(status);
	}

	return 0;
}


status_t
EHCI::AddPendingTransfer(Transfer *transfer, ehci_qh *queueHead,
	ehci_qtd *dataDescriptor, bool directionIn)
{
	transfer_data *data = new(std::nothrow) transfer_data;
	if (!data)
		return B_NO_MEMORY;

	data->transfer = transfer;
	data->queue_head = queueHead;
	data->data_descriptor = dataDescriptor;
	data->incoming = directionIn;
	data->canceled = false;
	data->link = NULL;

	if (!Lock()) {
		delete data;
		return B_ERROR;
	}

	// We do not support queuing other transfers in tandem with a fragmented one.
	transfer_data *it = fFirstTransfer;
	while (it) {
		if (it->transfer && it->transfer->TransferPipe() == transfer->TransferPipe()
				&& it->transfer->IsFragmented()) {
			TRACE_ERROR("cannot submit transfer: a fragmented transfer is queued\n");

			Unlock();
			delete data;
			return B_DEV_RESOURCE_CONFLICT;
		}

		it = it->link;
	}

	if (fLastTransfer)
		fLastTransfer->link = data;
	else
		fFirstTransfer = data;

	fLastTransfer = data;
	Unlock();

	return B_OK;
}


status_t
EHCI::AddPendingIsochronousTransfer(Transfer *transfer, ehci_itd **isoRequest,
	uint32 lastIndex, bool directionIn, addr_t bufferPhy, void* bufferLog,
	size_t bufferSize)
{
	if (!transfer || !isoRequest)
		return B_BAD_VALUE;

	isochronous_transfer_data *data
		= new(std::nothrow) isochronous_transfer_data;
	if (!data)
		return B_NO_MEMORY;

	data->transfer = transfer;
	data->descriptors = isoRequest;
	data->last_to_process = lastIndex;
	data->incoming = directionIn;
	data->is_active = true;
	data->link = NULL;
	data->buffer_phy = bufferPhy;
	data->buffer_log = bufferLog;
	data->buffer_size = bufferSize;

	// Put in the isochronous transfer list
	if (!LockIsochronous()) {
		delete data;
		return B_ERROR;
	}

	if (fLastIsochronousTransfer)
		fLastIsochronousTransfer->link = data;
	else if (!fFirstIsochronousTransfer)
		fFirstIsochronousTransfer = data;

	fLastIsochronousTransfer = data;
	UnlockIsochronous();
	return B_OK;
}


status_t
EHCI::CancelQueuedTransfers(Pipe *pipe, bool force)
{
	if ((pipe->Type() & USB_OBJECT_ISO_PIPE) != 0)
		return CancelQueuedIsochronousTransfers(pipe, force);

	if (!Lock())
		return B_ERROR;

	struct transfer_entry {
		Transfer *			transfer;
		transfer_entry *	next;
	};

	transfer_entry *list = NULL;
	transfer_data *current = fFirstTransfer;
	while (current) {
		if (current->transfer && current->transfer->TransferPipe() == pipe) {
			// clear the active bit so the descriptors are canceled
			ehci_qtd *descriptor = current->queue_head->element_log;
			while (descriptor) {
				descriptor->token &= ~EHCI_QTD_STATUS_ACTIVE;
				descriptor = descriptor->next_log;
			}

			transfer_entry *entry
				= (transfer_entry *)malloc(sizeof(transfer_entry));
			if (entry != NULL) {
				entry->transfer = current->transfer;
				current->transfer = NULL;
				entry->next = list;
				list = entry;
			}

			current->canceled = true;
		}

		current = current->link;
	}

	Unlock();

	while (list != NULL) {
		transfer_entry *next = list->next;

		// if the transfer is canceled by force, the one causing the
		// cancel is possibly not the one who initiated the transfer
		// and the callback is likely not safe anymore
		if (!force)
			list->transfer->Finished(B_CANCELED, 0);

		delete list->transfer;
		free(list);
		list = next;
	}

	// wait for any transfers that might have made it before canceling
	while (fProcessingPipe == pipe)
		snooze(1000);

	// notify the finisher so it can clean up the canceled transfers
	release_sem_etc(fFinishTransfersSem, 1, B_DO_NOT_RESCHEDULE);
	return B_OK;
}


status_t
EHCI::CancelQueuedIsochronousTransfers(Pipe *pipe, bool force)
{
	// This used to clear is_active and nothing else. The cancelled transfers'
	// iTDs stayed linked in the periodic schedule and kept the controller
	// reading out of buffers the caller frees right after cancelling, the
	// transfer and descriptor memory leaked, and no B_CANCELED notification
	// was ever delivered. Detach everything under the isochronous lock, then
	// notify and free outside it -- the same rule FinishIsochronousTransfers
	// follows.
	if (!LockIsochronous())
		return B_ERROR;

	isochronous_transfer_data *canceledList = NULL;
	isochronous_transfer_data **canceledTail = &canceledList;

	isochronous_transfer_data *current = fFirstIsochronousTransfer;
	isochronous_transfer_data *previous = NULL;
	while (current != NULL) {
		isochronous_transfer_data *next = current->link;
		if (current->transfer != NULL
				&& current->transfer->TransferPipe() == pipe) {
			// Unlink every descriptor of this transfer still in the periodic
			// schedule. Retiring a descriptor clears its prev, so a non-NULL
			// prev means it is still chained to the frame it recorded at
			// submit time.
			for (uint32 i = 0; i <= current->last_to_process; i++) {
				ehci_itd *itd = current->descriptors[i];
				if (itd != NULL && itd->prev != NULL) {
					UnlinkITDescriptors(itd,
						&fItdEntries[itd->frame
							& (EHCI_VFRAMELIST_ENTRIES_COUNT - 1)]);
					itd->prev = NULL;
					itd->next = NULL;
				}
			}

			if (previous != NULL)
				previous->link = next;
			else
				fFirstIsochronousTransfer = next;
			if (fLastIsochronousTransfer == current)
				fLastIsochronousTransfer = previous;

			current->is_active = false;
			current->link = NULL;
			*canceledTail = current;
			canceledTail = &current->link;
		} else
			previous = current;

		current = next;
	}

	// The pipe's stream is over: its next submit must find a fresh slot near
	// the controller rather than chaining off a stale frame.
	ClearIsoAnchor(pipe);

	UnlockIsochronous();

	if (canceledList == NULL)
		return B_OK;

	// Give the controller time to move past any frame whose chain it may have
	// been traversing while we unlinked -- it looks at most one frame ahead.
	// Only then is it safe to free the descriptors and buffers below, or for
	// the caller to reuse its own data buffers.
	snooze(2000);

	isochronous_transfer_data *transfer = canceledList;
	while (transfer != NULL) {
		isochronous_transfer_data *next = transfer->link;

		// The driver sees B_CANCELED and must not touch the pipe from the
		// callback. force suppresses the callback entirely, for callers that
		// can no longer guarantee it is safe.
		if (!force)
			transfer->transfer->Finished(B_CANCELED, 0);

		for (uint32 i = 0; i <= transfer->last_to_process; i++)
			FreeDescriptor(transfer->descriptors[i]);

		delete [] transfer->descriptors;
		delete transfer->transfer;
		fStack->FreeChunk(transfer->buffer_log,
			(phys_addr_t)transfer->buffer_phy, transfer->buffer_size);
		delete transfer;

		transfer = next;
	}

	return B_OK;
}


status_t
EHCI::CancelAllPendingTransfers()
{
	if (!Lock())
		return B_ERROR;

	transfer_data *transfer = fFirstTransfer;
	while (transfer) {
		transfer->transfer->Finished(B_CANCELED, 0);
		delete transfer->transfer;

		transfer_data *next = transfer->link;
		delete transfer;
		transfer = next;
	}

	fFirstTransfer = NULL;
	fLastTransfer = NULL;
	Unlock();
	return B_OK;
}


int32
EHCI::FinishThread(void *data)
{
	((EHCI *)data)->FinishTransfers();
	return B_OK;
}


void
EHCI::FinishTransfers()
{
	while (!fStopThreads) {
		if (acquire_sem(fFinishTransfersSem) != B_OK)
			continue;

		// eat up sems that have been released by multiple interrupts
		int32 semCount = 0;
		get_sem_count(fFinishTransfersSem, &semCount);
		if (semCount > 0) {
			acquire_sem_etc(fFinishTransfersSem, semCount, B_RELATIVE_TIMEOUT,
				0);
		}

		if (!Lock())
			continue;

		TRACE("finishing transfers\n");
		transfer_data *lastTransfer = NULL;
		transfer_data *transfer = fFirstTransfer;
		Unlock();

		while (transfer) {
			bool transferDone = false;
			ehci_qtd *descriptor = transfer->queue_head->element_log;
			status_t callbackStatus = B_OK;

			while (descriptor) {
				uint32 status = descriptor->token;
				if (status & EHCI_QTD_STATUS_ACTIVE) {
					// still in progress
					TRACE("qtd (0x%08" B_PRIx32 ") still active\n",
						descriptor->this_phy);
					break;
				}

				if (status & EHCI_QTD_STATUS_ERRMASK) {
					// a transfer error occured
					TRACE_ERROR("qtd (0x%" B_PRIx32 ") error: 0x%08" B_PRIx32
						"\n", descriptor->this_phy, status);

					uint8 errorCount = status >> EHCI_QTD_ERRCOUNT_SHIFT;
					errorCount &= EHCI_QTD_ERRCOUNT_MASK;
					if (errorCount == 0) {
						// the error counter counted down to zero, report why
						int32 reasons = 0;
						if (status & EHCI_QTD_STATUS_BUFFER) {
							callbackStatus = transfer->incoming
								? B_DEV_WRITE_ERROR : B_DEV_READ_ERROR;
							reasons++;
						}
						if (status & EHCI_QTD_STATUS_TERROR) {
							callbackStatus = B_DEV_CRC_ERROR;
							reasons++;
						}
						if ((transfer->queue_head->endpoint_chars
								& EHCI_QH_CHARS_EPS_HIGH) == 0) {
							// For full-/lowspeed endpoints the unused ping
							// state bit is used as another error bit, it is
							// unspecific however.
							if ((status & EHCI_QTD_STATUS_LS_ERR) != 0) {
								callbackStatus = B_DEV_STALLED;
								reasons++;
							}
						}

						if (reasons > 1)
							callbackStatus = B_DEV_MULTIPLE_ERRORS;
						else if (reasons == 0) {
							TRACE_ERROR("error counter counted down to zero "
								"but none of the error bits are set\n");
							callbackStatus = B_DEV_STALLED;
						}
					} else if (status & EHCI_QTD_STATUS_BABBLE) {
						// there is a babble condition
						callbackStatus = transfer->incoming
							? B_DEV_DATA_OVERRUN : B_DEV_DATA_UNDERRUN;
					} else {
						// if the error counter didn't count down to zero
						// and there was no babble, then this halt was caused
						// by a stall handshake
						callbackStatus = B_DEV_STALLED;
					}

					transferDone = true;
					break;
				}

				if (descriptor->next_phy & EHCI_ITEM_TERMINATE) {
					// we arrived at the last (stray) descriptor, we're done
					TRACE("qtd (0x%08" B_PRIx32 ") done\n",
						descriptor->this_phy);
					callbackStatus = B_OK;
					transferDone = true;
					break;
				}

				if (((status >> EHCI_QTD_PID_SHIFT) & EHCI_QTD_PID_MASK)
						== EHCI_QTD_PID_IN
					&& ((status >> EHCI_QTD_BYTES_SHIFT) & EHCI_QTD_BYTES_MASK)
						!= 0) {
					// a short packet condition existed on this descriptor,
					// follow the alternate next pointer if set
					if (descriptor->alt_next_log != NULL) {
						descriptor = descriptor->alt_next_log;
						continue;
					}

					// no alternate next, transfer is done
					callbackStatus = B_OK;
					transferDone = true;
					break;
				}

				descriptor = descriptor->next_log;
			}

			if (!transferDone) {
				lastTransfer = transfer;
				transfer = transfer->link;
				continue;
			}

			// remove the transfer from the list first so we are sure
			// it doesn't get canceled while we still process it
			transfer_data *next = transfer->link;
			if (Lock()) {
				if (lastTransfer)
					lastTransfer->link = transfer->link;

				if (transfer == fFirstTransfer)
					fFirstTransfer = transfer->link;
				if (transfer == fLastTransfer)
					fLastTransfer = lastTransfer;

				// store the currently processing pipe here so we can wait
				// in cancel if we are processing something on the target pipe
				if (!transfer->canceled)
					fProcessingPipe = transfer->transfer->TransferPipe();

				transfer->link = NULL;
				Unlock();
			}

			// if canceled the callback has already been called
			if (!transfer->canceled) {
				size_t actualLength = 0;

				if (callbackStatus == B_OK) {
					bool nextDataToggle = false;
					if (transfer->data_descriptor && transfer->incoming
							&& transfer->data_descriptor->buffer_log != NULL) {
						// data to read out
						generic_io_vec *vector = transfer->transfer->Vector();
						size_t vectorCount = transfer->transfer->VectorCount();
						callbackStatus = transfer->transfer->PrepareKernelAccess();
						if (callbackStatus == B_OK) {
							actualLength = ReadDescriptorChain(
								transfer->data_descriptor,
								vector, vectorCount, transfer->transfer->IsPhysical(),
								&nextDataToggle);
						}
					} else if (transfer->data_descriptor != NULL) {
						// calculate transfered length
						actualLength = ReadActualLength(
							transfer->data_descriptor, &nextDataToggle);
					}

					transfer->transfer->TransferPipe()->SetDataToggle(
						nextDataToggle);
				} else if (transfer->data_descriptor != NULL) {
					// The packets that went through before the error moved the
					// toggle on the device too: the next transfer, with a queue
					// head of its own, starts from the pipe's. Left behind, the
					// device took its first packet for a repeated one and threw
					// it away. A stall is different: clearing it resets both.
					bool nextDataToggle = false;
					size_t length = ReadActualLength(transfer->data_descriptor,
						&nextDataToggle);
					// what was sent; what came in was not copied out
					if (!transfer->incoming)
						actualLength = length;
					if (callbackStatus != B_DEV_STALLED) {
						transfer->transfer->TransferPipe()->SetDataToggle(
							nextDataToggle);
					}
				}

				if (callbackStatus == B_OK && transfer->transfer->IsFragmented()) {
					// this transfer may still have data left
					transfer->transfer->AdvanceByFragment(actualLength);
					if (transfer->transfer->FragmentLength() > 0) {
						FreeDescriptorChain(transfer->data_descriptor);
						// Should filling in the next fragment fail, the queue
						// head must not point to the chain just freed: it is
						// freed with the queue head.
						transfer->queue_head->element_log
							= transfer->queue_head->stray_log;
						transfer->data_descriptor = NULL;
						status_t result = FillQueueWithData(
							transfer->transfer,
							transfer->queue_head,
							&transfer->data_descriptor, NULL, true);

						if (result == B_OK && Lock()) {
							// reappend the transfer
							if (fLastTransfer)
								fLastTransfer->link = transfer;
							if (!fFirstTransfer)
								fFirstTransfer = transfer;

							fLastTransfer = transfer;
							Unlock();

							transfer = next;
							continue;
						}
					}

					// the transfer is done, but we already set the
					// actualLength with AdvanceByFragment()
					actualLength = 0;
				}

				transfer->transfer->Finished(callbackStatus, actualLength);
				fProcessingPipe = NULL;
			}

			// unlink hardware queue and delete the transfer
			UnlinkQueueHead(transfer->queue_head, &fFreeListHead);
			delete transfer->transfer;
			delete transfer;
			transfer = next;
			// The cleanup thread waits for the next doorbell anyway: let it
			// run when we are done rather than switching to it for every
			// transfer.
			release_sem_etc(fCleanupSem, 1, B_DO_NOT_RESCHEDULE);
		}
	}
}


int32
EHCI::CleanupThread(void *data)
{
	((EHCI *)data)->Cleanup();
	return B_OK;
}


void
EHCI::Cleanup()
{
	while (!fStopThreads) {
		if (acquire_sem(fCleanupSem) != B_OK)
			continue;

		// Every doorbell costs an interrupt and a round through this thread,
		// and a stream of small transfers used to ring it once each. Wait a
		// little so that the queue heads unlinked meanwhile go with this one;
		// they are only memory waiting to be freed.
		snooze(kCleanupDelay);
		int32 pending = 0;
		if (get_sem_count(fCleanupSem, &pending) == B_OK && pending > 0)
			acquire_sem_etc(fCleanupSem, pending, B_RELATIVE_TIMEOUT, 0);

		// Take the whole list. The last head of the previous round used to
		// mark where the freed part began, but that queue head is freed
		// memory: once a new queue head is allocated at the same address and
		// unlinked in turn, the walk stopped there and lost everything
		// unlinked before it.
		ehci_qh *freeList = NULL;
		if (Lock()) {
			freeList = fFreeListHead;
			fFreeListHead = NULL;
			Unlock();
		}
		if (freeList == NULL)
			continue;

		// set the doorbell and wait for the host controller to notify us
		WriteOpReg(EHCI_USBCMD, ReadOpReg(EHCI_USBCMD) | EHCI_USBCMD_INTONAAD);
		if (acquire_sem(fAsyncAdvanceSem) != B_OK) {
			// the controller may still use them: put them back
			ehci_qh *last = freeList;
			while (last->next_log != NULL)
				last = last->next_log;
			if (Lock()) {
				last->next_log = fFreeListHead;
				fFreeListHead = freeList;
				Unlock();
			}
			continue;
		}

		while (freeList != NULL) {
			ehci_qh *next = freeList->next_log;
			FreeQueueHead(freeList);
			freeList = next;
		}
	}
}


int32
EHCI::FinishIsochronousThread(void *data)
{
	((EHCI *)data)->FinishIsochronousTransfers();
	return B_OK;
}


void
EHCI::FinishIsochronousTransfers()
{
	/* This thread stays one position behind the controller and processes every
	* isochronous descriptor. Once it finds the last isochronous descriptor
	* of a transfer, it processes the entire transfer.
	*/
	while (!fStopThreads) {
		// Go to sleep if there are no isochronous transfers to process
		if (acquire_sem(fFinishIsochronousTransfersSem) != B_OK)
			return;

		bool transferDone = false;

		uint32 frame = (ReadOpReg(EHCI_FRINDEX) / 8 )
			& (EHCI_FRAMELIST_ENTRIES_COUNT - 1);
		uint32 currentFrame = (frame + EHCI_VFRAMELIST_ENTRIES_COUNT - 5)
			& (EHCI_VFRAMELIST_ENTRIES_COUNT - 1);
		uint32 loop = 0;

		// Process the frame list until one transfer is processed
		while (!transferDone && loop++ < EHCI_VFRAMELIST_ENTRIES_COUNT) {
			// wait 1ms in order to be sure to be one position behind
			// the controller
			while (currentFrame == (((ReadOpReg(EHCI_FRINDEX) / 8)
				& (EHCI_VFRAMELIST_ENTRIES_COUNT - 1)))) {
				snooze(1000);
			}

			ehci_itd *itd = fItdEntries[currentFrame];

			TRACE("FinishIsochronousTransfers itd %p phy 0x%" B_PRIx32
				" prev (%p/0x%" B_PRIx32 ") at frame %" B_PRId32 "\n", itd,
				itd->this_phy, itd->prev, itd->prev != NULL
					? itd->prev->this_phy : 0, currentFrame);

			if (!LockIsochronous())
				continue;

			// Transfers that complete in this pass are collected here and
			// finished after the lock is released; see the loop below.
			static const uint32 kMaxFinished = 64;
			isochronous_transfer_data *finished[kMaxFinished];
			status_t finishedStatus[kMaxFinished];
			size_t finishedLength[kMaxFinished];
			uint32 finishedCount = 0;

			// Process the frame till it has isochronous descriptors in it.
			while (!(itd->next_phy & EHCI_ITEM_TERMINATE) && itd->prev != NULL) {
				TRACE("FinishIsochronousTransfers checking itd %p last_token"
					" %" B_PRId32 "\n", itd, itd->last_token);
				TRACE("FinishIsochronousTransfers tokens 0x%" B_PRIx32 " 0x%"
					B_PRIx32 " 0x%" B_PRIx32 " 0x%" B_PRIx32 " 0x%" B_PRIx32
					" 0x%" B_PRIx32 " 0x%" B_PRIx32 " 0x%" B_PRIx32 "\n",
					itd->token[0], itd->token[1], itd->token[2], itd->token[3],
					itd->token[4], itd->token[5], itd->token[6], itd->token[7]);
				if ((EHCI_ITD_STATUS_GET(itd->token[itd->last_token])
					& EHCI_ITD_STATUS_ACTIVE) == EHCI_ITD_STATUS_ACTIVE) {
					TRACE("FinishIsochronousTransfers unprocessed active itd\n");
				}
				UnlinkITDescriptors(itd, &fItdEntries[currentFrame]);

				// Process the transfer if we found the last descriptor
				isochronous_transfer_data *transfer
					= FindIsochronousTransfer(itd);
					// Process the descriptors only if it is still active and
					// belongs to an inbound transfer. If the transfer is not
					// active, it means the request has been removed, so simply
					// remove the descriptors.
				if (transfer && transfer->is_active) {
					TRACE("FinishIsochronousTransfers active transfer\n");
					size_t actualLength = 0;
					status_t status = B_OK;
					if (EHCI_ITD_DIR_GET(itd->buffer_phy[1]) != 0) {
						status = transfer->transfer->PrepareKernelAccess();
						if (status == B_OK)
							actualLength = ReadIsochronousDescriptorChain(transfer);
					} else {
						// Report what the controller did with an OUT transfer
						// too; nothing used to touch the packet descriptors in
						// this direction.
						actualLength
							= WriteIsochronousDescriptorChain(transfer);
					}

					// Remove the transfer
					if (transfer == fFirstIsochronousTransfer) {
						fFirstIsochronousTransfer = transfer->link;
						if (transfer == fLastIsochronousTransfer)
							fLastIsochronousTransfer = NULL;
					} else {
						isochronous_transfer_data *temp
							= fFirstIsochronousTransfer;
						while (temp != NULL && transfer != temp->link)
							temp = temp->link;

						if (transfer == fLastIsochronousTransfer)
							fLastIsochronousTransfer = temp;
						if (temp != NULL && temp->link != NULL)
							temp->link = temp->link->link;
					}
					transfer->link = NULL;

					// Do not call back from here: the callback runs
					// after UnlockIsochronous() below.
					if (finishedCount < kMaxFinished) {
						finished[finishedCount] = transfer;
						finishedStatus[finishedCount] = status;
						finishedLength[finishedCount] = actualLength;
						finishedCount++;
					} else {
						// Never expected: it would take kMaxFinished streams
						// completing in one frame. Leave it linked; the next
						// pass over this frame picks it up.
						TRACE_ERROR("FinishIsochronousTransfers: more than %"
							B_PRIu32 " transfers in one frame\n", kMaxFinished);
					}

					itd = itd->prev;
					transferDone = true;
				} else {
					TRACE("FinishIsochronousTransfers not end of transfer\n");
					itd = itd->prev;
				}
			}

			// The finisher is time-based: each wakeup it starts a few frames
			// behind the controller and stops after finalising one transfer,
			// so over a long stream it can land mid-transfer and leave
			// earlier descriptors of a finished transfer still chained in
			// frames this pass never walked. Freeing one of those below would
			// return its memory to the pool while fItdEntries[frame], or a
			// neighbour's next pointer, still refers to it; the next
			// CreateItdDescriptor() recycles it and the next
			// UnlinkITDescriptors() walks a garbage prev. Detach them here,
			// while the lock is still held. A non-NULL prev means the
			// descriptor is still chained, because retiring one clears it.
			for (uint32 f = 0; f < finishedCount; f++) {
				isochronous_transfer_data *ft = finished[f];
				for (uint32 i = 0; i <= ft->last_to_process; i++) {
					ehci_itd *desc = ft->descriptors[i];
					if (desc != NULL && desc->prev != NULL) {
						UnlinkITDescriptors(desc,
							&fItdEntries[desc->frame
								& (EHCI_VFRAMELIST_ENTRIES_COUNT - 1)]);
						desc->prev = NULL;
						desc->next = NULL;
					}
				}
			}

			UnlockIsochronous();

			// The callbacks run with the isochronous lock released. A driver
			// may queue its next transfer from the completion callback --
			// audio drivers do exactly that -- and SubmitIsochronous() takes
			// this same non-recursive lock, so calling out while holding it
			// double-locks and panics the finish thread.
			for (uint32 f = 0; f < finishedCount; f++) {
				isochronous_transfer_data *transfer = finished[f];

				transfer->transfer->Finished(finishedStatus[f],
					finishedLength[f]);

				for (uint32 i = 0; i <= transfer->last_to_process; i++)
					FreeDescriptor(transfer->descriptors[i]);

				TRACE("FinishIsochronousTransfers descriptors freed\n");

				delete [] transfer->descriptors;
				delete transfer->transfer;
				fStack->FreeChunk(transfer->buffer_log,
					(phys_addr_t)transfer->buffer_phy,
					transfer->buffer_size);
				delete transfer;
			}

			TRACE("FinishIsochronousTransfers next frame\n");

			// Make sure to reset the frame bandwidth
			fFrameBandwidth[currentFrame] = MAX_AVAILABLE_BANDWIDTH;
			currentFrame = (currentFrame + 1) % EHCI_VFRAMELIST_ENTRIES_COUNT;
		}
	}
}


ehci_qh *
EHCI::CreateQueueHead()
{
	ehci_qh *result;
	phys_addr_t physicalAddress;
	if (fStack->AllocateChunk((void **)&result, &physicalAddress,
			sizeof(ehci_qh)) != B_OK) {
		TRACE_ERROR("failed to allocate queue head\n");
		return NULL;
	}

	result->this_phy = (addr_t)physicalAddress | EHCI_ITEM_TYPE_QH;
	result->next_phy = EHCI_ITEM_TERMINATE;
	result->next_log = NULL;
	result->prev_log = NULL;

	ehci_qtd *descriptor = CreateDescriptor(0, 0);
	if (!descriptor) {
		TRACE_ERROR("failed to allocate initial qtd for queue head\n");
		fStack->FreeChunk(result, physicalAddress, sizeof(ehci_qh));
		return NULL;
	}

	descriptor->token &= ~EHCI_QTD_STATUS_ACTIVE;
	result->stray_log = descriptor;
	result->element_log = descriptor;
	result->current_qtd_phy = 0;
	result->overlay.next_phy = descriptor->this_phy;
	result->overlay.alt_next_phy = EHCI_ITEM_TERMINATE;
	result->overlay.token = 0;
	for (int32 i = 0; i < 5; i++) {
		result->overlay.buffer_phy[i] = 0;
		result->overlay.ext_buffer_phy[i] = 0;
	}

	return result;
}


status_t
EHCI::InitQueueHead(ehci_qh *queueHead, Pipe *pipe)
{
	switch (pipe->Speed()) {
		case USB_SPEED_LOWSPEED:
			queueHead->endpoint_chars = EHCI_QH_CHARS_EPS_LOW;
			break;
		case USB_SPEED_FULLSPEED:
			queueHead->endpoint_chars = EHCI_QH_CHARS_EPS_FULL;
			break;
		case USB_SPEED_HIGHSPEED:
			queueHead->endpoint_chars = EHCI_QH_CHARS_EPS_HIGH;
			break;
		default:
			TRACE_ERROR("unknown pipe speed\n");
			return B_ERROR;
	}

	// The NAK count reload must be 0 for full and low speed endpoints, which
	// are reached through split transactions (EHCI 1.0, 3.6). Some
	// controllers, like the ChipIdea core of the Tegra 2, halt the transfers
	// right away otherwise.
	uint32 nakReload = pipe->Speed() == USB_SPEED_HIGHSPEED ? 3 : 0;
	queueHead->endpoint_chars |= (nakReload << EHCI_QH_CHARS_RL_SHIFT)
		| (pipe->MaxPacketSize() << EHCI_QH_CHARS_MPL_SHIFT)
		| (pipe->EndpointAddress() << EHCI_QH_CHARS_EPT_SHIFT)
		| (pipe->DeviceAddress() << EHCI_QH_CHARS_DEV_SHIFT)
		| EHCI_QH_CHARS_TOGGLE;

	queueHead->endpoint_caps = (1 << EHCI_QH_CAPS_MULT_SHIFT);
	if (pipe->Speed() != USB_SPEED_HIGHSPEED) {
		if ((pipe->Type() & USB_OBJECT_CONTROL_PIPE) != 0)
			queueHead->endpoint_chars |= EHCI_QH_CHARS_CONTROL;

		// With an integrated transaction translator, a full or low speed
		// device on a root port is reached through the controller's own TT,
		// which answers to hub address 0: leave the hub address 0 but keep
		// the port, as Linux does for TDI controllers.
		queueHead->endpoint_caps |= pipe->HubPort() << EHCI_QH_CAPS_PORT_SHIFT;
		if ((fFlags & kIntegratedTT) == 0
			|| pipe->HubAddress() != fRootHubAddress) {
			queueHead->endpoint_caps
				|= pipe->HubAddress() << EHCI_QH_CAPS_HUB_SHIFT;
		}
	}

	return B_OK;
}


void
EHCI::FreeQueueHead(ehci_qh *queueHead)
{
	if (!queueHead)
		return;

	// Until a transfer is filled in, and when filling it in failed, the
	// element is the stray descriptor itself: freeing it as a chain too would
	// free it twice.
	if (queueHead->element_log != queueHead->stray_log)
		FreeDescriptorChain(queueHead->element_log);
	FreeDescriptor(queueHead->stray_log);
	fStack->FreeChunk(queueHead, (phys_addr_t)queueHead->this_phy,
		sizeof(ehci_qh));
}


status_t
EHCI::LinkQueueHead(ehci_qh *queueHead)
{
	if (!Lock())
		return B_ERROR;

	ehci_qh *prevHead = fAsyncQueueHead->prev_log;
	queueHead->next_phy = fAsyncQueueHead->this_phy;
	queueHead->next_log = fAsyncQueueHead;
	queueHead->prev_log = prevHead;
	fAsyncQueueHead->prev_log = queueHead;
	prevHead->next_log = queueHead;
	prevHead->next_phy = queueHead->this_phy;

	Unlock();
	return B_OK;
}


status_t
EHCI::LinkInterruptQueueHead(ehci_qh *queueHead, Pipe *pipe)
{
	uint8 interval = pipe->Interval();
	if (pipe->Speed() == USB_SPEED_HIGHSPEED) {
		// Allow interrupts to be scheduled on each possible micro frame.
		queueHead->endpoint_caps |= (0xff << EHCI_QH_CAPS_ISM_SHIFT);
	} else {
		// As we do not yet support FSTNs to correctly reference low/full
		// speed interrupt transfers, we simply put them into the 1 or 8 interval
		// queue. This way we ensure that we reach them on every micro frame
		// and can do the corresponding start/complete split transactions.
		// ToDo: use FSTNs to correctly link non high speed interrupt transfers
		if (pipe->Speed() == USB_SPEED_LOWSPEED) {
			// Low speed devices can't be polled faster than 8ms, so just use
			// that.
			interval = 4;
		} else
			interval = 1;

		// For now we also force start splits to be in micro frame 0 and
		// complete splits to be in micro frame 2, 3 and 4.
		queueHead->endpoint_caps |= (0x01 << EHCI_QH_CAPS_ISM_SHIFT);
		queueHead->endpoint_caps |= (0x1c << EHCI_QH_CAPS_SCM_SHIFT);
	}

	// this should not happen
	if (interval < 1)
		interval = 1;

	// this may happen as intervals can go up to 16; we limit the value to
	// EHCI_INTERRUPT_ENTRIES_COUNT as you cannot support intervals above
	// that with a frame list of just EHCI_VFRAMELIST_ENTRIES_COUNT entries...
	if (interval > EHCI_INTERRUPT_ENTRIES_COUNT)
		interval = EHCI_INTERRUPT_ENTRIES_COUNT;

	if (!Lock())
		return B_ERROR;

	ehci_qh *interruptQueue = &fInterruptEntries[interval - 1].queue_head;
	queueHead->next_phy = interruptQueue->next_phy;
	queueHead->next_log = interruptQueue->next_log;
	queueHead->prev_log = interruptQueue;
	if (interruptQueue->next_log)
		interruptQueue->next_log->prev_log = queueHead;
	interruptQueue->next_log = queueHead;
	interruptQueue->next_phy = queueHead->this_phy;

	Unlock();
	return B_OK;
}


status_t
EHCI::UnlinkQueueHead(ehci_qh *queueHead, ehci_qh **freeListHead)
{
	if (!Lock())
		return B_ERROR;

	ehci_qh *prevHead = queueHead->prev_log;
	ehci_qh *nextHead = queueHead->next_log;
	if (prevHead) {
		prevHead->next_phy = queueHead->next_phy;
		prevHead->next_log = queueHead->next_log;
	}

	if (nextHead)
		nextHead->prev_log = queueHead->prev_log;

	queueHead->next_phy = fAsyncQueueHead->this_phy;
	queueHead->prev_log = NULL;

	queueHead->next_log = *freeListHead;
	*freeListHead = queueHead;

	Unlock();
	return B_OK;
}


status_t
EHCI::FillQueueWithRequest(Transfer *transfer, ehci_qh *queueHead,
	ehci_qtd **_dataDescriptor, bool *_directionIn, bool prepareKernelAccess)
{
	Pipe *pipe = transfer->TransferPipe();
	usb_request_data *requestData = transfer->RequestData();
	bool directionIn = (requestData->RequestType & USB_REQTYPE_DEVICE_IN) > 0;

	ehci_qtd *setupDescriptor = CreateDescriptor(sizeof(usb_request_data),
		EHCI_QTD_PID_SETUP);
	ehci_qtd *statusDescriptor = CreateDescriptor(0,
		directionIn ? EHCI_QTD_PID_OUT : EHCI_QTD_PID_IN);

	if (!setupDescriptor || !statusDescriptor) {
		TRACE_ERROR("failed to allocate descriptors\n");
		FreeDescriptor(setupDescriptor);
		FreeDescriptor(statusDescriptor);
		return B_NO_MEMORY;
	}

	generic_io_vec vector;
	vector.base = (generic_addr_t)requestData;
	vector.length = sizeof(usb_request_data);
	WriteDescriptorChain(setupDescriptor, &vector, 1, false);

	ehci_qtd *strayDescriptor = queueHead->stray_log;
	statusDescriptor->token |= EHCI_QTD_IOC | EHCI_QTD_DATA_TOGGLE;

	ehci_qtd *dataDescriptor = NULL;
	if (transfer->VectorCount() > 0) {
		ehci_qtd *lastDescriptor = NULL;
		status_t result = CreateDescriptorChain(pipe, &dataDescriptor,
			&lastDescriptor, statusDescriptor,
			directionIn ? EHCI_QTD_PID_IN : EHCI_QTD_PID_OUT,
			transfer->FragmentLength());

		if (result != B_OK) {
			FreeDescriptor(setupDescriptor);
			FreeDescriptor(statusDescriptor);
			return result;
		}

		if (!directionIn) {
			if (prepareKernelAccess) {
				result = transfer->PrepareKernelAccess();
				if (result != B_OK) {
					FreeDescriptorChain(dataDescriptor);
					FreeDescriptor(setupDescriptor);
					FreeDescriptor(statusDescriptor);
					return result;
				}
			}
			WriteDescriptorChain(dataDescriptor, transfer->Vector(),
				transfer->VectorCount(), transfer->IsPhysical());
		}

		LinkDescriptors(setupDescriptor, dataDescriptor, strayDescriptor);
		LinkDescriptors(lastDescriptor, statusDescriptor, statusDescriptor);
	} else {
		// no data: link setup and status descriptors directly
		LinkDescriptors(setupDescriptor, statusDescriptor, strayDescriptor);
	}

	queueHead->element_log = setupDescriptor;
	queueHead->overlay.next_phy = setupDescriptor->this_phy;
	queueHead->overlay.alt_next_phy = EHCI_ITEM_TERMINATE;

	*_dataDescriptor = dataDescriptor;
	*_directionIn = directionIn;
	return B_OK;
}


status_t
EHCI::FillQueueWithData(Transfer *transfer, ehci_qh *queueHead,
	ehci_qtd **_dataDescriptor, bool *_directionIn, bool prepareKernelAccess)
{
#if 0 /* works most of the time, but apparently broken on at least some hardware */
	if (transfer->IsPhysical()) {
		// Try to use the physical buffer directly, first.
		status_t result = _FillQueueWithPhysicalData(transfer, queueHead,
			_dataDescriptor, _directionIn);
		if (result != B_NOT_SUPPORTED)
			return result;
	}
#endif

	Pipe *pipe = transfer->TransferPipe();
	bool directionIn = (pipe->Direction() == Pipe::In);

	ehci_qtd *firstDescriptor = NULL;
	ehci_qtd *lastDescriptor = NULL;
	ehci_qtd *strayDescriptor = queueHead->stray_log;
	status_t result = CreateDescriptorChain(pipe, &firstDescriptor,
		&lastDescriptor, strayDescriptor,
		directionIn ? EHCI_QTD_PID_IN : EHCI_QTD_PID_OUT,
		transfer->FragmentLength());

	if (result != B_OK)
		return result;
	if (firstDescriptor == NULL) {
		// no data, so no descriptor: there is nothing to queue
		return B_BAD_VALUE;
	}

	if (!directionIn) {
		if (prepareKernelAccess) {
			result = transfer->PrepareKernelAccess();
			if (result != B_OK) {
				FreeDescriptorChain(firstDescriptor);
				return result;
			}
		}
		WriteDescriptorChain(firstDescriptor, transfer->Vector(),
			transfer->VectorCount(), transfer->IsPhysical());
	}

	queueHead->element_log = firstDescriptor;
	queueHead->overlay.next_phy = firstDescriptor->this_phy;
	queueHead->overlay.alt_next_phy = EHCI_ITEM_TERMINATE;
	lastDescriptor->token |= EHCI_QTD_IOC;

	*_dataDescriptor = firstDescriptor;
	if (_directionIn)
		*_directionIn = directionIn;
	return B_OK;
}


status_t
EHCI::_FillQueueWithPhysicalData(Transfer *transfer, ehci_qh *queueHead,
	ehci_qtd **_dataDescriptor, bool *_directionIn)
{
	generic_io_vec* transferVec = transfer->Vector();
	size_t vecI;
	int32 pagesCount = 0;
	bool canUseBuffer = true;

	for (vecI = 0; vecI < transfer->VectorCount(); vecI++) {
		canUseBuffer = canUseBuffer
			&& (transferVec[vecI].base + transferVec[vecI].length) < UINT32_MAX;
		pagesCount += (transferVec[vecI].length + B_PAGE_SIZE - 1) / B_PAGE_SIZE;
	}

	if (transfer->VectorCount() > 1) {
		canUseBuffer = canUseBuffer
			&& ((transferVec[0].base + transferVec[0].length) % B_PAGE_SIZE) == 0;
	}
	for (vecI = 1; vecI < (transfer->VectorCount() - 1); vecI++) {
		canUseBuffer = canUseBuffer
			&& (transferVec[vecI].base % B_PAGE_SIZE) == 0
			&& (transferVec[vecI].length % B_PAGE_SIZE) == 0;
	}
	if (vecI != 1) {
		canUseBuffer = canUseBuffer
			&& ((transferVec[vecI - 1].base) % B_PAGE_SIZE) == 0;
	}

	if (!canUseBuffer)
		return B_NOT_SUPPORTED;

	Pipe *pipe = transfer->TransferPipe();
	bool directionIn = (pipe->Direction() == Pipe::In);

	ehci_qtd *firstDescriptor = NULL;
	ehci_qtd *lastDescriptor = NULL;
	ehci_qtd *strayDescriptor = queueHead->stray_log;
	status_t result = CreateDescriptorChain(pipe, &firstDescriptor,
		&lastDescriptor, strayDescriptor,
		directionIn ? EHCI_QTD_PID_IN : EHCI_QTD_PID_OUT,
		0, (pagesCount + 5 - 1) / 5);

	if (result != B_OK)
		return result;

	ehci_qtd *current = firstDescriptor;
	uint32 transferVecOffset = 0;
	size_t remaining = transfer->FragmentLength();
	while (remaining != 0) {
		uint32 qtdLength = 0;
		for (int i = 0; i < 5; i++) {
			current->buffer_phy[i] = (uint32)transferVec->base + transferVecOffset;

			// Special cases for the first and last buffers.
			uint32 bufferLength = B_PAGE_SIZE;
			if ((current->buffer_phy[i] % B_PAGE_SIZE) != 0)
				bufferLength -= (current->buffer_phy[i] % B_PAGE_SIZE);
			if (bufferLength > remaining)
				bufferLength = remaining;

			qtdLength += bufferLength;
			transferVecOffset += bufferLength;
			remaining -= bufferLength;
			if (transferVec->length == transferVecOffset) {
				transferVec++;
				transferVecOffset = 0;
			}
			if (remaining == 0)
				break;
		}
		current->buffer_size = qtdLength;
		current->token |= qtdLength << EHCI_QTD_BYTES_SHIFT;

		current = current->next_log;
	}

	queueHead->element_log = firstDescriptor;
	queueHead->overlay.next_phy = firstDescriptor->this_phy;
	queueHead->overlay.alt_next_phy = EHCI_ITEM_TERMINATE;
	lastDescriptor->token |= EHCI_QTD_IOC;

	*_dataDescriptor = firstDescriptor;
	if (_directionIn)
		*_directionIn = directionIn;
	return B_OK;
}


ehci_qtd *
EHCI::CreateDescriptor(size_t bufferSize, uint8 pid)
{
	ehci_qtd *result;
	phys_addr_t physicalAddress;
	if (fStack->AllocateChunk((void **)&result, &physicalAddress,
			sizeof(ehci_qtd)) != B_OK) {
		TRACE_ERROR("failed to allocate a qtd\n");
		return NULL;
	}

	result->this_phy = (addr_t)physicalAddress;
	result->next_phy = EHCI_ITEM_TERMINATE;
	result->next_log = NULL;
	result->alt_next_phy = EHCI_ITEM_TERMINATE;
	result->alt_next_log = NULL;
	result->buffer_size = bufferSize;
	result->token = bufferSize << EHCI_QTD_BYTES_SHIFT;
	result->token |= 3 << EHCI_QTD_ERRCOUNT_SHIFT;
	result->token |= pid << EHCI_QTD_PID_SHIFT;
	result->token |= EHCI_QTD_STATUS_ACTIVE;
	if (bufferSize == 0) {
		result->buffer_log = NULL;
		for (int32 i = 0; i < 5; i++) {
			result->buffer_phy[i] = 0;
			result->ext_buffer_phy[i] = 0;
		}

		return result;
	}

	if (fStack->AllocateChunk(&result->buffer_log, &physicalAddress,
			bufferSize) != B_OK) {
		TRACE_ERROR("unable to allocate qtd buffer\n");
		fStack->FreeChunk(result, (phys_addr_t)result->this_phy,
			sizeof(ehci_qtd));
		return NULL;
	}

	addr_t physicalBase = (addr_t)physicalAddress;
	result->buffer_phy[0] = physicalBase;
	result->ext_buffer_phy[0] = 0;
	for (int32 i = 1; i < 5; i++) {
		physicalBase += B_PAGE_SIZE;
		result->buffer_phy[i] = physicalBase & EHCI_QTD_PAGE_MASK;
		result->ext_buffer_phy[i] = 0;
	}

	return result;
}


status_t
EHCI::CreateDescriptorChain(Pipe *pipe, ehci_qtd **_firstDescriptor,
	ehci_qtd **_lastDescriptor, ehci_qtd *strayDescriptor, uint8 pid,
	size_t buffersLength, int32 descriptorCount)
{
	size_t packetSize = B_PAGE_SIZE * 4;
	if (descriptorCount < 0)
		descriptorCount = (buffersLength + packetSize - 1) / packetSize;

	bool dataToggle = pipe->DataToggle();
	ehci_qtd *firstDescriptor = NULL;
	ehci_qtd *lastDescriptor = *_firstDescriptor;
	for (int32 i = 0; i < descriptorCount; i++) {
		ehci_qtd *descriptor = CreateDescriptor(min_c(packetSize, buffersLength),
			pid);

		if (!descriptor) {
			FreeDescriptorChain(firstDescriptor);
			return B_NO_MEMORY;
		}

		if (dataToggle)
			descriptor->token |= EHCI_QTD_DATA_TOGGLE;

		if (lastDescriptor)
			LinkDescriptors(lastDescriptor, descriptor, strayDescriptor);

		if (buffersLength != 0)
			buffersLength -= packetSize;
		lastDescriptor = descriptor;
		if (!firstDescriptor)
			firstDescriptor = descriptor;
	}

	*_firstDescriptor = firstDescriptor;
	*_lastDescriptor = lastDescriptor;
	return B_OK;
}


void
EHCI::FreeDescriptor(ehci_qtd *descriptor)
{
	if (!descriptor)
		return;

	if (descriptor->buffer_log) {
		fStack->FreeChunk(descriptor->buffer_log,
			(phys_addr_t)descriptor->buffer_phy[0], descriptor->buffer_size);
	}

	fStack->FreeChunk(descriptor, (phys_addr_t)descriptor->this_phy,
		sizeof(ehci_qtd));
}


void
EHCI::FreeDescriptorChain(ehci_qtd *topDescriptor)
{
	ehci_qtd *current = topDescriptor;
	ehci_qtd *next = NULL;

	while (current) {
		next = current->next_log;
		FreeDescriptor(current);
		current = next;
	}
}


ehci_itd *
EHCI::CreateItdDescriptor()
{
	ehci_itd *result;
	phys_addr_t physicalAddress;
	if (fStack->AllocateChunk((void **)&result, &physicalAddress,
			sizeof(ehci_itd)) != B_OK) {
		TRACE_ERROR("failed to allocate a itd\n");
		return NULL;
	}

	memset(result, 0, sizeof(ehci_itd));
	result->this_phy = (addr_t)physicalAddress;
	result->next_phy = EHCI_ITEM_TERMINATE;

	return result;
}


ehci_sitd *
EHCI::CreateSitdDescriptor()
{
	ehci_sitd *result;
	phys_addr_t physicalAddress;
	if (fStack->AllocateChunk((void **)&result, &physicalAddress,
			sizeof(ehci_sitd)) != B_OK) {
		TRACE_ERROR("failed to allocate a sitd\n");
		return NULL;
	}

	memset(result, 0, sizeof(ehci_sitd));
	result->this_phy = (addr_t)physicalAddress | EHCI_ITEM_TYPE_SITD;
	result->next_phy = EHCI_ITEM_TERMINATE;

	return result;
}


void
EHCI::FreeDescriptor(ehci_itd *descriptor)
{
	if (!descriptor)
		return;

	fStack->FreeChunk(descriptor, (phys_addr_t)descriptor->this_phy,
		sizeof(ehci_itd));
}


void
EHCI::FreeDescriptor(ehci_sitd *descriptor)
{
	if (!descriptor)
		return;

	fStack->FreeChunk(descriptor, (phys_addr_t)descriptor->this_phy,
		sizeof(ehci_sitd));
}


void
EHCI::LinkDescriptors(ehci_qtd *first, ehci_qtd *last, ehci_qtd *alt)
{
	first->next_phy = last->this_phy;
	first->next_log = last;

	if (alt) {
		first->alt_next_phy = alt->this_phy;
		first->alt_next_log = alt;
	} else {
		first->alt_next_phy = EHCI_ITEM_TERMINATE;
		first->alt_next_log = NULL;
	}
}


void
EHCI::LinkITDescriptors(ehci_itd *itd, ehci_itd **_last)
{
	ehci_itd *last = *_last;
	itd->next_phy = last->next_phy;
	itd->next = NULL;
	itd->prev = last;
	last->next = itd;
	last->next_phy = itd->this_phy;
	*_last = itd;
}


void
EHCI::LinkSITDescriptors(ehci_sitd *sitd, ehci_sitd **_last)
{
	ehci_sitd *last = *_last;
	sitd->next_phy = last->next_phy;
	sitd->next = NULL;
	sitd->prev = last;
	last->next = sitd;
	last->next_phy = sitd->this_phy;
	*_last = sitd;
}


void
EHCI::UnlinkITDescriptors(ehci_itd *itd, ehci_itd **last)
{
	itd->prev->next_phy = itd->next_phy;
	itd->prev->next = itd->next;
	if (itd->next != NULL)
		itd->next->prev = itd->prev;
	if (itd == *last)
		*last = itd->prev;
}


void
EHCI::UnlinkSITDescriptors(ehci_sitd *sitd, ehci_sitd **last)
{
	sitd->prev->next_phy = sitd->next_phy;
	sitd->prev->next = sitd->next;
	if (sitd->next != NULL)
		sitd->next->prev = sitd->prev;
	if (sitd == *last)
		*last = sitd->prev;
}


size_t
EHCI::WriteDescriptorChain(ehci_qtd *topDescriptor, generic_io_vec *vector,
	size_t vectorCount, bool physical)
{
	ehci_qtd *current = topDescriptor;
	size_t actualLength = 0;
	size_t vectorIndex = 0;
	size_t vectorOffset = 0;
	size_t bufferOffset = 0;

	while (current) {
		if (!current->buffer_log)
			break;

		while (true) {
			size_t length = min_c(current->buffer_size - bufferOffset,
				vector[vectorIndex].length - vectorOffset);

			status_t status = generic_memcpy(
				(generic_addr_t)current->buffer_log + bufferOffset, false,
				vector[vectorIndex].base + vectorOffset, physical, length);
			ASSERT_ALWAYS(status == B_OK);

			actualLength += length;
			vectorOffset += length;
			bufferOffset += length;

			if (vectorOffset >= vector[vectorIndex].length) {
				if (++vectorIndex >= vectorCount) {
					TRACE("wrote descriptor chain (%ld bytes, no more vectors)"
						"\n", actualLength);
					return actualLength;
				}

				vectorOffset = 0;
			}

			if (bufferOffset >= current->buffer_size) {
				bufferOffset = 0;
				break;
			}
		}

		if (current->next_phy & EHCI_ITEM_TERMINATE)
			break;

		current = current->next_log;
	}

	TRACE("wrote descriptor chain (%ld bytes)\n", actualLength);
	return actualLength;
}


size_t
EHCI::ReadDescriptorChain(ehci_qtd *topDescriptor, generic_io_vec *vector,
	size_t vectorCount, bool physical, bool *nextDataToggle)
{
	uint32 dataToggle = 0;
	ehci_qtd *current = topDescriptor;
	size_t actualLength = 0;
	size_t vectorIndex = 0;
	size_t vectorOffset = 0;
	size_t bufferOffset = 0;

	while (current && (current->token & EHCI_QTD_STATUS_ACTIVE) == 0) {
		if (!current->buffer_log)
			break;

		dataToggle = current->token & EHCI_QTD_DATA_TOGGLE;
		size_t bufferSize = current->buffer_size;
		bufferSize -= (current->token >> EHCI_QTD_BYTES_SHIFT)
			& EHCI_QTD_BYTES_MASK;

		while (true) {
			size_t length = min_c(bufferSize - bufferOffset,
				vector[vectorIndex].length - vectorOffset);

			status_t status = generic_memcpy(
				vector[vectorIndex].base + vectorOffset, physical,
				(generic_addr_t)current->buffer_log + bufferOffset, false, length);
			ASSERT_ALWAYS(status == B_OK);

			actualLength += length;
			vectorOffset += length;
			bufferOffset += length;

			if (vectorOffset >= vector[vectorIndex].length) {
				if (++vectorIndex >= vectorCount) {
					TRACE("read descriptor chain (%ld bytes, no more vectors)"
						"\n", actualLength);
					*nextDataToggle = dataToggle > 0 ? true : false;
					return actualLength;
				}

				vectorOffset = 0;
			}

			if (bufferOffset >= bufferSize) {
				bufferOffset = 0;
				break;
			}
		}

		if (current->next_phy & EHCI_ITEM_TERMINATE)
			break;

		current = current->next_log;
	}

	TRACE("read descriptor chain (%ld bytes)\n", actualLength);
	*nextDataToggle = dataToggle > 0 ? true : false;
	return actualLength;
}


size_t
EHCI::ReadActualLength(ehci_qtd *topDescriptor, bool *nextDataToggle)
{
	size_t actualLength = 0;
	ehci_qtd *current = topDescriptor;
	uint32 dataToggle = 0;

	while (current && (current->token & EHCI_QTD_STATUS_ACTIVE) == 0) {
		dataToggle = current->token & EHCI_QTD_DATA_TOGGLE;
		size_t length = current->buffer_size;
		length -= (current->token >> EHCI_QTD_BYTES_SHIFT)
			& EHCI_QTD_BYTES_MASK;
		actualLength += length;

		if (current->next_phy & EHCI_ITEM_TERMINATE)
			break;

		current = current->next_log;
	}

	TRACE("read actual length (%ld bytes)\n", actualLength);
	*nextDataToggle = dataToggle > 0 ? true : false;
	return actualLength;
}


int32
EHCI::GetIsoAnchor(Pipe *pipe)
{
	for (int i = 0; i < kIsoAnchorCount; i++) {
		if (fIsoAnchors[i].pipe == pipe)
			return fIsoAnchors[i].next_frame;
	}
	return -1;
}


void
EHCI::SetIsoAnchor(Pipe *pipe, int32 frame)
{
	// The frame counts modulo the whole frame list (see SubmitIsochronous()).
	frame &= EHCI_FRAMELIST_ENTRIES_COUNT - 1;

	int free = -1;
	for (int i = 0; i < kIsoAnchorCount; i++) {
		if (fIsoAnchors[i].pipe == pipe) {
			fIsoAnchors[i].next_frame = frame;
			return;
		}
		if (fIsoAnchors[i].pipe == NULL && free < 0)
			free = i;
	}

	if (free < 0) {
		free = fIsoAnchorEvict;
		fIsoAnchorEvict = (fIsoAnchorEvict + 1) % kIsoAnchorCount;
	}

	fIsoAnchors[free].pipe = pipe;
	fIsoAnchors[free].next_frame = frame;
}


void
EHCI::ClearIsoAnchor(Pipe *pipe)
{
	for (int i = 0; i < kIsoAnchorCount; i++) {
		if (fIsoAnchors[i].pipe == pipe) {
			fIsoAnchors[i].pipe = NULL;
			fIsoAnchors[i].next_frame = -1;
		}
	}
}


size_t
EHCI::WriteIsochronousDescriptorChain(isochronous_transfer_data *transfer)
{
	// An isochronous OUT transfer used to complete with every packet
	// descriptor exactly as the submitter filled it in -- actual_length 0 and
	// an untouched status -- because this was a stub. A driver watching those
	// fields therefore saw a flawless stream whatever the controller did on
	// the wire, which is how a device that is playing nothing can be "ruled
	// out" as healthy.
	//
	// The controller does not write back a transmitted byte count for OUT
	// transactions: the transaction length field keeps the value we
	// programmed. It does clear the Active bit once the transaction has run,
	// and it records babble, transaction and data-buffer errors. So report the
	// programmed length for every packet that came back clean, and zero with
	// an error status for the rest.
	usb_isochronous_data *isochronousData
		= transfer->transfer->IsochronousData();
	uint32 packet = 0;
	size_t totalLength = 0;

	// Walk the slots the fill actually programmed (see itd_slot_stride).
	const uint32 slotStride
		= itd_slot_stride(transfer->transfer->TransferPipe());

	for (uint32 i = 0; i <= transfer->last_to_process; i++) {
		ehci_itd *itd = transfer->descriptors[i];
		for (uint32 j = 0; j <= itd->last_token
			&& packet < isochronousData->packet_count;
			j += slotStride, packet++) {

			size_t length = EHCI_ITD_TLENGTH_GET(itd->token[j]);
			uint32 status = EHCI_ITD_STATUS_GET(itd->token[j]);
			if (status != 0) {
				// Still active means the controller never reached this
				// transaction before its frame passed.
				isochronousData->packet_descriptors[packet].actual_length = 0;
				isochronousData->packet_descriptors[packet].status
					= (status & EHCI_ITD_STATUS_ACTIVE) != 0
						? B_DEV_TIMEOUT : B_DEV_CRC_ERROR;
				continue;
			}

			isochronousData->packet_descriptors[packet].actual_length = length;
			isochronousData->packet_descriptors[packet].status = B_OK;
			totalLength += length;
		}
	}

	return totalLength;
}


size_t
EHCI::ReadIsochronousDescriptorChain(isochronous_transfer_data *transfer)
{
	generic_io_vec *vector = transfer->transfer->Vector();
	size_t vectorCount = transfer->transfer->VectorCount();
	const bool physical = transfer->transfer->IsPhysical();
	size_t vectorOffset = 0;
	size_t vectorIndex = 0;
	usb_isochronous_data *isochronousData
		= transfer->transfer->IsochronousData();
	uint32 packet = 0;
	size_t totalLength = 0;
	size_t bufferOffset = 0;

	size_t packetSize = transfer->transfer->DataLength();
	packetSize /= isochronousData->packet_count;

	// Walk the slots the fill actually programmed (see itd_slot_stride).
	const uint32 slotStride
		= itd_slot_stride(transfer->transfer->TransferPipe());

	for (uint32 i = 0; i <= transfer->last_to_process; i++) {
		ehci_itd *itd = transfer->descriptors[i];
		for (uint32 j = 0; j <= itd->last_token
			&& packet < isochronousData->packet_count; j += slotStride) {

			size_t bufferSize = EHCI_ITD_TLENGTH_GET(itd->token[j]);
			if (EHCI_ITD_STATUS_GET(itd->token[j]) != 0)
				bufferSize = 0;
			isochronousData->packet_descriptors[packet].actual_length
				= bufferSize;

			if (bufferSize > 0)
				isochronousData->packet_descriptors[packet].status = B_OK;
			else
				isochronousData->packet_descriptors[packet].status = B_ERROR;

			totalLength += bufferSize;

			size_t offset = bufferOffset;
			size_t skipSize = packetSize - bufferSize;
			while (bufferSize > 0) {
				size_t length = min_c(bufferSize,
					vector[vectorIndex].length - vectorOffset);
				status_t status = generic_memcpy(
					vector[vectorIndex].base + vectorOffset, physical,
					(generic_addr_t)transfer->buffer_log + bufferOffset, false, length);
				ASSERT_ALWAYS(status == B_OK);

				offset += length;
				vectorOffset += length;
				bufferSize -= length;

				if (vectorOffset >= vector[vectorIndex].length) {
					if (++vectorIndex >= vectorCount) {
						TRACE("read isodescriptor chain (%ld bytes, no more "
							"vectors)\n", totalLength);
						return totalLength;
					}

					vectorOffset = 0;
				}
			}

			// skip to next packet offset
			while (skipSize > 0) {
				size_t length = min_c(skipSize,
					vector[vectorIndex].length - vectorOffset);
				vectorOffset += length;
				skipSize -= length;
				if (vectorOffset >= vector[vectorIndex].length) {
					if (++vectorIndex >= vectorCount) {
						TRACE("read isodescriptor chain (%ld bytes, no more "
							"vectors)\n", totalLength);
						return totalLength;
					}

					vectorOffset = 0;
				}
			}

			bufferOffset += packetSize;
			if (bufferOffset >= transfer->buffer_size)
				return totalLength;

			packet++;
		}
	}

	TRACE("ReadIsochronousDescriptorChain packet count %" B_PRId32 "\n",
		packet);

	return totalLength;
}


bool
EHCI::LockIsochronous()
{
	return (mutex_lock(&fIsochronousLock) == B_OK);
}


void
EHCI::UnlockIsochronous()
{
	mutex_unlock(&fIsochronousLock);
}


inline void
EHCI::WriteOpReg(uint32 reg, uint32 value)
{
#ifdef __ARM__
	// make the descriptors written before visible to the controller
	asm volatile ("dsb" : : : "memory");
#endif
	*(volatile uint32 *)(fOperationalRegisters + reg) = value;
}


inline uint32
EHCI::ReadOpReg(uint32 reg)
{
	return *(volatile uint32 *)(fOperationalRegisters + reg);
}


inline uint8
EHCI::ReadCapReg8(uint32 reg)
{
	return *(volatile uint8 *)(fCapabilityRegisters + reg);
}


inline uint16
EHCI::ReadCapReg16(uint32 reg)
{
	return *(volatile uint16 *)(fCapabilityRegisters + reg);
}


inline uint32
EHCI::ReadCapReg32(uint32 reg)
{
	return *(volatile uint32 *)(fCapabilityRegisters + reg);
}
