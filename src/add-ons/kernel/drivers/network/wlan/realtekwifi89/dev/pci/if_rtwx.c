/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * This file is BSD-3-Clause rather than MIT because of Realtek's
 * licensing: much of it follows the probe, start, stop and scan sequences
 * of the rtw89 driver of Linux v7.3.9 (commit d88db0afbbce),
 * drivers/net/wireless/realtek/rtw89, whose files are licensed GPL-2.0 OR
 * BSD-3-Clause and are used here under BSD-3-Clause.
 */

/*!	realtekwifi89: the Realtek RTL8852BE (PCI 10ec:b852, chip RTL8852B).

	An 802.11 station interface on OpenBSD's net80211.
	 - Attach does what rtw89 does at probe time (rtwx_probe_chip()): chip
	   version, power on, firmware download over the firmware command
	   channel, efuse, PHY capabilities, firmware elements, then the DMA
	   stopped and the power off. The firmware file stays loaded, as the
	   PHY tables point into it; the DMA rings and the MSI interrupt stay
	   set up until detach.
	 - Bringing the interface up does what rtw89_core_start() does
	   (rtwx_init_hw()): power on, MAC init with the firmware download,
	   PHY tables, coexistence, RF calibration, a first channel, the RX
	   filter of a scan, and the interrupts on. Bringing it down
	   (rtwx_stop_chip()) masks the interrupts, stops the DMA, verifies it
	   idle, stops the WCPU and powers the chip off; up, down and up again
	   start from the same state. net80211 and the driver entry points
	   run with Giant held (IFF_NEEDSGIANT, non-MPSAFE interrupt and
	   tasks), which serializes them.
	 - Scanning is host driven, as in OpenBSD's iwn and athn: on each scan
	   channel net80211 picks, the newstate task switches the radio there
	   and arms a dwell timer, whose expiry moves net80211 to the next
	   channel (ieee80211_next_scan()). net80211 sends probe requests
	   while it scans actively (IEEE80211_F_ASCAN), and skips the passive
	   channels then.
	 - TX: management frames on CH8, data on the AC rings (if_rtwx_tx.c);
	   frames are freed when queued, their DMA slots when the hardware has
	   released them.
	 - Interrupts: MSI only. glue.c masks the device's interrupts in
	   interrupt context; the handler thread (rtwx_intr()) reads and clears
	   the sources, releases RPQ, delivers RXQ and unmasks
	   (if_rtwx_pci.c, if_rtwx_rx.c).

	What it writes to PCI configuration space: the memory space enable bit
	if it is off, from attach until detach; bus mastering only while the
	DMA may run; the PHY rate and L1 control bytes of
	rtw89_pci_auto_refclk_cal() (the L1 bit is restored); MSI through the
	compat layer. The command register is written back at detach. The
	register window is mapped without the compat layer's
	bus_alloc_resource(), which would set the memory enable bit.

	Logging: see RTWX_NOTE, RTWX_LOG and RTWX_DPRINTF in if_rtwxvar.h.
	The attach ends with "RTWX-STAGE 3 ATTACH OK" or
	"RTWX-STAGE 3 ATTACH FAIL <step>".

	The register meanings come from the rtw89 driver of Linux v7.3.9; the
	comments name the file and line.
*/


/* The compat headers need this order; it is the one mediatekwifi uses. */
#include <sys/param.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/rwlock.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/endian.h>

#include <sys/refcnt.h>
#include <sys/task.h>
#include <machine/bus.h>

#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <sys/firmware.h>
#include <sys/haiku-module.h>

#include "if_rtwxvar.h"

#include <driver_settings.h>
#include <net/ifq.h>
#include <net/if_types.h>


#define SC_DEV_FOR_PCI				sc->sc_dev
	// the compat pci_intr_*() macros take the device from here


#define PCI_VENDOR_REALTEK			0x10ec
#define PCI_PRODUCT_REALTEK_RTL8852BE	0xb852

#define RTWX_FIRMWARE_NAME			"rtw8852b_fw-2.bin"
#define RTWX_FIRMWARE_SIZE			1594394
	// linux-firmware 47f82709fc3e, the version the firmware package pins

/* Not in the OpenBSD pcireg.h of the compat layer (PCIe base spec). */
#define RTWX_PCIE_DCAP_FLR			0x10000000
#define RTWX_PCIE_XCAP_TYPE(x)		(((x) >> 20) & 0xf)
#define RTWX_PCIE_LCAP_MAX_SPEED(x)	((x) & 0xf)
#define RTWX_PCIE_LCAP_MAX_WIDTH(x)	(((x) >> 4) & 0x3f)
#define RTWX_PCIE_LCAP_ASPM(x)		(((x) >> 10) & 0x3)
#define RTWX_PCIE_LCSR_SPEED(x)		(((x) >> 16) & 0xf)
#define RTWX_PCIE_LCSR_WIDTH(x)		(((x) >> 20) & 0x3f)
#define RTWX_PCIE_ECAP_L1SS			0x001e
#define RTWX_PCIE_L1SS_CTL1			0x08
#define RTWX_PCI_MAX_CAPS			48

#ifndef RTWX_DEBUG_LEVEL
#	define RTWX_DEBUG_LEVEL			1
#endif

int rtwx_debug = RTWX_DEBUG_LEVEL;

/*!	CCMP in the hardware (security CAM); 0 leaves every key to net80211's
	software crypto, as before. Off by default: with hardware CCMP a bulk
	download on the 8852B stalls after about 40 s while ping still works,
	and with software crypto it completes; the cause is under
	investigation. Build with -DRTWX_HW_CRYPTO=1 to test it.
*/
#ifndef RTWX_HW_CRYPTO
#	define RTWX_HW_CRYPTO			0
#endif

int rtwx_hw_crypto = RTWX_HW_CRYPTO;
bool rtwx_bringup = false;


static const char*
rtwx_yes_no(uint32_t value)
{
	return value != 0 ? "yes" : "no";
}


//	#pragma mark - PCI configuration space


static void
rtwx_dump_pcie_capability(device_t dev, int cap)
{
	uint32_t xcap = pci_read_config(dev, cap + PCI_PCIE_XCAP, 4);
	uint32_t dcap = pci_read_config(dev, cap + PCI_PCIE_DCAP, 4);
	uint32_t dcsr = pci_read_config(dev, cap + PCI_PCIE_DCSR, 4);
	uint32_t lcap = pci_read_config(dev, cap + PCI_PCIE_LCAP, 4);
	uint32_t lcsr = pci_read_config(dev, cap + PCI_PCIE_LCSR, 4);
	uint32_t dcsr2 = pci_read_config(dev, cap + PCI_PCIE_DCSR2, 4);

	RTWX_LOG("  PCIe: version %u, port type %u, devcap 0x%08x (FLR %s), "
		"devctl/sta 0x%08x, devctl2 0x%08x (LTR %s)",
		PCI_PCIE_XCAP_VER(xcap), RTWX_PCIE_XCAP_TYPE(xcap), dcap,
		rtwx_yes_no(dcap & RTWX_PCIE_DCAP_FLR), dcsr, dcsr2,
		rtwx_yes_no(dcsr2 & PCI_PCIE_DCSR2_LTREN));
	RTWX_LOG("  PCIe link cap 0x%08x: max gen %u x%u, ASPM support 0x%x",
		lcap, RTWX_PCIE_LCAP_MAX_SPEED(lcap), RTWX_PCIE_LCAP_MAX_WIDTH(lcap),
		RTWX_PCIE_LCAP_ASPM(lcap));
	RTWX_LOG("  PCIe link ctl/sta 0x%08x: gen %u x%u, ASPM L0s %s L1 %s, "
		"common clock %s, CLKREQ# %s, training %s",
		lcsr, RTWX_PCIE_LCSR_SPEED(lcsr), RTWX_PCIE_LCSR_WIDTH(lcsr),
		rtwx_yes_no(lcsr & PCI_PCIE_LCSR_ASPM_L0S),
		rtwx_yes_no(lcsr & PCI_PCIE_LCSR_ASPM_L1),
		rtwx_yes_no(lcsr & PCI_PCIE_LCSR_CCC),
		rtwx_yes_no(lcsr & PCI_PCIE_LCSR_ECPM),
		rtwx_yes_no(lcsr & PCI_PCIE_LCSR_LT));
}


static void
rtwx_dump_extended_capabilities(device_t dev)
{
	int offset = PCI_PCIE_ECAP;

	for (int i = 0; i < RTWX_PCI_MAX_CAPS && offset >= PCI_PCIE_ECAP; i++) {
		uint32_t header = pci_read_config(dev, offset, 4);
		if (header == 0 || header == 0xffffffff)
			break;

		RTWX_LOG("ecap 0x%04x v%u at 0x%03x", PCI_PCIE_ECAP_ID(header),
			PCI_PCIE_ECAP_VER(header), offset);
		if (PCI_PCIE_ECAP_ID(header) == RTWX_PCIE_ECAP_L1SS) {
			uint32_t control = pci_read_config(dev,
				offset + RTWX_PCIE_L1SS_CTL1, 4);
			RTWX_LOG("  L1 PM substates control 0x%08x: PCI-PM L1.2 %s "
				"L1.1 %s, ASPM L1.2 %s L1.1 %s", control,
				rtwx_yes_no(control & 0x1), rtwx_yes_no(control & 0x2),
				rtwx_yes_no(control & 0x4), rtwx_yes_no(control & 0x8));
		}
		offset = PCI_PCIE_ECAP_NEXT(header);
	}
}


/*!	Logs the configuration header and the capabilities. Returns why the
	chip registers cannot be read (not in D0), or NULL.
*/
static const char*
rtwx_dump_pci_config(struct rtwx_softc* sc)
{
	device_t dev = sc->sc_dev;
	const char* failure = NULL;

	for (int offset = 0; offset < 0x40; offset += 16) {
		RTWX_LOG("cfg %02x: %08x %08x %08x %08x", offset,
			pci_read_config(dev, offset, 4),
			pci_read_config(dev, offset + 4, 4),
			pci_read_config(dev, offset + 8, 4),
			pci_read_config(dev, offset + 12, 4));
	}

	uint32_t commandStatus = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 4);
	RTWX_LOG("command 0x%04x: memory space %s, bus master %s, "
		"INTx disabled %s (as found)",
		commandStatus & 0xffff,
		rtwx_yes_no(commandStatus & PCI_COMMAND_MEM_ENABLE),
		rtwx_yes_no(commandStatus & PCI_COMMAND_MASTER_ENABLE),
		rtwx_yes_no(commandStatus & PCI_COMMAND_INTERRUPT_DISABLE));
	if ((commandStatus & PCI_COMMAND_MASTER_ENABLE) != 0)
		RTWX_LOG("bus mastering is already enabled: the chip can DMA");

	if ((commandStatus & PCI_STATUS_CAPLIST_SUPPORT) == 0) {
		RTWX_LOG("no capability list");
		return failure;
	}

	int cap = PCI_CAPLIST_PTR(pci_read_config(dev, PCI_CAPLISTPTR_REG, 4))
		& ~3;
	for (int i = 0; i < RTWX_PCI_MAX_CAPS && cap >= 0x40; i++) {
		uint32_t header = pci_read_config(dev, cap, 4);
		RTWX_LOG("cap 0x%02x at 0x%02x: 0x%08x", PCI_CAPLIST_CAP(header), cap,
			header);

		switch (PCI_CAPLIST_CAP(header)) {
			case PCI_CAP_PWRMGMT:
			{
				uint32_t pmcsr = pci_read_config(dev, cap + PCI_PMCSR, 4);
				uint32_t state = pmcsr & PCI_PMCSR_STATE_MASK;
				RTWX_LOG("  power management: D%u, PME status %s, "
					"PME enable %s", state,
					rtwx_yes_no(pmcsr & 0x8000), rtwx_yes_no(pmcsr & 0x100));
				if (state != PCI_PMCSR_STATE_D0 && failure == NULL)
					failure = "not-in-d0";
				break;
			}
			case PCI_CAP_MSI:
				RTWX_LOG("  MSI: enabled %s, 64-bit %s, %u vectors capable, "
					"%u enabled", rtwx_yes_no(header & PCI_MSI_MC_MSIE),
					rtwx_yes_no(header & PCI_MSI_MC_C64),
					1U << ((header & PCI_MSI_MC_MMC) >> 17),
					1U << ((header & PCI_MSI_MC_MME) >> 20));
				break;
			case PCI_CAP_MSIX:
			{
				uint32_t table = pci_read_config(dev, cap + PCI_MSIX_TABLE, 4);
				RTWX_LOG("  MSI-X: enabled %s, function masked %s, "
					"%u vectors, table in BAR %u at 0x%x",
					rtwx_yes_no(header & PCI_MSIX_MC_MSIXE),
					rtwx_yes_no(header & PCI_MSIX_MC_FM),
					PCI_MSIX_MC_TBLSZ(header) + 1, table & PCI_MSIX_TABLE_BIR,
					table & PCI_MSIX_TABLE_OFF);
				break;
			}
			case PCI_CAP_PCIEXPRESS:
				rtwx_dump_pcie_capability(dev, cap);
				break;
		}

		cap = PCI_CAPLIST_NEXT(header) & ~3;
	}

	rtwx_dump_extended_capabilities(dev);

	// The vendor byte rtw89 reads in rtw89_pci_cfg_dac() and
	// rtw89_pci_auto_refclk_cal() (pci.h:1154-1157).
	uint8_t l1Control = pci_read_config(dev, RTW89_PCIE_L1_CTRL, 1);
	RTWX_LOG("cfg 0x%03x (L1 control) 0x%02x: L1 %s, 64-bit DMA %s",
		RTW89_PCIE_L1_CTRL, l1Control,
		rtwx_yes_no(l1Control & RTW89_PCIE_BIT_L1),
		rtwx_yes_no(l1Control & RTW89_PCIE_BIT_EN_64BITS));
	return failure;
}


//	#pragma mark - chip registers


/*!	Called by the register accessors when a 32-bit read returns all ones.
	Some registers legitimately do (R_AX_CK_EN once sys_init has enabled
	every CMAC clock), so the device is only taken for gone if its PCI ID
	in configuration space, or R_AX_SYS_CFG1, which never reads all ones on
	a chip that is there, reads all ones too. Both are read directly, not
	through the accessors, so this cannot recurse. A register that reads
	all ones on a device that is there is logged once (up to
	RTWX_ONES_REGS_MAX registers). Returns whether the device is gone.
*/
bool
rtwx_confirm_gone(struct rtwx_softc* sc, uint32_t reg)
{
	uint32_t id = pci_read_config(sc->sc_dev, PCI_ID_REG, 4);
	uint32_t config = *(volatile uint32_t*)(sc->sc_mmio + R_AX_SYS_CFG1);

	if (id == 0xffffffff || config == 0xffffffff) {
		RTWX_NOTE("register 0x%04x reads 0xffffffff, PCI ID 0x%08x, SYS_CFG1 "
			"0x%08x: the device is gone", reg, id, config);
		return true;
	}

	for (uint32_t i = 0; i < sc->sc_ones_count; i++) {
		if (sc->sc_ones_regs[i] == reg)
			return false;
	}
	if (sc->sc_ones_count < RTWX_ONES_REGS_MAX) {
		sc->sc_ones_regs[sc->sc_ones_count++] = reg;
		RTWX_LOG("register 0x%04x reads 0xffffffff, the device is there "
			"(PCI ID 0x%08x, SYS_CFG1 0x%08x)", reg, id, config);
	}
	return false;
}


/*!	Maps the start of BAR 2. The BAR is read from configuration space, not
	sized, as sizing it would write it.
*/
static const char*
rtwx_map_registers(struct rtwx_softc* sc)
{
	device_t dev = sc->sc_dev;
	uint32_t bar = pci_read_config(dev, PCI_MAPREG_START + 2 * 4, 4);
	uint64_t address = PCI_MAPREG_MEM_ADDR(bar);

	if ((bar & PCI_MAPREG_TYPE_MASK) != PCI_MAPREG_TYPE_MEM) {
		RTWX_LOG("BAR 2 is not memory space: 0x%08x", bar);
		return "bar2-not-memory";
	}
	if (PCI_MAPREG_MEM_TYPE(bar) == PCI_MAPREG_MEM_TYPE_64BIT) {
		address |= (uint64_t)pci_read_config(dev,
			PCI_MAPREG_START + 3 * 4, 4) << 32;
	}
	RTWX_LOG("BAR 2: 0x%08x, register window at 0x%" B_PRIx64, bar, address);
	if (address == 0 || (address & (B_PAGE_SIZE - 1)) != 0) {
		RTWX_LOG("BAR 2 is not assigned or not page aligned");
		return "bar2-unusable";
	}

	void* virtualAddress;
	sc->sc_mmio_area = map_physical_memory("rtwx registers", address,
		RTWX_MMIO_WINDOW, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virtualAddress);
	if (sc->sc_mmio_area < B_OK) {
		RTWX_LOG("cannot map the register window: %s",
			strerror(sc->sc_mmio_area));
		return "map-failed";
	}
	sc->sc_mmio = (volatile uint8_t*)virtualAddress;
	return NULL;
}


static const struct {
	uint32_t	reg;
	const char*	name;
} kDumpedRegisters[] = {
	{ R_AX_SYS_ISO_CTRL, "SYS_ISO_CTRL/FUNC_EN" },
	{ R_AX_SYS_PW_CTRL, "SYS_PW_CTRL" },
	{ R_AX_SYS_CLK_CTRL, "SYS_CLK_CTRL" },
	{ R_AX_SYS_ADIE_PAD_PWR_CTRL, "SYS_ADIE_PAD_PWR_CTRL" },
	{ R_AX_AFE_LDO_CTRL, "AFE_LDO_CTRL" },
	{ R_AX_GPIO_EXT_CTRL, "GPIO_EXT_CTRL" },
	{ R_AX_SYS_SDIO_CTRL, "SYS_SDIO_CTRL" },
	{ R_AX_PLATFORM_ENABLE, "PLATFORM_ENABLE" },
	{ R_AX_WLLPS_CTRL, "WLLPS_CTRL" },
	{ R_AX_SYS_CFG1, "SYS_CFG1" },
	{ R_AX_SYS_STATUS1, "SYS_STATUS1" },
	{ R_AX_HALT_H2C_CTRL, "HALT_H2C_CTRL" },
	{ R_AX_HALT_C2H_CTRL, "HALT_C2H_CTRL" },
	{ R_AX_HALT_H2C, "HALT_H2C" },
	{ R_AX_HALT_C2H, "HALT_C2H" },
	{ R_AX_HIMR0, "HIMR0" },
	{ R_AX_HISR0, "HISR0" },
	{ R_AX_WCPU_FW_CTRL, "WCPU_FW_CTRL" },
	{ R_AX_UDM0, "UDM0" },
	{ R_AX_UDM1, "UDM1" },
	{ R_AX_UDM2, "UDM2" },
	{ R_AX_GPIO8_15_FUNC_SEL, "GPIO8_15_FUNC_SEL" },
	{ R_AX_WLRF_CTRL, "WLRF_CTRL" },
	{ R_AX_IC_PWR_STATE, "IC_PWR_STATE" },
	{ R_AX_PCIE_INIT_CFG1, "PCIE_INIT_CFG1" },
	{ R_AX_PCIE_DMA_STOP1, "PCIE_DMA_STOP1" },
	{ R_AX_PCIE_DMA_BUSY1, "PCIE_DMA_BUSY1" },
	{ R_AX_PCIE_HIMR00, "PCIE_HIMR00" },
	{ R_AX_PCIE_HISR00, "PCIE_HISR00" },
	{ R_AX_PCIE_HIMR10, "PCIE_HIMR10" },
	{ R_AX_PCIE_HISR10, "PCIE_HISR10" },
};


static const struct {
	const char*	name;
	uint32_t	index;
	uint32_t	count;		// this and the base: 0 if not dumped
	uint32_t	baseLow;
	uint32_t	baseHigh;
} kDumpedRings[] = {
	{ "RXQ", R_AX_RXQ_RXBD_IDX, R_AX_RXQ_RXBD_NUM, R_AX_RXQ_RXBD_DESA_L,
		R_AX_RXQ_RXBD_DESA_H },
	{ "RPQ", R_AX_RPQ_RXBD_IDX, R_AX_RPQ_RXBD_NUM, R_AX_RPQ_RXBD_DESA_L,
		R_AX_RPQ_RXBD_DESA_H },
	{ "ACH0", R_AX_ACH0_TXBD_IDX, R_AX_ACH0_TXBD_NUM, R_AX_ACH0_TXBD_DESA_L,
		R_AX_ACH0_TXBD_DESA_H },
	{ "ACH1", R_AX_ACH1_TXBD_IDX, 0, 0, 0 },
	{ "ACH2", R_AX_ACH2_TXBD_IDX, 0, 0, 0 },
	{ "ACH3", R_AX_ACH3_TXBD_IDX, 0, 0, 0 },
	{ "CH8 (mgmt)", R_AX_CH8_TXBD_IDX, 0, 0, 0 },
	{ "CH9 (hi)", R_AX_CH9_TXBD_IDX, 0, 0, 0 },
	{ "CH12 (fwcmd)", R_AX_CH12_TXBD_IDX, R_AX_CH12_TXBD_NUM,
		R_AX_CH12_TXBD_DESA_L, R_AX_CH12_TXBD_DESA_H },
};


/* B_AX_WCPU_FWDL_STS_MASK values, fw.h:10-19 (enum rtw89_fw_dl_status) */
static const char* const kFirmwareDownloadStates[] = {
	"initial state",
	"download ongoing",
	"checksum fail",
	"security fail",
	"cv not match",
	"reserved",
	"download ready",
	"firmware running (init ready)",
};


static const char*
rtwx_mac_power_state(uint32_t state)
{
	switch (state) {
		case MAC_AX_MAC_OFF:
			return "OFF";
		case MAC_AX_MAC_ON:
			return "ON";
		case MAC_AX_MAC_LPS:
			return "LPS";
		default:
			return "unknown";
	}
}


static void
rtwx_decode_power(struct rtwx_softc* sc)
{
	uint32_t power = rtwx_read32(sc, R_AX_IC_PWR_STATE);
	uint32_t macState = FIELD_GET(B_AX_WLMAC_PWR_STE_MASK, power);

	// rtw89_mac_reset_pwr_state_ax() (mac.c:4104-4122) treats MAC_AX_MAC_ON
	// as "MAC has already powered on" and power cycles the chip.
	RTWX_LOG("WLMAC power: %s (state %u, whole system state 0x%03x)",
		rtwx_mac_power_state(macState), macState,
		FIELD_GET(B_AX_WHOLE_SYS_PWR_STE_MASK, power));

	// The bits rtw8852b_pwr_on_func() and rtw8852b_pwr_off_func() set,
	// clear and poll (rtw8852b.c:385-588).
	uint32_t control = rtwx_read32(sc, R_AX_SYS_PW_CTRL);
	RTWX_LOG("SYS_PW_CTRL: system power ready %s, WLON %s, ONMAC request %s, "
		"OFFMAC request %s, SW LPS %s, HPDN %s, WL suspend %s, "
		"PCIe suspend %s",
		rtwx_yes_no(control & B_AX_RDY_SYSPWR),
		rtwx_yes_no(control & B_AX_EN_WLON),
		rtwx_yes_no(control & B_AX_APFN_ONMAC),
		rtwx_yes_no(control & B_AX_APFM_OFFMAC),
		rtwx_yes_no(control & B_AX_APFM_SWLPS),
		rtwx_yes_no(control & B_AX_APDM_HPDN),
		rtwx_yes_no(control & B_AX_AFSM_WLSUS_EN),
		rtwx_yes_no(control & B_AX_AFSM_PCIE_SUS_EN));

	uint32_t functions = rtwx_read8(sc, R_AX_SYS_FUNC_EN);
	RTWX_LOG("BB: global reset released %s, reset released %s; "
		"AON power cut %s; CPU clock %s",
		rtwx_yes_no(functions & B_AX_FEN_BB_GLB_RSTN),
		rtwx_yes_no(functions & B_AX_FEN_BBRSTB),
		rtwx_yes_no(rtwx_read32(sc, R_AX_AFE_LDO_CTRL) & B_AX_AON_OFF_PC_EN),
		rtwx_yes_no(rtwx_read32(sc, R_AX_SYS_CLK_CTRL) & B_AX_CPU_CLK_EN));

	// rtw89_mac_check_mac_en_ax() (mac.c:62-84) reads this register and
	// treats 0xeaeaeaea and 0xdeadbeef as "not enabled". It lies in the MAC
	// power domain, so it is left alone while the MAC is off.
	if (macState == MAC_AX_MAC_OFF) {
		RTWX_LOG("DMAC: not read, the MAC is off");
		return;
	}
	uint32_t dmac = rtwx_read32(sc, R_AX_DMAC_FUNC_EN);
	RTWX_LOG("DMAC: DMAC_FUNC_EN 0x%08x: MAC function %s, DMAC function %s",
		dmac, rtwx_yes_no(dmac != RTW89_R32_EA && dmac != RTW89_R32_DEAD
			&& (dmac & B_AX_MAC_FUNC_EN) != 0),
		rtwx_yes_no(dmac != RTW89_R32_EA && dmac != RTW89_R32_DEAD
			&& (dmac & B_AX_DMAC_FUNC_EN) != 0));
}


static void
rtwx_decode_wcpu(struct rtwx_softc* sc)
{
	uint32_t platform = rtwx_read32(sc, R_AX_PLATFORM_ENABLE);
	uint32_t control = rtwx_read32(sc, R_AX_WCPU_FW_CTRL);
	uint32_t state = FIELD_GET(B_AX_WCPU_FWDL_STS_MASK, control);

	// rtw89_mac_enable_cpu_ax() fails with -EFAULT while WCPU_EN is set
	// (mac.c:4161-4168).
	RTWX_LOG("WCPU: %s (platform %s, APB wrapper %s, AXI DMA %s)",
		(platform & B_AX_WCPU_EN) != 0 ? "enabled" : "disabled",
		rtwx_yes_no(platform & B_AX_PLATFORM_EN),
		rtwx_yes_no(platform & B_AX_APB_WRAP_EN),
		rtwx_yes_no(platform & B_AX_AXIDMA_EN));
	RTWX_LOG("firmware download: %s (status %u), download enabled %s, "
		"H2C path ready %s, download path ready %s, boot reason %u",
		kFirmwareDownloadStates[state], state,
		rtwx_yes_no(control & B_AX_WCPU_FWDL_EN),
		rtwx_yes_no(control & B_AX_H2C_PATH_RDY),
		rtwx_yes_no(control & B_AX_FWDL_PATH_RDY),
		FIELD_GET(B_AX_BOOT_REASON_MASK,
			(uint32_t)rtwx_read16(sc, R_AX_BOOT_REASON)));
	if ((platform & B_AX_WCPU_EN) == 0 && state != 0) {
		// rtw89 writes the initial state only when it enables the WCPU for
		// a download (rtw89_mac_enable_cpu_ax(), mac.c:4179-4182), which
		// this stage does not do.
		RTWX_LOG("firmware download status is stale: the WCPU is disabled");
	}
}


static void
rtwx_decode_dma(struct rtwx_softc* sc)
{
	// rtw89_pci_ctrl_dma_trx() and _io() switch these (pci.c:2091-2118), and
	// rtw89_pci_ops_mac_pre_init_ax() stops and polls them (pci.c:3070-3144).
	uint32_t config = rtwx_read32(sc, R_AX_PCIE_INIT_CFG1);
	uint32_t stop = rtwx_read32(sc, R_AX_PCIE_DMA_STOP1);
	uint32_t busy = rtwx_read32(sc, R_AX_PCIE_DMA_BUSY1);

	RTWX_LOG("DMA: TX HCI %s, RX HCI %s, RXBD mode %s",
		(config & B_AX_TXHCI_EN) != 0 ? "enabled" : "disabled",
		(config & B_AX_RXHCI_EN) != 0 ? "enabled" : "disabled",
		(config & B_AX_RXBD_MODE) != 0 ? "packet" : "separation");
	RTWX_LOG("DMA stop: PCIe IO %s, WPDMA %s, TX channels 0x%05x of 0x%05x, "
		"RXQ %s, RPQ %s",
		rtwx_yes_no(stop & B_AX_STOP_PCIEIO),
		rtwx_yes_no(stop & B_AX_STOP_WPDMA),
		stop & B_AX_TX_STOP1_MASK_V1, B_AX_TX_STOP1_MASK_V1,
		rtwx_yes_no(stop & B_AX_STOP_RXQ),
		rtwx_yes_no(stop & B_AX_STOP_RPQ));
	RTWX_LOG("DMA busy: TX channels 0x%05x, RXQ %s, RPQ %s, PCIe IO %s "
		"(TX %s, RX %s), WPDMA %s -> %s",
		busy & DMA_BUSY1_CHECK_V1,
		rtwx_yes_no(busy & B_AX_RXQ_BUSY),
		rtwx_yes_no(busy & B_AX_RPQ_BUSY),
		rtwx_yes_no(busy & B_AX_PCIEIO_BUSY),
		rtwx_yes_no(busy & B_AX_PCIEIO_TX_BUSY),
		rtwx_yes_no(busy & B_AX_PCIEIO_RX_BUSY),
		rtwx_yes_no(busy & B_AX_WPDMA_BUSY),
		(busy & (DMA_BUSY1_CHECK_V1 | B_AX_RXQ_BUSY | B_AX_RPQ_BUSY)) != 0
			? "DMA ACTIVE" : "idle");

	for (size_t i = 0; i < nitems(kDumpedRings); i++) {
		uint32_t index = rtwx_read32(sc, kDumpedRings[i].index);
		if (kDumpedRings[i].count == 0) {
			RTWX_LOG("ring %s: host index %u, hardware index %u",
				kDumpedRings[i].name, FIELD_GET(TXBD_HOST_IDX_MASK, index),
				FIELD_GET(TXBD_HW_IDX_MASK, index));
			continue;
		}

		uint32_t low = rtwx_read32(sc, kDumpedRings[i].baseLow);
		uint32_t high = rtwx_read32(sc, kDumpedRings[i].baseHigh);
		RTWX_LOG("ring %s: host index %u, hardware index %u, %u entries, "
			"base 0x%08x%08x%s", kDumpedRings[i].name,
			FIELD_GET(TXBD_HOST_IDX_MASK, index),
			FIELD_GET(TXBD_HW_IDX_MASK, index),
			FIELD_GET(B_AX_DESC_NUM_MSK,
				(uint32_t)rtwx_read16(sc, kDumpedRings[i].count)),
			high, low, (low | high) != 0 ? " (programmed)" : "");
	}
}


static void
rtwx_decode_interrupts(struct rtwx_softc* sc)
{
	// The registers rtw89_pci_enable_intr(), rtw89_pci_disable_intr() and
	// rtw89_pci_recognize_intrs() use (pci.c:774-866).
	uint32_t mask0 = rtwx_read32(sc, R_AX_HIMR0);
	uint32_t mask00 = rtwx_read32(sc, R_AX_PCIE_HIMR00);
	uint32_t mask10 = rtwx_read32(sc, R_AX_PCIE_HIMR10);

	RTWX_LOG("interrupts: HIMR0 0x%08x (halt C2H %s, watchdog %s), "
		"PCIE_HIMR00 0x%08x, PCIE_HIMR10 0x%08x -> %s", mask0,
		rtwx_yes_no(mask0 & B_AX_HALT_C2H_INT_EN),
		rtwx_yes_no(mask0 & B_AX_WDT_TIMEOUT_INT_EN), mask00, mask10,
		(mask0 | mask00 | mask10) != 0 ? "UNMASKED sources" : "all masked");
	RTWX_LOG("interrupt status: HISR0 0x%08x, PCIE_HISR00 0x%08x, "
		"PCIE_HISR10 0x%08x", rtwx_read32(sc, R_AX_HISR0),
		rtwx_read32(sc, R_AX_PCIE_HISR00), rtwx_read32(sc, R_AX_PCIE_HISR10));
}


static void
rtwx_decode_rfkill(struct rtwx_softc* sc)
{
	// rtw89 sets GPIO 9 up as an input (pin function 0xf, mode and I/O
	// select bits cleared, rtw8852b.c:208-215 via rtw89_core_rfkill_init(),
	// core.c:7312-7320), then reads it as a byte; the radio is blocked when
	// the pin reads 0 (rtw8852b.c:1081, core.c:7322-7327).
	uint32_t function = FIELD_GET(B_AX_PINMUX_GPIO9_FUNC_SEL_MASK,
		rtwx_read32(sc, R_AX_GPIO8_15_FUNC_SEL));
	uint32_t control = rtwx_read32(sc, R_AX_GPIO_EXT_CTRL);
	bool level = (rtwx_read8(sc, R_AX_GPIO_EXT_CTRL) & B_AX_GPIO_IN_9) != 0;

	if (function == 0xf && (control & B_AX_GPIO_MOD_9) == 0
		&& (control & B_AX_GPIO_IO_SEL_9) == 0) {
		RTWX_LOG("rfkill GPIO9: %s", level
			? "radio enabled" : "radio disabled (W_DISABLE# asserted)");
	} else {
		RTWX_LOG("rfkill GPIO9: pin not set up as a GPIO input (function "
			"0x%x, mode %u, output %u), level %u is not meaningful; rtw89 "
			"sets it up after power on", function,
			(control & B_AX_GPIO_MOD_9) != 0,
			(control & B_AX_GPIO_IO_SEL_9) != 0, level);
	}
}


/*!	Logs the chip registers under the heading \a label. Returns false if the
	device is gone.
*/
static bool
rtwx_dump_registers(struct rtwx_softc* sc, const char* label)
{
	RTWX_LOG("---- registers %s ----", label);

	// rtw89_read_chip_ver() takes the cut version from here (core.c:7121).
	uint32_t config = rtwx_read32(sc, R_AX_SYS_CFG1);
	if (sc->sc_gone || config == RTW89_R32_DEAD) {
		RTWX_LOG("SYS_CFG1 reads 0x%08x: the device is gone (not responding "
			"on the bus, or in reset); no further register is read", config);
		sc->sc_gone = true;
		return false;
	}

	for (size_t i = 0; i < nitems(kDumpedRegisters); i++) {
		RTWX_LOG("reg 0x%04x %-22s 0x%08x", kDumpedRegisters[i].reg,
			kDumpedRegisters[i].name,
			rtwx_read32(sc, kDumpedRegisters[i].reg));
	}

	uint32_t cut = FIELD_GET(B_AX_CHIP_VER_MASK, config);
	RTWX_LOG("chip: cut version %u (%c-cut)", cut, 'A' + (char)cut);

	rtwx_decode_power(sc);
	rtwx_decode_wcpu(sc);
	rtwx_decode_dma(sc);
	rtwx_decode_interrupts(sc);
	rtwx_decode_rfkill(sc);
	return !sc->sc_gone;
}


//	#pragma mark - chip sequences


static int64
rtwx_elapsed_ms(bigtime_t start)
{
	return (system_time() - start + 500) / 1000;
}


static void
rtwx_set_bus_master(struct rtwx_softc* sc, bool enable)
{
	device_t dev = sc->sc_dev;
	uint16_t command = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2);
	uint16_t value = enable ? command | PCI_COMMAND_MASTER_ENABLE
		: command & ~PCI_COMMAND_MASTER_ENABLE;

	// The 16-bit write leaves the status register (RW1C bits) alone.
	pci_write_config(dev, PCI_COMMAND_STATUS_REG, value, 2);
	RTWX_LOG("command 0x%04x -> 0x%04x: bus mastering %s", command,
		(uint16_t)pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2),
		enable ? "on" : "off");
}


/*!	Reads and parses the efuse as rtw89_chip_efuse_info_setup() does after
	the download (core.c:7281-7287), and checks the MAC address.
*/
static const char*
rtwx_read_efuse(struct rtwx_softc* sc)
{
	bigtime_t start = system_time();
	status_t status = rtwx_parse_efuse_map(sc);
	if (status == B_OK && !sc->sc_gone)
		status = rtwx_parse_phycap_map(sc);
	RTWX_LOG("efuse read: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	if (status == B_BAD_DATA)
		return "efuse-blank";
	if (status != B_OK)
		return "efuse";

	static const uint8_t kZero[6];
	static const uint8_t kBlank[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	if (memcmp(sc->sc_efuse.addr, kZero, 6) == 0
		|| memcmp(sc->sc_efuse.addr, kBlank, 6) == 0
		|| (sc->sc_efuse.addr[0] & 0x01) != 0)
		return "efuse-mac-address";
	return NULL;
}


/*!	Logs the result and time of an init step, a failure at every debug
	level; returns \a step if it failed, NULL otherwise.
*/
static const char*
rtwx_init_step(struct rtwx_softc* sc, const char* step, status_t status,
	bigtime_t start)
{
	if (sc->sc_gone)
		status = B_DEV_NOT_READY;
	if (status != B_OK) {
		RTWX_NOTE("init %s: %s, %" B_PRId64 " ms", step, strerror(status),
			rtwx_elapsed_ms(start));
		return step;
	}
	RTWX_LOG("init %s: ok, %" B_PRId64 " ms", step, rtwx_elapsed_ms(start));
	return NULL;
}


#define RTWX_STEP(name, expression) \
	do { \
		bigtime_t _start = system_time(); \
		status_t _status = (expression); \
		failure = rtwx_init_step(sc, name, _status, _start); \
		if (failure != NULL) \
			return failure; \
	} while (false)


/*!	rtw89_core_start() (core.c:6646-6713) up to rtw89_hci_start(), with the
	DMA rings set up and bus mastering on:
	 - rtw89_mac_preinit(): rtw89_mac_pwr_on(); mac_func_en is NULL for AX
	   (mac.c:7489); bb_preinit is NULL for the 8852B (rtw8852b.c:849),
	 - rtw89_phy_init_bb_afe() (phy.c:1913): nothing without an AFE_PWR_SEQ
	   element, which this firmware does not have,
	 - rtw89_mac_init() (mac.c:4360-4399): rtw89_mac_partial_init() (the
	   firmware download), the 8852B enable_bb_rf, sys_init_ax(),
	   trx_init_ax() (mac.c:4029-4080: dmac_init_ax(), cmac_init_ax(),
	   enable_imr_ax() for the DMAC and CMAC 0, err_imr_ctrl_ax(),
	   set_host_rpr_ax()), rtw89_mac_feat_init() (nothing for BA CAM v0,
	   mac.c:4082-4102), the PCIe mac_post_init and the offload config H2C,
	 - rtw89_btc_ntfy_poweron(): not done (no BT); rtw89_btc_ntfy_init()
	   as the Wi-Fi only set up of DESIGN 5.1,
	 - rtw89_chip_reset_bb_rf() (mac.h:1377-1391): disable, then enable,
	 - rtw89_phy_init_bb_reg() and rtw89_phy_init_rf_reg() with the
	   tables of the firmware elements (core.c:6679-6681), and the NCTL
	   table of rtw89_phy_dm_init() (core.c:6685),
	 - of rtw89_phy_dm_init(): BB settings, NCTL, RF calibration (RCK,
	   DACK, RX DCK), TX power reference, power trim, TX/RX path,
	 - rtw89_mac_cfg_ppdu_status_bands() and rtw89_mac_update_rts_threshold()
	   (core.c:6688-6690); set_edcca_mode and cfg_phy_rpt are NULL for AX
	   (mac.c:7498-7499),
	 - then, as checks: an RF register read back on both paths and the
	   thermal meter.
	The power off at the start is the one of the probe (core.c:7422), done
	again here so that a second start finds the chip as the first did.
*/
static const char*
rtwx_start_chip(struct rtwx_softc* sc)
{
	const char* failure;

	RTWX_STEP("power-off", rtwx_mac_pwr_off(sc));
	RTWX_STEP("power-on", rtwx_mac_pwr_on(sc));
	RTWX_LOG("init: no AFE_PWR_SEQ element, phy_init_bb_afe does nothing");

	// rtw89_mac_partial_init() (mac.c:4307-4340)
	rtwx_mac_ctrl_hci_dma_trx(sc, true);
	RTWX_STEP("mac-dmac-pre-init", rtwx_mac_dmac_pre_init(sc));
	RTWX_STEP("pci-pre-init", rtwx_pci_mac_pre_init(sc));
	RTWX_STEP("firmware-download", rtwx_fw_download(sc, &sc->sc_fw));

	RTWX_STEP("bb-rf-enable", rtwx_8852b_mac_enable_bb_rf(sc));
	RTWX_STEP("mac-sys", rtwx_mac_sys_init(sc));
	RTWX_STEP("mac-dle", rtwx_mac_dle_init_scc(sc));
	RTWX_STEP("mac-hfc", rtwx_mac_hfc_init_scc(sc));
	RTWX_STEP("mac-dmac", rtwx_mac_dmac_init(sc));
	RTWX_STEP("mac-cmac", rtwx_mac_cmac_init(sc));
	RTWX_STEP("mac-imr", rtwx_mac_enable_imr(sc));
	RTWX_STEP("mac-host-rpr", rtwx_mac_set_host_rpr(sc));
	RTWX_STEP("pci-post-init", rtwx_pci_mac_post_init(sc));
	RTWX_STEP("h2c-ofld-cfg", rtwx_fw_h2c_set_ofld_cfg(sc));

	RTWX_STEP("bb-rf-disable", rtwx_8852b_mac_disable_bb_rf(sc));
	RTWX_STEP("bb-rf-reset", rtwx_8852b_mac_enable_bb_rf(sc));

	// rtw89_phy_init_bb_reg() (phy.c:1885-1911); bb_postinit is NULL for
	// the 8852B (rtw8852b.c:850)
	RTWX_STEP("bb-table", rtwx_phy_init_bb_reg(sc));
	rtwx_init_txpwr_unit(sc);
	RTWX_STEP("bb-gain", rtwx_phy_init_bb_gain(sc));
	rtwx_phy_bb_reset(sc);

	// rtw89_phy_init_rf_reg(rtwdev, false) (phy.c:2005-2039)
	RTWX_STEP("rf-table-a", rtwx_phy_init_rf_reg(sc, 0));
	RTWX_STEP("rf-table-b", rtwx_phy_init_rf_reg(sc, 1));

	// rtw89_btc_ntfy_init() (core.c:6683), Wi-Fi only
	RTWX_STEP("coex", rtwx_coex_init(sc));

	// of rtw89_phy_dm_init() (phy.c:8235-8261): the BB settings, the NCTL
	// table, the RF calibrations of rtw8852b_rfk_init() (rtw8852b.c:
	// 697-709), the TX power reference, the power trim and the TX/RX path,
	// on the default channel, 2 GHz channel 1, 20 MHz (core.c:396-400).
	// The dynamic mechanisms (DIG, CFO, EDCCA, environment monitor) are
	// not started yet.
	rtwx_chan_create(&sc->sc_chan, 1, 1, RTW89_BAND_2G,
		RTW89_CHANNEL_WIDTH_20);
	rtwx_bb_sethw(sc);
	RTWX_STEP("rf-nctl", rtwx_phy_init_rf_nctl(sc));
	rtwx_rfk_dpk_init(sc);
	RTWX_STEP("rfk-rck", rtwx_rfk_rck(sc));
	RTWX_STEP("rfk-dack", rtwx_rfk_dack(sc));
	RTWX_STEP("rfk-rxdck", rtwx_rfk_rx_dck(sc));
	rtwx_set_txpwr_ctrl(sc);
	rtwx_power_trim(sc);
	rtwx_bb_cfg_txrx_path(sc);
	// rtw89_phy_cfo_init(), also of rtw89_phy_dm_init()
	rtwx_cfo_init(sc);

	RTWX_STEP("mac-ppdu-status", rtwx_mac_cfg_ppdu_status(sc));
	rtwx_mac_update_rts_threshold(sc);
	RTWX_LOG("mac: AGG_LEN_HT_0 0x%08x, PPDU_STAT 0x%08x, HW_RPT_FWD 0x%08x",
		rtwx_mac_read32(sc, R_AX_AGG_LEN_HT_0),
		rtwx_mac_read32(sc, R_AX_PPDU_STAT), rtwx_read32(sc, R_AX_HW_RPT_FWD));

	RTWX_STEP("rf-readback", rtwx_rf_readback(sc));
	RTWX_STEP("thermal", rtwx_rf_read_thermal(sc));
	return NULL;
}


/*!	The RX filter of mac80211 while it scans (FIF_BCN_PRBRESP_PROMISC in
	rtw89_ops_configure_filter(), mac80211.c:341-351): the default filter
	of the CMAC init without the beacon BSSID check, the broadcast check
	and the address 1 match.
*/
#define RTWX_RX_FLTR_SCAN \
	(DEFAULT_AX_RX_FLTR & ~(B_AX_A_BCN_CHK_EN | B_AX_A_BC | B_AX_A_A1_MATCH))


/*!	What the interface coming up does to the chip: rtwx_start_chip(), the
	first channel (rtw89_set_channel() from rtw89_ops_config() once mac80211
	has a channel; here the one rtw89 starts on) and rtw89_hci_start()
	(rtw89_pci_ops_start(): the interrupts). On the
	first start after attach, the IQK of rtw8852b_rfk_channel() also runs
	once on that channel as a check; rtw89 runs it when a station
	associates. From here on until rtwx_stop_chip() has verified the DMA
	stopped, the DMA memory is not freed.
*/
static const char*
rtwx_init_hw(struct rtwx_softc* sc)
{
	const char* failure;

	sc->sc_chip_up = true;
	sc->sc_dma_running = true;
	rtwx_set_bus_master(sc, true);

	failure = rtwx_start_chip(sc);
	if (failure != NULL)
		return failure;

	struct rtwx_chan chan;
	uint32_t lck = 0;
	rtwx_chan_create(&chan, 1, 1, RTW89_BAND_2G, RTW89_CHANNEL_WIDTH_20);
	RTWX_STEP("channel", rtwx_set_channel(sc, &chan, &lck));

	if (!sc->sc_started_once) {
		bigtime_t start = system_time();
		status_t status = rtwx_rfk_iqk(sc);
		RTWX_LOG("init: iqk check on channel 1: %s, %" B_PRId64 " ms",
			status == B_OK ? "ok" : strerror(status), rtwx_elapsed_ms(start));
	}

	rtwx_rx_flush_pending(sc, false);
	rtwx_tx_reset(sc);
	sc->sc_tx_basic_index = RTWX_TX_RATE_NONE;
	sc->sc_tx_supp_index = RTWX_TX_RATE_NONE;
	sc->sc_ra_stbc = sc->sc_ra_ldpc = false;
	sc->sc_running = true;
	rtwx_pci_clear_intr(sc);
	rtwx_pci_enable_intr(sc);
	RTWX_NOTE("up: interrupts on");
	// Not in rtw89: the RX rings filled while the interrupts were masked
	// (PPDU status during the calibrations); handle them once here rather
	// than rely on unmasking a pending source to raise an MSI.
	rtwx_pci_interrupt(sc);

	// mac80211 adds the station interface once the device has started
	RTWX_STEP("vif", rtwx_vif_init(sc));
	return sc->sc_gone ? "device-gone" : NULL;
}


/*!	rtw89_core_stop() (core.c:6715-6758) for what runs: rtw89_hci_stop()
	(the interrupts off), rtw89_hci_deinit() (the DMA stopped, verified
	idle), the WCPU stopped, bus mastering off and rtw89_mac_pwr_off().
	Frames waiting for their PPDU status are dropped. If the DMA does not
	stop, sc_dma_running stays set and the DMA memory is leaked at detach.
*/
static status_t
rtwx_stop_chip(struct rtwx_softc* sc)
{
	bigtime_t start = system_time();
	status_t status = B_OK;

	sc->sc_running = false;
	if (!sc->sc_gone && sc->sc_chip_up)
		rtwx_coex_wl_off(sc);
	if (!sc->sc_gone)
		rtwx_pci_disable_intr(sc);
	rtwx_rx_flush_pending(sc, false);

	if (!sc->sc_gone) {
		rtwx_pci_wait_fwcmd_idle(sc);
		status = rtwx_pci_deinit(sc);
		if (status == B_OK) {
			sc->sc_dma_running = false;
			// the frames still in flight are gone with the DMA stopped
			rtwx_tx_stop(sc);
		} else
			RTWX_NOTE("stop: the DMA did not stop: %s", strerror(status));
		rtwx_mac_disable_cpu(sc);
	}
	rtwx_set_bus_master(sc, false);

	if (!sc->sc_gone) {
		status_t powerStatus = rtwx_mac_pwr_off(sc);
		if (status == B_OK)
			status = powerStatus;
	}
	sc->sc_chip_up = false;
	if (sc->sc_gone)
		status = B_DEV_NOT_READY;
	RTWX_LOG("stop: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	return status;
}


/*!	rtw89_pci_probe() (pci.c:4769-4852) and rtw89_chip_info_setup()
	(core.c:7371-7425) on a PCIe 8852B, with the DMA rings allocated:
	 - rtw89_read_chip_ver() (core.c:7377) and rtw89_mac_pwr_on()
	   (core.c:7379),
	 - rtw89_fw_recognize() (core.c:7391) on the file loaded at attach,
	 - bus mastering (pci_set_master(), pci.c:3282), here only while the
	   DMA runs,
	 - rtw89_chip_efuse_info_setup() (core.c:7262-7298):
	   rtw89_mac_partial_init() (mac.c:4307-4340: HCI DMA on, DMAC pre-init,
	   PCI mac_pre_init, firmware download; fwdl_preconfig is NULL for AX),
	   the efuse and phycap maps, rtw89_mac_setup_phycap() (the H2C/C2H
	   register exchange) and rtw89_hci_mac_pre_deinit(),
	 - rtw89_fw_recognize_elements() (core.c:7401),
	 - then the DMA stop of rtw89_pci_ops_deinit(), the WCPU stop, bus
	   mastering off, and rtw89_mac_pwr_off() (core.c:7422), also when a
	   step failed.
	Returns the step that failed, or NULL.
*/
static const char*
rtwx_probe_chip(struct rtwx_softc* sc)
{
	const uint8_t* file = (const uint8_t*)sc->sc_fwfile->data;
	size_t fileSize = sc->sc_fwfile->datasize;
	const char* failure = NULL;
	const char* step = "chip-version";
	bool busMaster = false;
	bigtime_t start;
	status_t status;

	if (rtwx_read_chip_ver(sc) != B_OK) {
		failure = step;
		goto power_off;
	}
	RTWX_LOG("chip: CV %u (%c-cut), ACV %u", sc->sc_cv, 'A' + (char)sc->sc_cv,
		sc->sc_acv);

	step = "power-on";
	start = system_time();
	status = rtwx_mac_pwr_on(sc);
	RTWX_LOG("power on: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	if (status != B_OK) {
		failure = step;
		goto power_off;
	}

	step = "firmware-recognize";
	if (rtwx_fw_recognize(sc, file, fileSize, &sc->sc_fw) != B_OK) {
		failure = step;
		goto power_off;
	}

	sc->sc_dma_running = true;
	rtwx_set_bus_master(sc, true);
	busMaster = true;

	step = "pre-init";
	start = system_time();
	rtwx_mac_ctrl_hci_dma_trx(sc, true);
	status = rtwx_mac_dmac_pre_init(sc);
	if (status != B_OK)
		failure = "dmac-pre-init";
	else {
		status = rtwx_pci_mac_pre_init(sc);
		if (status != B_OK)
			failure = "pci-pre-init";
	}
	RTWX_LOG("pre-init: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	if (failure != NULL)
		goto teardown;

	step = "firmware-download";
	start = system_time();
	status = rtwx_fw_download(sc, &sc->sc_fw);
	RTWX_LOG("firmware download: %s, %" B_PRIu32 " H2C packets, %" B_PRId64
		" ms", strerror(status), sc->sc_h2c_count, rtwx_elapsed_ms(start));
	if (status != B_OK) {
		failure = step;
		goto teardown;
	}

	step = "efuse";
	failure = rtwx_read_efuse(sc);
	if (failure != NULL)
		goto teardown;

	step = "phycap";
	start = system_time();
	status = rtwx_mac_setup_phycap(sc);
	RTWX_LOG("phycap H2C/C2H: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	if (status != B_OK) {
		failure = step;
		goto teardown;
	}

	rtwx_pci_power_wake(sc, false);
	rtwx_fw_recognize_elements(sc, file, fileSize);

teardown:
	if (!sc->sc_gone) {
		step = "dma-stop";
		rtwx_pci_wait_fwcmd_idle(sc);
		start = system_time();
		status = rtwx_pci_deinit(sc);
		RTWX_LOG("dma stop: %s, %" B_PRId64 " ms", strerror(status),
			rtwx_elapsed_ms(start));
		if (status == B_OK)
			sc->sc_dma_running = false;
		else if (failure == NULL)
			failure = step;
		rtwx_mac_disable_cpu(sc);
	}
	if (busMaster)
		rtwx_set_bus_master(sc, false);

power_off:
	if (sc->sc_gone) {
		RTWX_NOTE("the device is gone (during %s)", step);
		return "device-gone";
	}

	start = system_time();
	status = rtwx_mac_pwr_off(sc);
	RTWX_LOG("power off: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	if (sc->sc_gone)
		return "device-gone";
	if (status != B_OK && failure == NULL)
		failure = "power-off";

	uint32_t state = rtwx_read32_mask(sc, R_AX_IC_PWR_STATE,
		B_AX_WLMAC_PWR_STE_MASK);
	RTWX_LOG("power off: WLMAC power state %" B_PRIu32 " (%s)", state,
		state == MAC_AX_MAC_OFF ? "OFF" : "NOT OFF");
	if (state != MAC_AX_MAC_OFF && failure == NULL)
		failure = "power-off-verify";

	return failure;
}


//	#pragma mark - firmware


/*!	Loads the firmware file through the compat firmware API (the
	equivalent of rtw89's request_firmware()). Returns NULL if it is
	missing.
*/
static const struct firmware*
rtwx_load_firmware(void)
{
	const struct firmware* firmware = firmware_get(RTWX_FIRMWARE_NAME);
	if (firmware == NULL) {
		RTWX_NOTE("firmware %s: not found under data/firmware/%s",
			RTWX_FIRMWARE_NAME, gDriverName);
		return NULL;
	}

	RTWX_LOG("firmware %s: %zu bytes (expected %d)", RTWX_FIRMWARE_NAME,
		firmware->datasize, RTWX_FIRMWARE_SIZE);
	return firmware;
}


//	#pragma mark - interrupts and RX


/*!	The first half of rtw89_pci_interrupt_handler() (pci.c:1000-1022): with
	MSI the vector is ours alone, so the interrupt is claimed and, while
	the interface runs, the device's interrupts are masked until the
	handler thread has run (rtwx_intr()). Called by glue.c in interrupt
	context: no locks, register writes only.
*/
int
rtwx_intr_check(device_t dev)
{
	struct rtwx_softc* sc = device_get_softc(dev);

	if (sc->sc_running && !sc->sc_gone)
		rtwx_pci_disable_intr(sc);
	return 1;
}


/*!	The handler thread, with Giant held: rtw89_pci_interrupt_threadfn() and
	the NAPI poll (rtwx_pci_interrupt()). Nothing is done once the
	interface has stopped.
*/
static int
rtwx_intr(void* arg)
{
	struct rtwx_softc* sc = arg;

	if (!sc->sc_running || sc->sc_gone)
		return 0;
	rtwx_pci_interrupt(sc);
	return 1;
}


/*!	Whether the 802.11 data frame \a wh of \a length bytes carries an
	unprotected EAPOL frame (LLC/SNAP with ether type 0x888e).
*/
static bool
rtwx_is_eapol(const struct ieee80211_frame* wh, int length)
{
	static const uint8_t kSnapEapol[8]
		= { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8e };

	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) != IEEE80211_FC0_TYPE_DATA
		|| (wh->i_fc[1] & IEEE80211_FC1_PROTECTED) != 0)
		return false;
	int header = ieee80211_get_hdrlen(wh);
	return length >= header + (int)sizeof(kSnapEapol)
		&& memcmp((const uint8_t*)wh + header, kSnapEapol,
			sizeof(kSnapEapol)) == 0;
}


/*!	Logs the handshake as it goes: EAPOL frames in clear (a few per
	association) and the port becoming valid, which net80211 does once
	the pairwise and group keys are installed.
*/
static void
rtwx_log_handshake(struct rtwx_softc* sc, bool received)
{
	if (sc->sc_eapol_logged >= RTWX_EAPOL_LOGGED)
		return;
	sc->sc_eapol_logged++;
	RTWX_NOTE("eapol: %s key frame", received ? "received" : "sent");
}


static void
rtwx_check_port(struct rtwx_softc* sc)
{
	struct ieee80211com* ic = &sc->sc_ic;

	if (!sc->sc_associated || sc->sc_port_valid
		|| (ic->ic_flags & IEEE80211_F_RSNON) == 0
		|| !ic->ic_bss->ni_port_valid)
		return;
	sc->sc_port_valid = true;
	RTWX_NOTE("rsn: handshake done, port valid (pairwise %s, software "
		"crypto)", ic->ic_bss->ni_rsncipher == IEEE80211_CIPHER_CCMP
			? "CCMP" : "TKIP");
}


static int
rtwx_hw_key_find(struct rtwx_softc* sc, const struct ieee80211_key* k)
{
	for (int i = 0; i < RTWX_HW_KEYS; i++) {
		if (sc->sc_hw_keys[i].key == k)
			return i;
	}
	return -1;
}


/*!	Forgets the keys in the hardware (the station left or the chip
	stopped); net80211's software state stays.
*/
static void
rtwx_hw_keys_reset(struct rtwx_softc* sc)
{
	memset(sc->sc_hw_keys, 0, sizeof(sc->sc_hw_keys));
	rtwx_sec_reset(sc);
}


/*!	ic_set_key: net80211's software state is always set up
	(ieee80211_set_key(), as mwx_set_key() also calls it), so a frame the
	hardware did not decrypt, or a cipher it is not given, still works. A
	CCMP pairwise or group key also goes to the security CAM, as
	rtw89_ops_set_key() with rtw89_cam_sec_key_add() (cam.c:465-535) does;
	TKIP and WEP stay in software (the 8852B has no hw_tkip_crypto), as do
	integrity group keys. Logged as handshake progress.
*/
static int
rtwx_set_key(struct ieee80211com* ic, struct ieee80211_node* ni,
	struct ieee80211_key* k)
{
	struct rtwx_softc* sc = ic->ic_softc;
	int error = ieee80211_set_key(ic, ni, k);
	int index = -1;

	if (error == 0 && rtwx_hw_crypto != 0 && sc->sc_associated
		&& k->k_cipher == IEEE80211_CIPHER_CCMP
		&& (k->k_flags & IEEE80211_KEY_IGTK) == 0) {
		int slot = rtwx_hw_key_find(sc, k);
		if (slot >= 0) {
			rtwx_sec_key_remove(sc, sc->sc_hw_keys[slot].index);
			sc->sc_hw_keys[slot].key = NULL;
		}
		slot = rtwx_hw_key_find(sc, NULL);
		if (slot >= 0) {
			index = rtwx_sec_key_install(sc, k->k_key, k->k_id,
				(k->k_flags & IEEE80211_KEY_GROUP) == 0);
			if (index >= 0) {
				sc->sc_hw_keys[slot].key = k;
				sc->sc_hw_keys[slot].index = index;
			}
		}
	}

	if (index >= 0) {
		RTWX_NOTE("key: %s key %u, CCMP, in the hardware (security CAM %d)",
			(k->k_flags & IEEE80211_KEY_GROUP) != 0 ? "group" : "pairwise",
			k->k_id, index);
	} else {
		RTWX_NOTE("key: %s key %u, cipher 0x%x, software crypto%s",
			(k->k_flags & IEEE80211_KEY_GROUP) != 0 ? "group" : "pairwise",
			k->k_id, k->k_cipher, error == 0 ? "" : " (failed)");
	}
	rtwx_check_port(sc);
	return error;
}


/*!	ic_delete_key: out of the hardware (rtw89_cam_sec_key_del()) while the
	chip runs, then out of net80211's software state.
*/
static void
rtwx_delete_key(struct ieee80211com* ic, struct ieee80211_node* ni,
	struct ieee80211_key* k)
{
	struct rtwx_softc* sc = ic->ic_softc;
	int slot = rtwx_hw_key_find(sc, k);

	if (slot >= 0) {
		if (sc->sc_running)
			rtwx_sec_key_remove(sc, sc->sc_hw_keys[slot].index);
		sc->sc_hw_keys[slot].key = NULL;
	}
	ieee80211_delete_key(ic, ni, k);
}


/*!	Hands a received 802.11 frame (without FCS) to net80211, with the
	signal in dBm (ic_max_rssi is 0) and the channel the radio was on.
	A frame the hardware decrypted is marked IEEE80211_RXI_HWDEC; net80211
	decrypts the others.
*/
static void rtwx_rx_flow_record(struct rtwx_softc* sc, int flow,
	const struct ieee80211_frame* wh);
static void rtwx_rx_predict_drop(struct rtwx_softc* sc,
	struct ieee80211_node* ni, const struct ieee80211_frame* wh);
static void rtwx_log_flows(struct rtwx_softc* sc, const char* prefix);


void
rtwx_rx_deliver(struct rtwx_softc* sc, struct mbuf* m, int rssi,
	uint8_t channel, bool hwDecrypted)
{
	struct ieee80211com* ic = &sc->sc_ic;
	struct ifnet* ifp = &ic->ic_if;
	struct ieee80211_rxinfo rxi;
	const struct ieee80211_frame* wh
		= mtod(m, const struct ieee80211_frame*);
	bool beacon = false;

	if ((wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK) == IEEE80211_FC0_TYPE_MGT) {
		uint8_t subtype = wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK;
		if (subtype == IEEE80211_FC0_SUBTYPE_BEACON
			|| subtype == IEEE80211_FC0_SUBTYPE_PROBE_RESP) {
			beacon = true;
			sc->sc_stats.beacons++;
			if (sc->sc_associated
				&& IEEE80211_ADDR_EQ(wh->i_addr3, sc->sc_vif.bssid))
				sc->sc_last_beacon = system_time();
			// a uint8_t channel is always within sc_scan_beacons
			if (sc->sc_scanning && sc->sc_scan_beacons[channel] < UINT16_MAX)
				sc->sc_scan_beacons[channel]++;
		}
	}
	if (sc->sc_associated && !beacon && !IEEE80211_IS_MULTICAST(wh->i_addr1)
		&& !IEEE80211_ADDR_EQ(wh->i_addr1, ic->ic_myaddr)) {
		// The promiscuous filter lets these through. mac80211 drops them
		// (ieee80211_accept_frame()); net80211 relies on the hardware's
		// address filter: a deauthentication of another station would end
		// our link, its data or BlockAckReq move our reorder window.
		// rtwx_rx_wifi() made sure that address 1 is in the frame.
		sc->sc_stats.rx_not_to_us++;
		m_freem(m);
		return;
	}
	uint8_t type = wh->i_fc[0] & IEEE80211_FC0_TYPE_MASK;
	if (type == IEEE80211_FC0_TYPE_CTL
		&& (wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_MASK)
			== IEEE80211_FC0_SUBTYPE_BAR) {
		sc->sc_stats.rx_bar++;
		if (m->m_len >= (int)sizeof(struct ieee80211_frame_min) + 4) {
			const uint8_t* bar = (const uint8_t*)wh
				+ sizeof(struct ieee80211_frame_min);
			RTWX_DPRINTF(2, "ba: BlockAckReq TID %u, SSN %u",
				le16dec(bar) >> 12, le16dec(bar + 2) >> 4);
		}
	} else if (type == IEEE80211_FC0_TYPE_DATA && sc->sc_associated) {
		if (IEEE80211_IS_MULTICAST(wh->i_addr1)) {
			// group traffic, not counted per TID
		} else if (ieee80211_has_qos(wh)) {
			// TIDs 8-15 (TSPEC) are not used without admission control
			uint8_t tid = ieee80211_get_qos(wh) & IEEE80211_QOS_TID;
			if (tid < nitems(sc->sc_stats.rx_tid)) {
				sc->sc_stats.rx_tid[tid]++;
				rtwx_rx_flow_record(sc, tid, wh);
			}
		} else {
			sc->sc_stats.rx_nonqos++;
			rtwx_rx_flow_record(sc, RTWX_RX_FLOW_NONQOS, wh);
		}
	}
	if (hwDecrypted)
		sc->sc_stats.rx_hwdec++;

	sc->sc_stats.frames++;
	RTWX_DPRINTF(3, "rx: frame fc 0x%02x%02x len %d on channel %u, %d dBm",
		wh->i_fc[0], wh->i_fc[1], m->m_pkthdr.len, channel, rssi);

	memset(&rxi, 0, sizeof(rxi));
	rxi.rxi_rssi = rssi;
	rxi.rxi_chan = channel;
	if (hwDecrypted)
		rxi.rxi_flags |= IEEE80211_RXI_HWDEC;

	if (rtwx_is_eapol(wh, m->m_len))
		rtwx_log_handshake(sc, true);

	struct ieee80211_node* ni = ieee80211_find_rxnode(ic, wh);
	if (type == IEEE80211_FC0_TYPE_DATA && sc->sc_associated
		&& IEEE80211_ADDR_EQ(wh->i_addr1, ic->ic_myaddr))
		rtwx_rx_predict_drop(sc, ni, wh);
	ieee80211_input(ifp, m, ni, &rxi);
	ieee80211_release_node(ic, ni);
	rtwx_check_port(sc);
}


//	#pragma mark - net80211


static const uint8_t kChannels2GHz[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13
};

/* UNII-1, -2A, -2C and -3; the 8852B TX power elements cover these */
static const uint8_t kChannels5GHz[] = {
	36, 40, 44, 48, 52, 56, 60, 64,
	100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
	149, 153, 157, 161, 165
};


/*!	The channels net80211 may use (rtw89's 2 GHz and 5 GHz bands without
	channel 14 and UNII-4), as mwx_preinit() sets them: the DFS channels
	52-144 are passive, every channel can do HT; on 5 GHz also HT 40 MHz,
	VHT and VHT 80 MHz. 40 MHz on 2 GHz is left out, as most OpenBSD
	drivers do: it crowds the band and few APs use it.
*/
static void
rtwx_setup_channels(struct rtwx_softc* sc)
{
	struct ieee80211com* ic = &sc->sc_ic;

	ic->ic_sup_rates[IEEE80211_MODE_11B] = ieee80211_std_rateset_11b;
	ic->ic_sup_rates[IEEE80211_MODE_11G] = ieee80211_std_rateset_11g;
	ic->ic_sup_rates[IEEE80211_MODE_11A] = ieee80211_std_rateset_11a;

	for (size_t i = 0; i < nitems(kChannels2GHz); i++) {
		uint8_t chan = kChannels2GHz[i];
		ic->ic_channels[chan].ic_freq
			= ieee80211_ieee2mhz(chan, IEEE80211_CHAN_2GHZ);
		ic->ic_channels[chan].ic_flags = IEEE80211_CHAN_CCK
			| IEEE80211_CHAN_OFDM | IEEE80211_CHAN_DYN | IEEE80211_CHAN_2GHZ
			| IEEE80211_CHAN_HT;
	}
	for (size_t i = 0; i < nitems(kChannels5GHz); i++) {
		uint8_t chan = kChannels5GHz[i];
		ic->ic_channels[chan].ic_freq
			= ieee80211_ieee2mhz(chan, IEEE80211_CHAN_5GHZ);
		ic->ic_channels[chan].ic_flags = IEEE80211_CHAN_A
			| IEEE80211_CHAN_HT | IEEE80211_CHAN_40MHZ | IEEE80211_CHAN_VHT;
		// every channel but 165 lies in an 80 MHz block
		if (chan != 165)
			ic->ic_channels[chan].ic_xflags |= IEEE80211_CHANX_80MHZ;
		if (chan >= 52 && chan <= 144)
			ic->ic_channels[chan].ic_flags |= IEEE80211_CHAN_PASSIVE;
	}
}


//	#pragma mark - health


static void rtwx_stop(struct ifnet* ifp);
static int rtwx_init(struct ifnet* ifp);
static void rtwx_update_rx_filter(struct rtwx_softc* sc);


/*!	Logs the counters since attach (at the stop, and every 30 s in RUN at
	debug level 1): the chip's, the RX data per TID, net80211's reorder
	and replay counters, the TX rings, the send queue and, while
	associated, the RX Block Ack agreements.
*/
static void
rtwx_log_stats(struct rtwx_softc* sc, const char* prefix, bool always)
{
	const struct rtwx_stats* stats = &sc->sc_stats;
	if (!always && rtwx_debug < 1)
		return;

	RTWX_NOTE("%s%" B_PRIu32 " interrupts, RXQ %" B_PRIu32 " RPQ %" B_PRIu32
		" buffers, %" B_PRIu32 " frames to net80211 (%" B_PRIu32 " beacons, %"
		B_PRIu32 " without signal), %" B_PRIu32 " PPDU status, %" B_PRIu32
		" ACK/CTS not passed on, errors CRC %" B_PRIu32 " ICV %" B_PRIu32
		", lost %" B_PRIu32 ", joined %" B_PRIu32 ", RDU %" B_PRIu32
		", halt C2H %" B_PRIu32 ", TX dropped %" B_PRIu32, prefix,
		stats->interrupts, stats->rxq_buffers, stats->rpq_buffers,
		stats->frames, stats->beacons, stats->no_signal, stats->ppdu_status,
		stats->ctl_short, stats->crc_errors, stats->icv_errors, stats->dropped,
		stats->split, stats->rdu, stats->halt_c2h, stats->tx_dropped);

	// the unhandled C2H types, the most frequent first
	char c2h[160];
	int c2hLength = 0;
	bool shown[RTWX_C2H_TYPES] = { false };
	c2h[0] = '\0';
	for (int n = 0; n < 4; n++) {
		int best = -1;
		for (uint32_t i = 0; i < stats->c2h_types; i++) {
			if (!shown[i] && (best < 0
					|| stats->c2h_type_count[i] > stats->c2h_type_count[best]))
				best = i;
		}
		if (best < 0)
			break;
		shown[best] = true;
		uint16_t type = stats->c2h_type[best];
		c2hLength += snprintf(c2h + c2hLength, sizeof(c2h) - c2hLength,
			"%scat %u class %u func %u: %" B_PRIu32, n == 0 ? "" : ", ",
			type >> 14, (type >> 8) & 0x3f, type & 0xff,
			stats->c2h_type_count[best]);
		if (c2hLength >= (int)sizeof(c2h))
			break;
	}
	RTWX_NOTE("%sC2H: %" B_PRIu32 ", %" B_PRIu32 " unhandled%s%s%s", prefix,
		stats->c2h, stats->c2h_unhandled, c2h[0] != '\0' ? " (" : "", c2h,
		c2h[0] != '\0' ? (stats->c2h_types > 4 || stats->c2h_type_other != 0
			? ", others)" : ")") : "");

	RTWX_NOTE("%srx: data to us per TID %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32
		" %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32 " %" B_PRIu32
		", non-QoS %" B_PRIu32 ", hw-decrypted %" B_PRIu32 ", BAR %" B_PRIu32
		", not to us %" B_PRIu32 ", no mbuf %" B_PRIu32 ", RXQ poll cap %"
		B_PRIu32, prefix, stats->rx_tid[0], stats->rx_tid[1], stats->rx_tid[2],
		stats->rx_tid[3], stats->rx_tid[4], stats->rx_tid[5], stats->rx_tid[6],
		stats->rx_tid[7], stats->rx_nonqos, stats->rx_hwdec, stats->rx_bar,
		stats->rx_not_to_us, stats->rx_nombuf, stats->rxq_poll_cap);

	struct ieee80211com* ic = &sc->sc_ic;
	const struct ieee80211_stats* is = &ic->ic_stats;
	RTWX_NOTE("%snet80211: duplicates %u, reorder: %u below the window (late "
		"or duplicate), %u duplicates inside, above %u, slide %u, jump %u, "
		"lost %u, gap timeouts %u; CCMP replays %u errors %u, decrypt failed "
		"%u, input errors %" B_PRIu64, prefix,
		is->is_rx_dup, is->is_ht_rx_frame_below_ba_winstart,
		is->is_ht_rx_ba_no_buf, is->is_ht_rx_frame_above_ba_winend,
		is->is_ht_rx_ba_window_slide, is->is_ht_rx_ba_window_jump,
		is->is_ht_rx_ba_frame_lost, is->is_ht_rx_ba_window_gap_timeout,
		is->is_ccmp_replays, is->is_ccmp_dec_errs, is->is_rx_wepfail,
		(uint64)if_get_counter_default(&ic->ic_if, IFCOUNTER_IERRORS));

	rtwx_tx_log_rings(sc, prefix);
	rtwx_cfo_log(sc, prefix);
	struct ifnet* ifp = &ic->ic_if;
	RTWX_NOTE("%ssend queue: %d frames%s, stopped %" B_PRIu32 " times "
		"(%" B_PRId64 " ms in all, longest %" B_PRId64 " ms), %" B_PRIu64
		" refused (ENOBUFS); BE at most %" B_PRIu32 " in flight", prefix,
		ifp->if_snd.ifq_len, ifq_is_oactive(&ifp->if_snd) ? " (stopped)" : "",
		stats->tx_oactive, sc->sc_tx_stop_total / 1000,
		sc->sc_tx_stop_max / 1000,
		(uint64)if_get_counter_default(ifp, IFCOUNTER_OQDROPS),
		sc->sc_tx_be_max_in_flight);
	static const char* const kRaModes[] = { "legacy", "HT", "VHT", "HE" };
	if (sc->sc_ra_reports != 0) {
		RTWX_NOTE("%stx rate (firmware report %" B_PRIu32 "): %s rate 0x%02x "
			"(HT MCS %u / VHT NSS %u MCS %u), bw %u, gi/ltf %u", prefix,
			sc->sc_ra_reports, kRaModes[sc->sc_ra_mode & 3], sc->sc_ra_rate,
			sc->sc_ra_rate & 0x1f, (sc->sc_ra_rate >> 4) + 1,
			sc->sc_ra_rate & 0xf, sc->sc_ra_bw, sc->sc_ra_giltf);
	}

	if (sc->sc_associated && ic->ic_bss != NULL) {
		char line[256];
		int length = 0;
		for (int tid = 0; tid < IEEE80211_NUM_TID; tid++) {
			const struct ieee80211_rx_ba* ba = &ic->ic_bss->ni_rx_ba[tid];
			if (ba->ba_state == IEEE80211_BA_INIT)
				continue;
			length += snprintf(line + length, sizeof(line) - length,
				"%sTID %d %s start %u size %u buffered %d",
				length == 0 ? "" : "; ", tid,
				ba->ba_state == IEEE80211_BA_AGREED ? "agreed" : "requested",
				ba->ba_winstart, ba->ba_winsize, ba->ba_gapwait);
			if (length >= (int)sizeof(line))
				break;
		}
		RTWX_NOTE("%sba: %s", prefix, length != 0 ? line : "no RX agreement");
	}
	rtwx_log_flows(sc, prefix);
}


/*!	A one-shot picture of the data path for a stalled RX flow: ring
	indexes, the frames waiting for a PPDU status, and every counter.
*/
static void
rtwx_log_snapshot(struct rtwx_softc* sc)
{
	rtwx_pci_log_rings(sc, "snapshot: ");
	RTWX_NOTE("snapshot: RX pending %" B_PRIu32 "%s", sc->sc_pending_count,
		sc->sc_rx_joining ? ", a frame being joined" : "");
	rtwx_log_stats(sc, "snapshot: ", true);
}


static const char*
rtwx_flow_name(int flow, char* buffer, size_t size)
{
	if (flow == RTWX_RX_FLOW_NONQOS)
		return "non-QoS";
	snprintf(buffer, size, "TID %d", flow);
	return buffer;
}


static uint32_t
rtwx_flow_frames(struct rtwx_softc* sc, int flow)
{
	return flow == RTWX_RX_FLOW_NONQOS
		? sc->sc_stats.rx_nonqos : sc->sc_stats.rx_tid[flow];
}


/*!	Records the sequence number of a data frame to us in its flow's
	history.
*/
static void
rtwx_rx_flow_record(struct rtwx_softc* sc, int flow,
	const struct ieee80211_frame* wh)
{
	uint16_t seq = le16dec(wh->i_seq) >> IEEE80211_SEQ_SEQ_SHIFT;
	if ((wh->i_fc[1] & IEEE80211_FC1_RETRY) != 0)
		seq |= RTWX_SEQ_RETRY;
	sc->sc_rx_flow[flow].seq[sc->sc_rx_flow[flow].seq_count++
		% RTWX_SEQ_HISTORY] = seq;
}


/* SEQ_LT() of ieee80211_priv.h, which drivers do not include */
#define RTWX_SEQ_LT(a, b) \
	((((uint16_t)(a) - (uint16_t)(b)) & 0xfff) > 2048)


/*!	Which of net80211's discards this data frame to us is about to meet,
	read from net80211's state before the frame is handed on. With a Block
	Ack agreement, ieee80211_input_ba() drops a sequence number below the
	window (with no recovery), one whose reorder slot is already filled,
	and one more than a window above it while fewer than
	IEEE80211_BA_MAX_WINMISS consecutive ones were seen; without one, the
	duplicate check of ieee80211_inputm() drops a retry of the last
	sequence number. Counted per flow; a run of RTWX_DROP_RUN or more is
	logged, at most every RTWX_DROP_LOG_INTERVAL.
*/
static void
rtwx_rx_predict_drop(struct rtwx_softc* sc, struct ieee80211_node* ni,
	const struct ieee80211_frame* wh)
{
	struct ieee80211com* ic = &sc->sc_ic;
	if (ic->ic_state != IEEE80211_S_RUN || ni == NULL)
		return;

	bool qos = ieee80211_has_qos(wh);
	int flow = RTWX_RX_FLOW_NONQOS;
	uint16_t qosField = 0;
	if (qos) {
		qosField = ieee80211_get_qos(wh);
		flow = qosField & IEEE80211_QOS_TID;
		if (flow >= RTWX_RX_FLOW_NONQOS)
			return;
	}
	uint16_t sn = le16dec(wh->i_seq) >> IEEE80211_SEQ_SEQ_SHIFT;
	bool retry = (wh->i_fc[1] & IEEE80211_FC1_RETRY) != 0;
	bool nodata = (wh->i_fc[0] & IEEE80211_FC0_SUBTYPE_NODATA) != 0;
	uint16_t policy = qosField & IEEE80211_QOS_ACK_POLICY_MASK;
	const struct ieee80211_rx_ba* ba = qos ? &ni->ni_rx_ba[flow] : NULL;
	const char* why = NULL;
	struct rtwx_rx_flow* f = &sc->sc_rx_flow[flow];

	if (ba != NULL && !nodata && ba->ba_state == IEEE80211_BA_AGREED
		&& (policy == IEEE80211_QOS_ACK_POLICY_BA
			|| policy == IEEE80211_QOS_ACK_POLICY_NORMAL)) {
		if (RTWX_SEQ_LT(sn, ba->ba_winstart)) {
			f->below++;
			why = "below the Block Ack window";
		} else if (RTWX_SEQ_LT(ba->ba_winend, sn)) {
			if (((sn - ba->ba_winend) & 0xfff) > ba->ba_winsize
				&& ba->ba_winmiss < IEEE80211_BA_MAX_WINMISS) {
				f->above++;
				why = "far above the Block Ack window";
			}
		} else if (ba->ba_buf != NULL) {
			int index = (ba->ba_head + ((sn - ba->ba_winstart) & 0xfff))
				% IEEE80211_BA_MAX_WINSZ;
			if (ba->ba_buf[index].m != NULL) {
				f->inside++;
				why = "a duplicate inside the Block Ack window";
			}
		}
	} else if (retry && sn == (qos ? ni->ni_qos_rxseqs[flow] : ni->ni_rxseq)) {
		f->dup++;
		why = "a duplicate (retry of the last sequence number)";
	}

	if (why == NULL) {
		if (f->run > 0) {
			static const uint32_t kLimits[] = { 1, 7, 15, 31, 63 };
			int bucket = 0;
			while (bucket < 5 && f->run > kLimits[bucket])
				bucket++;
			f->run_length[bucket]++;
			f->runs++;
			if (f->run_hole)
				f->runs_hole++;
		}
		if (f->run >= RTWX_DROP_RUN) {
			char name[16];
			RTWX_NOTE("rx drop: %s: a frame passes again after %" B_PRIu32
				" dropped in a row (seq %u)",
				rtwx_flow_name(flow, name, sizeof(name)), f->run, sn);
		}
		f->run = 0;
		return;
	}

	if (f->run++ == 0)
		f->run_hole = ba != NULL && ba->ba_gapwait > 0;
	bigtime_t now = system_time();
	if (f->run >= RTWX_DROP_RUN
		&& now - f->logged >= RTWX_DROP_LOG_INTERVAL) {
		f->logged = now;
		char name[16];
		RTWX_NOTE("rx drop: %s: %" B_PRIu32 " frames in a row dropped by "
			"net80211, this one %s: seq %u%s; window %u-%u (size %u, %d "
			"buffered), net80211 last seq %u",
			rtwx_flow_name(flow, name, sizeof(name)), f->run, why, sn,
			retry ? " (retry)" : "",
			ba != NULL ? ba->ba_winstart : 0, ba != NULL ? ba->ba_winend : 0,
			ba != NULL ? ba->ba_winsize : 0, ba != NULL ? ba->ba_gapwait : 0,
			qos ? ni->ni_qos_rxseqs[flow] : ni->ni_rxseq);
	}
}


/*!	Logs each flow that saw data: frames, the last sequence numbers (oldest
	first, "r" for a retry), the sequence number net80211 last recorded
	for its duplicate check, and the TID's Block Ack window.
*/
static void
rtwx_log_flows(struct rtwx_softc* sc, const char* prefix)
{
	struct ieee80211com* ic = &sc->sc_ic;
	struct ieee80211_node* ni = sc->sc_associated ? ic->ic_bss : NULL;

	for (int flow = 0; flow < RTWX_RX_FLOWS; flow++) {
		uint32_t count = sc->sc_rx_flow[flow].seq_count;
		if (rtwx_flow_frames(sc, flow) == 0 && count == 0)
			continue;
		char seqs[96];
		int length = 0;
		seqs[0] = '\0';
		uint32_t n = min_c(count, (uint32_t)RTWX_SEQ_HISTORY);
		for (uint32_t i = count - n; i < count; i++) {
			uint16_t seq = sc->sc_rx_flow[flow].seq[i % RTWX_SEQ_HISTORY];
			length += snprintf(seqs + length, sizeof(seqs) - length, " %u%s",
				seq & 0xfff, (seq & RTWX_SEQ_RETRY) != 0 ? "r" : "");
			if (length >= (int)sizeof(seqs))
				break;
		}
		char name[16];
		char ba[96];
		ba[0] = '\0';
		int last = -1;
		if (ni != NULL) {
			last = flow == RTWX_RX_FLOW_NONQOS
				? ni->ni_rxseq : ni->ni_qos_rxseqs[flow];
			if (flow < RTWX_RX_FLOW_NONQOS
				&& ni->ni_rx_ba[flow].ba_state != IEEE80211_BA_INIT) {
				const struct ieee80211_rx_ba* rxba = &ni->ni_rx_ba[flow];
				snprintf(ba, sizeof(ba), "; BA %s, window %u-%u (size %u), "
					"%d buffered", rxba->ba_state == IEEE80211_BA_AGREED
						? "agreed" : "requested", rxba->ba_winstart,
					rxba->ba_winend, rxba->ba_winsize, rxba->ba_gapwait);
			}
		}
		RTWX_NOTE("%s%s: %" B_PRIu32 " frames, last seq%s; net80211 last seq "
			"%d%s; net80211 drops: %" B_PRIu32 " below the window, %" B_PRIu32
			" duplicates inside, %" B_PRIu32 " far above, %" B_PRIu32
			" retries of the last seq", prefix,
			rtwx_flow_name(flow, name, sizeof(name)),
			rtwx_flow_frames(sc, flow), seqs[0] != '\0' ? seqs : " -", last,
			ba, sc->sc_rx_flow[flow].below, sc->sc_rx_flow[flow].inside,
			sc->sc_rx_flow[flow].above, sc->sc_rx_flow[flow].dup);
		const struct rtwx_rx_flow* f = &sc->sc_rx_flow[flow];
		if (f->runs != 0) {
			RTWX_NOTE("%s%s: %" B_PRIu32 " runs of drops, %" B_PRIu32 " begun "
				"with a hole in the window; lengths 1: %" B_PRIu32 ", 2-7: %"
				B_PRIu32 ", 8-15: %" B_PRIu32 ", 16-31: %" B_PRIu32 ", 32-63: %"
				B_PRIu32 ", 64+: %" B_PRIu32, prefix,
				rtwx_flow_name(flow, name, sizeof(name)), f->runs,
				f->runs_hole, f->run_length[0], f->run_length[1],
				f->run_length[2], f->run_length[3], f->run_length[4],
				f->run_length[5]);
		}
	}
}


/*!	The RX stall check, once per health check in RUN, for every flow (TIDs
	0-7, non-QoS): when its data frames to us fall from at least
	RTWX_STALL_MIN_FRAMES in one window of RTWX_STALL_TICKS checks to under
	a twentieth of that in the next, while the BSS's beacons still arrive,
	it is logged, once until the flow is back, with one snapshot.
*/
static void
rtwx_check_rx_stall(struct rtwx_softc* sc)
{
	const uint32_t samples = 2 * RTWX_STALL_TICKS + 1;
	uint32_t now = sc->sc_stall_samples % samples;
	for (int flow = 0; flow < RTWX_RX_FLOWS; flow++)
		sc->sc_stall_rx[flow][now] = rtwx_flow_frames(sc, flow);
	sc->sc_stall_beacons[now] = sc->sc_stats.beacons;
	if (++sc->sc_stall_samples < samples)
		return;

	// with 2 * RTWX_STALL_TICKS + 1 samples, now + 1 is the oldest
	uint32_t middle = (now + samples - RTWX_STALL_TICKS) % samples;
	uint32_t oldest = (now + 1) % samples;
	uint32_t beacons = sc->sc_stall_beacons[now]
		- sc->sc_stall_beacons[middle];
	bool snapshot = false;

	for (int flow = 0; flow < RTWX_RX_FLOWS; flow++) {
		const uint32_t* rx = sc->sc_stall_rx[flow];
		uint32_t recent = rx[now] - rx[middle];
		uint32_t before = rx[middle] - rx[oldest];
		uint32_t bit = 1u << flow;

		if (recent >= RTWX_STALL_MIN_FRAMES) {
			sc->sc_stall_reported &= ~bit;
			continue;
		}
		if ((sc->sc_stall_reported & bit) != 0
			|| before < RTWX_STALL_MIN_FRAMES || recent * 20 >= before
			|| beacons == 0)
			continue;

		sc->sc_stall_reported |= bit;
		char name[16];
		RTWX_NOTE("rx flow: %s data to us fell from %" B_PRIu32 " to %"
			B_PRIu32 " frames per %u s with the link up (%" B_PRIu32
			" beacons): a transfer ended or stalled",
			rtwx_flow_name(flow, name, sizeof(name)), before, recent,
			RTWX_STALL_TICKS * RTWX_TRACK_PERIOD_MS / 1000, beacons);
		snapshot = true;
	}
	if (snapshot)
		rtwx_log_snapshot(sc);
}


/* the waits before consecutive restarts, in seconds; the last repeats */
static const uint32_t kRestartDelays[] = { 1, 5, 30, 120, 300 };


/*!	Asks for the chip to be restarted (a down and an up, from a task), for
	a firmware error or a stuck TX ring; net80211 then scans and joins
	again. rtw89's SER recovers a halted firmware in place (L1/L2); that
	is not ported. Restarts back off (kRestartDelays) while they follow
	each other within RTWX_RESTART_SETTLED, and never stop while the
	interface is up: a restart that fails asks for the next one. One
	request is pending at a time; none is taken while the interface is down
	or the device gone, and rtwx_stop() drops a pending one. Called with
	Giant held (the interrupt thread, the tasks).
*/
void
rtwx_restart_request(struct rtwx_softc* sc, const char* reason)
{
	if ((sc->sc_ic.ic_if.if_flags & IFF_UP) == 0 || sc->sc_gone)
		return;
	if (sc->sc_restart_reason != NULL)
		return;
	sc->sc_restart_reason = reason;

	if (sc->sc_last_restart == 0
		|| system_time() - sc->sc_last_restart >= RTWX_RESTART_SETTLED)
		sc->sc_restart_attempt = 0;
	uint32_t index = min_c(sc->sc_restart_attempt,
		(uint32_t)nitems(kRestartDelays) - 1);
	RTWX_NOTE("ser: %s; restarting the chip in %" B_PRIu32 " s (attempt %"
		B_PRIu32 ")", reason, kRestartDelays[index],
		sc->sc_restart_attempt + 1);
	timeout_add_msec(&sc->sc_restart_to, kRestartDelays[index] * 1000);
}


static void
rtwx_restart_timeout(void* arg)
{
	struct rtwx_softc* sc = arg;
	task_add(systq, &sc->sc_restart_task);
}


/*!	The restart, with Giant held like if_ioctl, init and stop, so it never
	runs at the same time as they do. Nothing happens if the interface was
	taken down meanwhile.
*/
static void
rtwx_restart_task(void* arg)
{
	struct rtwx_softc* sc = arg;
	struct ifnet* ifp = &sc->sc_ic.ic_if;
	const char* reason = sc->sc_restart_reason;

	if (reason == NULL)
		return;
	sc->sc_restart_reason = NULL;
	if ((ifp->if_flags & IFF_UP) == 0 || sc->sc_gone) {
		RTWX_NOTE("ser: %s: the interface is down, no restart", reason);
		sc->sc_restart_attempt = 0;
		return;
	}

	sc->sc_last_restart = system_time();
	sc->sc_restart_attempt++;
	RTWX_NOTE("ser: %s, restarting the chip (attempt %" B_PRIu32 ")", reason,
		sc->sc_restart_attempt);
	rtwx_stop(ifp);
	int error = rtwx_init(ifp);
	if (error != 0) {
		RTWX_NOTE("ser: restart failed: %s", strerror(error));
		rtwx_restart_request(sc, "restart failed");
		return;
	}
	RTWX_NOTE("ser: restart done; net80211 scans and joins again");
}


/*!	The health check of rtw89's track work (rtw89_track_work(), every
	2 s): the thermal meter (rtw8852b_rfk_track() only tracks DPK, which
	is not ported), the TX rings, the BSS's beacons (as iwx_rx_bmiss():
	after ic_bmissthres missed beacons, a directed probe request, and
	net80211 scans again if it goes unanswered), the RX stall check, and
	the counters every 30 s in RUN.
*/
static void
rtwx_track_task(void* arg)
{
	struct rtwx_softc* sc = arg;
	struct ieee80211com* ic = &sc->sc_ic;
	struct ifnet* ifp = &ic->ic_if;

	if ((ifp->if_flags & IFF_RUNNING) == 0 || !sc->sc_running)
		return;
	sc->sc_track_ticks++;

	rtwx_rf_read_thermal(sc);
	rtwx_cfo_track(sc, sc->sc_associated && ic->ic_state == IEEE80211_S_RUN);

	int stuck = rtwx_tx_check_stuck(sc);
	if (stuck >= 0) {
		rtwx_restart_request(sc, "TX stuck");
		return;
	}

	if (sc->sc_associated && ic->ic_state == IEEE80211_S_RUN
		&& ic->ic_bss->ni_intval != 0) {
		bigtime_t interval = (bigtime_t)ic->ic_bss->ni_intval * 1024;
		int missed = (system_time() - sc->sc_last_beacon) / interval;
		if (missed > ic->ic_bmissthres && ic->ic_mgt_timer == 0) {
			RTWX_NOTE("bmiss: no beacon from %s for %d beacon intervals; "
				"probing it", ether_sprintf(ic->ic_bss->ni_bssid), missed);
			sc->sc_last_beacon = system_time();
			IEEE80211_SEND_MGMT(ic, ic->ic_bss,
				IEEE80211_FC0_SUBTYPE_PROBE_REQ, 0);
		}
	}

	if (sc->sc_associated && ic->ic_state == IEEE80211_S_RUN) {
		rtwx_check_rx_stall(sc);
		if (sc->sc_track_ticks % RTWX_STATS_TICKS == 0)
			rtwx_log_stats(sc, "stats: ", false);
	} else {
		sc->sc_stall_samples = 0;
		sc->sc_stall_reported = 0;
	}
}


static void
rtwx_track_timeout(void* arg)
{
	struct rtwx_softc* sc = arg;

	if (!sc->sc_running)
		return;
	task_add(systq, &sc->sc_track_task);
	timeout_add_msec(&sc->sc_track_to, RTWX_TRACK_PERIOD_MS);
}


/*!	if_init: the chip is started and net80211 begins to scan. */
static int
rtwx_init(struct ifnet* ifp)
{
	struct rtwx_softc* sc = ifp->if_softc;
	struct ieee80211com* ic = &sc->sc_ic;

	if (sc->sc_gone)
		return ENXIO;

	RTWX_NOTE("up: begin");
	bigtime_t start = system_time();
	rtwx_bringup = true;
	const char* failure = rtwx_init_hw(sc);
	rtwx_bringup = false;
	if (failure != NULL) {
		RTWX_NOTE("up: failed at %s", failure);
		rtwx_stop_chip(sc);
		return EIO;
	}

	RTWX_NOTE("up: done, %" B_PRId64 " ms, MAC %s",
		rtwx_elapsed_ms(start), ether_sprintf(ic->ic_myaddr));
	sc->sc_started_once = true;
	ifp->if_flags |= IFF_RUNNING;
	ifq_clr_oactive(&ifp->if_snd);
	sc->sc_tx_stop_since = 0;
	sc->sc_track_ticks = 0;
	timeout_add_msec(&sc->sc_track_to, RTWX_TRACK_PERIOD_MS);
	// the CMAC init wrote the default filter; apply the interface's flags
	sc->sc_rx_filter = DEFAULT_AX_RX_FLTR;
	rtwx_update_rx_filter(sc);

	// As mwx_init(), iwm_init() and iwx_init(): ieee80211_begin_scan()
	// sets the mode, which points ic_bss->ni_chan at a channel, before it
	// asks for SCAN. ieee80211_new_state(SCAN) from INIT does not: the
	// SCAN case of ieee80211_newstate() reads ic_bss->ni_chan (through
	// ieee80211_node_abg_mode()) before it begins the scan, and after
	// attach that is IEEE80211_CHAN_ANYC, NULL.
	ieee80211_begin_scan(ifp);
	return 0;
}


/*!	if_stop: net80211 back to INIT, then the chip stopped and powered off.
	Safe to call when the chip is not up.
*/
static void
rtwx_stop(struct ifnet* ifp)
{
	struct rtwx_softc* sc = ifp->if_softc;
	struct ieee80211com* ic = &sc->sc_ic;
	bool wasUp = sc->sc_chip_up;

	task_del(systq, &sc->sc_newstate_task);
	timeout_del(&sc->sc_scan_to);
	timeout_del(&sc->sc_track_to);
	task_del(systq, &sc->sc_track_task);
	// a pending restart would restart the interface after a later up; a
	// restart task already queued finds no reason and returns
	timeout_del(&sc->sc_restart_to);
	sc->sc_restart_reason = NULL;
	sc->sc_scanning = false;
	sc->sc_joined = sc->sc_associated = false;
	rtwx_ba_reset(sc);
	sc->sc_ampdu_refused = 0;
	rtwx_hw_keys_reset(sc);

	ifp->if_timer = 0;
	ifp->if_flags &= ~IFF_RUNNING;
	ifq_clr_oactive(&ifp->if_snd);
	sc->sc_tx_stop_since = 0;
	ifq_purge(&ifp->if_snd);

	sc->sc_newstate(ic, IEEE80211_S_INIT, -1);
	sc->sc_ns_state = IEEE80211_S_INIT;

	if (wasUp) {
		RTWX_NOTE("down: begin");
		status_t status = rtwx_stop_chip(sc);
		char prefix[64];
		snprintf(prefix, sizeof(prefix), "down: %s; ", strerror(status));
		rtwx_log_stats(sc, prefix, true);
	}
}


/*!	Whether a data frame can be queued: room on BE, where net80211's
	non-QoS data frames go, and on VO, where EAPOL frames go.
*/
static bool
rtwx_tx_data_available(struct rtwx_softc* sc)
{
	return rtwx_tx_ring_available(sc, 0) && rtwx_pci_tx_bd_available(sc, 0)
		&& rtwx_tx_ring_available(sc, 3) && rtwx_pci_tx_bd_available(sc, 3);
}


/*!	if_start, as mwx_start(): management frames first (also before
	association), then, in RUN, data frames encapsulated by net80211.
	Protected frames are encrypted in software (ieee80211_encrypt()), as
	no key is given to the hardware. When the data rings are full the
	queue is marked active (oactive) until release reports free slots
	(rtwx_tx_resume()).
*/
static void
rtwx_start(struct ifnet* ifp)
{
	struct rtwx_softc* sc = ifp->if_softc;
	struct ieee80211com* ic = &sc->sc_ic;

	if ((ifp->if_flags & IFF_RUNNING) == 0 || ifq_is_oactive(&ifp->if_snd))
		return;

	for (;;) {
		struct ieee80211_node* ni = NULL;
		bool eapol = false;
		struct mbuf* m = mq_dequeue(&ic->ic_mgtq);
		if (m != NULL) {
			ni = (struct ieee80211_node*)m->m_pkthdr.ph_cookie;
		} else {
			if (ic->ic_state != IEEE80211_S_RUN
				|| (ic->ic_xflags & IEEE80211_F_TX_MGMT_ONLY) != 0)
				break;
			if (!rtwx_tx_data_available(sc)) {
				sc->sc_stats.tx_oactive++;
				if (sc->sc_tx_stop_since == 0)
					sc->sc_tx_stop_since = system_time();
				ifq_set_oactive(&ifp->if_snd);
				break;
			}
			m = ifq_dequeue(&ifp->if_snd);
			if (m == NULL)
				break;
			if (m->m_len < (int)sizeof(struct ether_header)
				&& (m = m_pullup(m, sizeof(struct ether_header))) == NULL) {
				ifp->if_oerrors++;
				continue;
			}
			eapol = mtod(m, struct ether_header*)->ether_type
				== htons(ETHERTYPE_EAPOL);
			if ((m = ieee80211_encap(ifp, m, &ni)) == NULL) {
				ifp->if_oerrors++;
				continue;
			}
		}

		const struct ieee80211_frame* wh
			= mtod(m, const struct ieee80211_frame*);
		struct rtwx_tx_sec sec;
		const struct rtwx_tx_sec* secp = NULL;
		if ((wh->i_fc[1] & IEEE80211_FC1_PROTECTED) != 0) {
			struct ieee80211_key* k = ieee80211_get_txkey(ic, wh, ni);
			int slot = rtwx_hw_key_find(sc, k);
			if (slot >= 0) {
				// the CCMP header ieee80211_ccmp_encrypt() would write;
				// the hardware encrypts and adds the MIC
				uint64_t pn = ++k->k_tsc;
				sec.cam_index = sc->sc_hw_keys[slot].index;
				sec.iv[0] = pn;
				sec.iv[1] = pn >> 8;
				sec.iv[2] = 0;
				sec.iv[3] = k->k_id << 6 | IEEE80211_WEP_EXTIV;
				sec.iv[4] = pn >> 16;
				sec.iv[5] = pn >> 24;
				sec.iv[6] = pn >> 32;
				sec.iv[7] = pn >> 40;
				secp = &sec;
			} else if ((m = ieee80211_encrypt(ic, m, k)) == NULL) {
				ieee80211_release_node(ic, ni);
				ifp->if_oerrors++;
				continue;
			}
		}

		if (eapol)
			rtwx_log_handshake(sc, false);
		int error = rtwx_tx_frame(sc, m, eapol, secp);
		ieee80211_release_node(ic, ni);
		if (error != 0) {
			sc->sc_stats.tx_dropped++;
			ifp->if_oerrors++;
			continue;
		}
		if ((ifp->if_flags & IFF_UP) != 0)
			ifp->if_timer = 1;
	}
}


/*!	Called after release reports freed TX slots: sends what waited. */
void
rtwx_tx_resume(struct rtwx_softc* sc)
{
	struct ifnet* ifp = &sc->sc_ic.ic_if;

	if (!ifq_is_oactive(&ifp->if_snd) || !rtwx_tx_data_available(sc))
		return;
	if (sc->sc_tx_stop_since != 0) {
		bigtime_t stopped = system_time() - sc->sc_tx_stop_since;
		sc->sc_tx_stop_total += stopped;
		if (stopped > sc->sc_tx_stop_max)
			sc->sc_tx_stop_max = stopped;
		sc->sc_tx_stop_since = 0;
	}
	ifq_clr_oactive(&ifp->if_snd);
	rtwx_start(ifp);
}


static void
rtwx_watchdog(struct ifnet* ifp)
{
	ifp->if_timer = 0;
	ieee80211_watchdog(ifp);
}


static int
rtwx_ioctl(struct ifnet* ifp, u_long command, caddr_t data)
{
	struct rtwx_softc* sc = ifp->if_softc;
	int error = 0;
	int s = splnet();

	switch (command) {
		case SIOCSIFADDR:
			ifp->if_flags |= IFF_UP;
			// fall through
		case SIOCSIFFLAGS:
			// only the UP/RUNNING transition starts or stops the chip; a
			// change of IFF_PROMISC or IFF_ALLMULTI while running only
			// updates the RX filter
			if ((ifp->if_flags & IFF_UP) != 0) {
				if ((ifp->if_flags & IFF_RUNNING) == 0) {
					rtwx_stop(ifp);
					error = rtwx_init(ifp);
				} else
					rtwx_update_rx_filter(sc);
			} else if ((ifp->if_flags & IFF_RUNNING) != 0)
				rtwx_stop(ifp);
			break;
		default:
			error = ieee80211_ioctl(ifp, command, data);
			break;
	}

	if (error == ENETRESET) {
		error = 0;
		if ((ifp->if_flags & (IFF_UP | IFF_RUNNING))
				== (IFF_UP | IFF_RUNNING)) {
			rtwx_stop(ifp);
			error = rtwx_init(ifp);
		}
	}
	splx(s);
	return error;
}


static int
rtwx_media_change(struct ifnet* ifp)
{
	int error = ieee80211_media_change(ifp);
	if (error != ENETRESET)
		return error;

	if ((ifp->if_flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING)) {
		rtwx_stop(ifp);
		error = rtwx_init(ifp);
	}
	return error;
}


/*!	ic_newstate: as in mwx_newstate(), the transition is done in a task,
	where waiting for the chip is allowed.
*/
static int
rtwx_newstate(struct ieee80211com* ic, enum ieee80211_state nstate, int arg)
{
	struct rtwx_softc* sc = ic->ic_softc;

	sc->sc_ns_state = nstate;
	sc->sc_ns_arg = arg;
	task_add(systq, &sc->sc_newstate_task);
	return 0;
}


//	#pragma mark - scan


/*!	The dwell time on a scan channel: beacons come every 102.4 ms, so this
	sees at least one of every AP that sends them, plus the channel switch.
*/
#define RTWX_SCAN_DWELL_MS			200

/*!	Scan passes summarized at the default log level: the first ones, then
	every RTWX_SCAN_SUMMARY_EVERY-th (net80211 scans again and again while
	it is not associated).
*/
#define RTWX_SCAN_SUMMARY_FIRST		5
#define RTWX_SCAN_SUMMARY_EVERY		20


/*!	The width and center of the channel to use with the BSS \a ni, as
	mac80211 derives the chandef from the BSS's HT and VHT operation
	before authenticating (and iwx_phy_ctxt_task() does in OpenBSD):
	80 MHz if both support VHT 80 MHz there, 40 MHz in the direction of
	the HT secondary channel offset if both support HT 40 MHz, else
	20 MHz.
*/
static void
rtwx_bss_chan(struct rtwx_softc* sc, struct ieee80211_node* ni,
	uint8_t* _center, uint8_t* _width)
{
	struct ieee80211com* ic = &sc->sc_ic;
	struct ieee80211_channel* c = ni->ni_chan;
	uint8_t primary = ieee80211_chan2ieee(ic, c);

	*_center = primary;
	*_width = RTW89_CHANNEL_WIDTH_20;
	if (IEEE80211_IS_CHAN_5GHZ(c) && (ic->ic_flags & IEEE80211_F_VHTON) != 0
		&& IEEE80211_CHAN_80MHZ_ALLOWED(c)
		&& ieee80211_node_supports_vht_chan80(ni)) {
		// the 80 MHz blocks 36-48 ... 132-144 and 149-161
		uint8_t base = primary >= 149 ? 149 : 36;
		*_center = base + (primary - base) / 16 * 16 + 6;
		*_width = RTW89_CHANNEL_WIDTH_80;
		return;
	}
	if ((ic->ic_flags & IEEE80211_F_HTON) != 0
		&& IEEE80211_CHAN_40MHZ_ALLOWED(c)
		&& ieee80211_node_supports_ht_chan40(ni)) {
		uint8_t sco = ni->ni_htop0 & IEEE80211_HTOP0_SCO_MASK;
		if (sco == IEEE80211_HTOP0_SCO_SCA) {
			*_center = primary + 2;
			*_width = RTW89_CHANNEL_WIDTH_40;
		} else if (sco == IEEE80211_HTOP0_SCO_SCB) {
			*_center = primary - 2;
			*_width = RTW89_CHANNEL_WIDTH_40;
		}
	}
}


/*!	Puts the radio on the net80211 channel \a c, at 20 MHz, or with \a ni
	on the BSS's channel and width (rtwx_bss_chan()); nothing to do if it
	is there already. Returns B_BAD_VALUE for no channel.
*/
static status_t
rtwx_set_ic_channel(struct rtwx_softc* sc, struct ieee80211_channel* c,
	struct ieee80211_node* ni)
{
	struct ieee80211com* ic = &sc->sc_ic;

	if (c == NULL || c == IEEE80211_CHAN_ANYC || c->ic_flags == 0)
		return B_BAD_VALUE;
	u_int number = ieee80211_chan2ieee(ic, c);
	if (number == 0 || number > IEEE80211_CHAN_MAX)
		return B_BAD_VALUE;

	uint8_t band = IEEE80211_IS_CHAN_2GHZ(c) ? RTW89_BAND_2G : RTW89_BAND_5G;
	uint8_t center = number;
	uint8_t width = RTW89_CHANNEL_WIDTH_20;
	if (ni != NULL)
		rtwx_bss_chan(sc, ni, &center, &width);
	if (sc->sc_chan.channel == center && sc->sc_chan.primary_channel == number
		&& sc->sc_chan.band_type == band && sc->sc_chan.band_width == width)
		return B_OK;

	struct rtwx_chan chan;
	uint32_t lck = 0;
	rtwx_chan_create(&chan, center, number, band, width);
	status_t status = rtwx_set_channel(sc, &chan, &lck);
	if ((lck & BIT(3)) != 0)
		RTWX_DPRINTF(2, "channel %u: LO lock check timed out", number);
	if (width != RTW89_CHANNEL_WIDTH_20) {
		RTWX_NOTE("channel %u, %u MHz wide (center %u): %s", number,
			width == RTW89_CHANNEL_WIDTH_80 ? 80 : 40, center,
			status == B_OK ? "set" : strerror(status));
	}
	return status;
}


static void
rtwx_count_node(void* arg, struct ieee80211_node* ni)
{
	(*(uint32_t*)arg)++;
}


/*!	Logs a scan pass: the channels visited, the beacons and probe
	responses heard on each, and the BSSs net80211 knows; at the end of
	the first pass, the stage line.
*/
static void
rtwx_scan_summary(struct rtwx_softc* sc)
{
	struct ieee80211com* ic = &sc->sc_ic;
	uint32_t nodes = 0;
	ieee80211_iterate_nodes(ic, rtwx_count_node, &nodes);

	sc->sc_scan_passes++;
	if (sc->sc_scan_passes <= RTWX_SCAN_SUMMARY_FIRST
		|| sc->sc_scan_passes % RTWX_SCAN_SUMMARY_EVERY == 0
		|| rtwx_debug >= 2) {
		char list[256];
		size_t used = 0;
		list[0] = '\0';
		for (int i = 1; i <= IEEE80211_CHAN_MAX && used < sizeof(list); i++) {
			if (sc->sc_scan_beacons[i] == 0)
				continue;
			int length = snprintf(list + used, sizeof(list) - used, " %d:%u",
				i, sc->sc_scan_beacons[i]);
			if (length < 0)
				break;
			used += length;
		}
		RTWX_NOTE("scan: pass %" B_PRIu32 ", %" B_PRIu32 " channels in %"
			B_PRId64 " ms%s, beacons per channel:%s; %" B_PRIu32 " BSS",
			sc->sc_scan_passes, sc->sc_scan_hops,
			rtwx_elapsed_ms(sc->sc_scan_start),
			sc->sc_scan_failed != 0 ? " (some channel switches failed)" : "",
			used != 0 ? list : " none", nodes);
	}
	if (sc->sc_scan_passes == 1)
		RTWX_NOTE("RTWX-STAGE 3 SCAN %" B_PRIu32 " BSS", nodes);

	sc->sc_scan_start = system_time();
	sc->sc_scan_hops = 0;
	sc->sc_scan_failed = 0;
	memset(sc->sc_scan_beacons, 0, sizeof(sc->sc_scan_beacons));
}


/*!	Whether ieee80211_next_scan() (ieee80211_node.c) has a channel left in
	this pass, with the same rule: passive channels are skipped while the
	scan is active.
*/
static bool
rtwx_scan_channels_left(struct rtwx_softc* sc)
{
	struct ieee80211com* ic = &sc->sc_ic;

	for (int i = 0; i <= IEEE80211_CHAN_MAX; i++) {
		if (isclr(ic->ic_chan_scan, i))
			continue;
		if ((ic->ic_flags & IEEE80211_F_ASCAN) == 0
			|| (ic->ic_channels[i].ic_flags & IEEE80211_CHAN_PASSIVE) == 0)
			return true;
	}
	return false;
}


/*!	The dwell timer (a callout with Giant held): the next channel, and a
	summary when this was the last channel of the pass.
*/
static void
rtwx_scan_timeout(void* arg)
{
	struct rtwx_softc* sc = arg;
	struct ieee80211com* ic = &sc->sc_ic;
	struct ifnet* ifp = &ic->ic_if;

	if ((ifp->if_flags & IFF_RUNNING) == 0 || ic->ic_state != IEEE80211_S_SCAN)
		return;

	if (!rtwx_scan_channels_left(sc))
		rtwx_scan_summary(sc);
	ieee80211_next_scan(ifp);
}


/*!	A scan begins: the RX filter of a scan (rtw89_ops_configure_filter()
	with FIF_BCN_PRBRESP_PROMISC, which mac80211 sets while it scans).
	rtw89_core_scan_start() (core.c:7051-7069) also notifies the
	coexistence (no BT here), runs rfk_scan, which for the 8852B only sets
	the TSSI default TX AGC (TSSI is not ported), sets EDCCA and TAS (not
	ported) and updates the address CAM (nothing transmits yet).
*/
static void
rtwx_scan_begin(struct rtwx_softc* sc)
{
	rtwx_mac_set_rx_fltr(sc, RTWX_RX_FLTR_SCAN);
	sc->sc_scanning = true;
	sc->sc_scan_start = system_time();
	sc->sc_scan_hops = 0;
	sc->sc_scan_failed = 0;
	memset(sc->sc_scan_beacons, 0, sizeof(sc->sc_scan_beacons));
}


/*!	The RX filter outside a scan, as rtw89_ops_configure_filter()
	(mac80211.c) builds it from the default of the CMAC init: promiscuous
	(FIF_OTHER_BSS there) drops the address 1 match, all-multicast
	(FIF_ALLMULTI) the multicast check.
*/
static uint32_t
rtwx_rx_filter(struct rtwx_softc* sc)
{
	struct ifnet* ifp = &sc->sc_ic.ic_if;
	uint32_t filter = DEFAULT_AX_RX_FLTR;

	if ((ifp->if_flags & IFF_PROMISC) != 0)
		filter &= ~B_AX_A_A1_MATCH;
	if ((ifp->if_flags & IFF_ALLMULTI) != 0)
		filter &= ~B_AX_A_MC;
	return filter;
}


/*!	Applies a change of IFF_PROMISC or IFF_ALLMULTI to the running chip:
	only the RX filter register, as configure_filter does, no restart.
	During a scan the scan filter (wider) stays until rtwx_scan_end().
*/
static void
rtwx_update_rx_filter(struct rtwx_softc* sc)
{
	uint32_t filter = rtwx_rx_filter(sc);
	if (filter == sc->sc_rx_filter)
		return;
	sc->sc_rx_filter = filter;
	if (!sc->sc_chip_up || sc->sc_scanning)
		return;
	rtwx_mac_set_rx_fltr(sc, filter);
	RTWX_NOTE("rx filter: promiscuous %s, all multicast %s",
		(filter & B_AX_A_A1_MATCH) == 0 ? "on" : "off",
		(filter & B_AX_A_MC) == 0 ? "on" : "off");
}


/*!	A scan ends: the dwell timer off and the RX filter outside a scan back
	(rtw89_core_scan_complete(), core.c:7071-7110, and configure_filter
	without FIF_BCN_PRBRESP_PROMISC).
*/
static void
rtwx_scan_end(struct rtwx_softc* sc)
{
	timeout_del(&sc->sc_scan_to);
	if (!sc->sc_scanning)
		return;
	sc->sc_scanning = false;
	sc->sc_rx_filter = rtwx_rx_filter(sc);
	rtwx_mac_set_rx_fltr(sc, sc->sc_rx_filter);
}


//	#pragma mark - join


/* the rates of each band, in mac80211's order (bit i of supp_rates) */
static const uint8_t kRates2GHz[] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72,
	96, 108 };
static const uint8_t kRates5GHz[] = { 12, 18, 24, 36, 48, 72, 96, 108 };


/*!	The BSS's rates as rtw89 sees them in the station's supp_rates and the
	BSS's basic_rates: bitmaps over the band's rate list.
*/
static void
rtwx_node_rates(struct rtwx_softc* sc, const struct ieee80211_node* ni,
	uint16_t* _supported, uint16_t* _basic)
{
	bool is2GHz = sc->sc_chan.band_type == RTW89_BAND_2G;
	const uint8_t* list = is2GHz ? kRates2GHz : kRates5GHz;
	size_t count = is2GHz ? nitems(kRates2GHz) : nitems(kRates5GHz);

	*_supported = *_basic = 0;
	for (int i = 0; i < ni->ni_rates.rs_nrates; i++) {
		uint8_t rate = ni->ni_rates.rs_rates[i];
		for (size_t j = 0; j < count; j++) {
			if (list[j] != (rate & IEEE80211_RATE_VAL))
				continue;
			*_supported |= 1 << j;
			if ((rate & IEEE80211_RATE_BASIC) != 0)
				*_basic |= 1 << j;
		}
	}
}


static uint8_t
rtwx_lowest_index(uint16_t bitmap)
{
	return bitmap == 0 ? RTWX_TX_RATE_NONE : __builtin_ctz(bitmap);
}


/*!	EDCA for the four ACs, as mac80211 configures them at association
	(rtw89_ops_conf_tx()): the AP's WMM parameters, or for an AP without
	QoS the DCF values mac80211 uses (AIFSN 2, CWmin 15, CWmax 1023).
*/
static void
rtwx_update_edca(struct rtwx_softc* sc)
{
	struct ieee80211com* ic = &sc->sc_ic;
	bool qos = (ic->ic_flags & IEEE80211_F_QOS) != 0
		&& (ic->ic_bss->ni_flags & IEEE80211_NODE_QOS) != 0;
	bool shortSlot = (ic->ic_flags & IEEE80211_F_SHSLOT) != 0;

	for (uint8_t ac = 0; ac < EDCA_NUM_AC; ac++) {
		const struct ieee80211_edca_ac_params* p = &ic->ic_edca_ac[ac];
		status_t status = qos
			? rtwx_fw_h2c_set_edca(sc, ac, p->ac_aifsn, p->ac_ecwmin,
				p->ac_ecwmax, p->ac_txoplimit, shortSlot)
			: rtwx_fw_h2c_set_edca(sc, ac, 2, 4, 10, 0, shortSlot);
		if (status != B_OK)
			RTWX_NOTE("edca: AC %u: %s", ac, strerror(status));
	}
	RTWX_DPRINTF(1, "edca: %s, BE aifsn %u cw %u/%u txop %u", qos ? "WMM"
		: "DCF", qos ? ic->ic_edca_ac[0].ac_aifsn : 2,
		qos ? ic->ic_edca_ac[0].ac_ecwmin : 4,
		qos ? ic->ic_edca_ac[0].ac_ecwmax : 10,
		qos ? ic->ic_edca_ac[0].ac_txoplimit : 0);
}


/*!	The defaults of the settings (struct rtwx_settings):
	 - rx_ampdu: RX A-MPDU (Block Ack agreements the AP sets up); false
	   declines every ADDBA request: rtwx_ampdu_rx_start() fails, so
	   net80211 answers with status REFUSED (ieee80211_recv_addba_req(),
	   ieee80211_input.c:3001-3017), the AP sends single MPDUs and no BA
	   CAM H2C is sent;
	 - ba_cam_static: static BA CAM entries for the agreements, as rtw89
	   programs them; false leaves every agreement to the dynamic entry the
	   hardware creates by itself (the fallback of rtw89_fw_h2c_ba_cam(),
	   fw.c:2620-2626).
*/
#ifndef RTWX_RX_AMPDU
#	define RTWX_RX_AMPDU			1
#endif
#ifndef RTWX_BA_CAM_STATIC
#	define RTWX_BA_CAM_STATIC		1
#endif

struct rtwx_settings rtwx_settings = {
	.rx_ampdu = RTWX_RX_AMPDU,
	.ba_cam_static = RTWX_BA_CAM_STATIC,
	.cfo = true,
	.cfo_track = true,
	.bt_coex = false,
	.bt_coex_wl_ms = 50,
	.bt_coex_bt_ms = 50,
};


/* a number of milliseconds from the settings, within 5 to 250 */
static uint32_t
rtwx_settings_ms(void* handle, const char* name, uint32_t value)
{
	const char* text = get_driver_parameter(handle, name, NULL, NULL);
	if (text == NULL || *text < '0' || *text > '9')
		return value;
	uint32_t parsed = 0;
	for (; *text >= '0' && *text <= '9' && parsed <= 1000; text++)
		parsed = parsed * 10 + (uint32_t)(*text - '0');
	return parsed >= 5 && parsed <= 250 ? parsed : value;
}


/*!	Reads the settings file and logs the switches in effect. */
static void
rtwx_read_settings(void)
{
	void* handle = load_driver_settings("realtekwifi89");
	if (handle != NULL) {
		rtwx_settings.rx_ampdu = get_driver_boolean_parameter(handle,
			"rx_ampdu", rtwx_settings.rx_ampdu, true);
		rtwx_settings.ba_cam_static = get_driver_boolean_parameter(handle,
			"ba_cam_static", rtwx_settings.ba_cam_static, true);
		rtwx_settings.cfo = get_driver_boolean_parameter(handle, "cfo",
			rtwx_settings.cfo, true);
		rtwx_settings.cfo_track = get_driver_boolean_parameter(handle,
			"cfo_track", rtwx_settings.cfo_track, true);
		rtwx_settings.bt_coex = get_driver_boolean_parameter(handle,
			"bt_coex", rtwx_settings.bt_coex, true);
		rtwx_settings.bt_coex_wl_ms = rtwx_settings_ms(handle,
			"bt_coex_wl_ms", rtwx_settings.bt_coex_wl_ms);
		rtwx_settings.bt_coex_bt_ms = rtwx_settings_ms(handle,
			"bt_coex_bt_ms", rtwx_settings.bt_coex_bt_ms);
		unload_driver_settings(handle);
	}
	RTWX_NOTE("attach: settings (%s): rx_ampdu %s, ba_cam_static %s, cfo %s, "
		"cfo_track %s, bt_coex %s (TDMA %" B_PRIu32 "/%" B_PRIu32 " ms)",
		handle != NULL ? "from the settings file" : "defaults",
		rtwx_settings.rx_ampdu ? "on" : "off",
		rtwx_settings.ba_cam_static ? "on" : "off",
		rtwx_settings.cfo ? "on" : "off",
		rtwx_settings.cfo_track ? "on" : "off",
		rtwx_settings.bt_coex ? "on" : "off", rtwx_settings.bt_coex_wl_ms,
		rtwx_settings.bt_coex_bt_ms);
}


/*!	ic_ampdu_rx_start: the AP set up an RX Block Ack agreement. rtw89
	gives it a BA CAM entry (IEEE80211_AMPDU_RX_START in
	rtw89_ops_ampdu_action(), mac80211.c:1062-1065), so the hardware
	answers the A-MPDUs with Block Acks; net80211 reorders, as mac80211
	does for rtw89. Accepted at once: the H2C does not wait.
*/
static int
rtwx_ampdu_rx_start(struct ieee80211com* ic, struct ieee80211_node* ni,
	uint8_t tid)
{
	struct rtwx_softc* sc = ic->ic_softc;
	const struct ieee80211_rx_ba* ba = &ni->ni_rx_ba[tid];

	if (!sc->sc_associated || tid >= IEEE80211_NUM_TID)
		return ENOTSUP;
	if (!rtwx_settings.rx_ampdu) {
		if ((sc->sc_ampdu_refused & (1u << tid)) == 0) {
			sc->sc_ampdu_refused |= 1u << tid;
			RTWX_NOTE("ba: RX agreement TID %u declined (rx_ampdu off)",
				tid);
		}
		return ENOTSUP;
	}
	int entry = rtwx_settings.ba_cam_static
		? rtwx_ba_cam(sc, true, tid, ba->ba_winstart, ba->ba_winsize) : -1;
	RTWX_NOTE("ba: RX agreement TID %u, SSN %u, window %u, %s", tid,
		ba->ba_winstart, ba->ba_winsize, entry >= 0 ? "static BA CAM entry"
			: rtwx_settings.ba_cam_static ? "dynamic BA CAM entry"
			: "dynamic BA CAM entry (ba_cam_static off)");
	return 0;
}


static void
rtwx_ampdu_rx_stop(struct ieee80211com* ic, struct ieee80211_node* ni,
	uint8_t tid)
{
	struct rtwx_softc* sc = ic->ic_softc;

	if (!sc->sc_associated || tid >= IEEE80211_NUM_TID)
		return;
	if (rtwx_settings.ba_cam_static && rtwx_settings.rx_ampdu)
		rtwx_ba_cam(sc, false, tid, 0, 0);
	RTWX_NOTE("ba: RX agreement TID %u ended", tid);
}


/*!	ic_updateedca: the AP changed its WMM parameters while associated. */
static void
rtwx_updateedca(struct ieee80211com* ic)
{
	struct rtwx_softc* sc = ic->ic_softc;

	if (sc->sc_associated)
		rtwx_update_edca(sc);
}


/*!	Leaves the BSS on the chip side: disassociated (if associated) and the
	BSSID cleared, as mac80211 does when the station goes away.
*/
static void
rtwx_leave_bss(struct rtwx_softc* sc)
{
	static const uint8_t kNoBssid[IEEE80211_ADDR_LEN];

	if (sc->sc_associated) {
		// the keys leave with the address CAM the disconnect writes
		rtwx_hw_keys_reset(sc);
		status_t status = rtwx_vif_disconnect(sc);
		RTWX_NOTE("leave: %s%s%s", ether_sprintf(sc->sc_vif.bssid),
			status == B_OK ? "" : ", disconnect: ",
			status == B_OK ? "" : strerror(status));
		sc->sc_associated = false;
		rtwx_ba_reset(sc);
		sc->sc_ampdu_refused = 0;
		sc->sc_tx_basic_index = RTWX_TX_RATE_NONE;
		sc->sc_tx_supp_index = RTWX_TX_RATE_NONE;
		sc->sc_ra_stbc = sc->sc_ra_ldpc = false;
	}
	if (sc->sc_joined) {
		rtwx_vif_set_bssid(sc, kNoBssid);
		sc->sc_joined = false;
		sc->sc_tx_basic_index = RTWX_TX_RATE_NONE;
	}
}


/*!	AUTH: the BSSID goes to the CAM (BSS_CHANGED_BSSID), then what
	rtw89_core_sta_link_add() does for a station: the RF calibrations of
	rtw8852b_rfk_channel() on the BSS channel (RX DCK and IQK; its TSSI
	and DPK are not ported). The management rate becomes the BSS's lowest
	basic rate, as mac80211 sets basic_rates before authenticating.
*/
static void
rtwx_join_bss(struct rtwx_softc* sc, struct ieee80211_node* ni)
{
	if (sc->sc_joined && IEEE80211_ADDR_EQ(sc->sc_vif.bssid, ni->ni_bssid))
		return;
	rtwx_leave_bss(sc);

	uint16_t supported, basic;
	rtwx_node_rates(sc, ni, &supported, &basic);
	sc->sc_tx_basic_index = rtwx_lowest_index(basic);

	status_t status = rtwx_vif_set_bssid(sc, ni->ni_bssid);
	sc->sc_joined = true;

	bigtime_t start = system_time();
	status_t dck = rtwx_rfk_rx_dck(sc);
	status_t iqk = rtwx_rfk_iqk(sc);
	RTWX_NOTE("auth: %s ch %u, %d dBm%s; rfk rx dck %s, iqk %s, %" B_PRId64
		" ms", ether_sprintf(ni->ni_bssid), sc->sc_chan.channel,
		(int8_t)ni->ni_rssi, status == B_OK ? "" : ", CAM update failed",
		dck == B_OK ? "ok" : strerror(dck), iqk == B_OK ? "ok" : "FAILED",
		rtwx_elapsed_ms(start));
}


/*!	RUN: what rtw89 does once mac80211 reports the association
	(rtw89_ops_vif_cfg_changed() with BSS_CHANGED_ASSOC, mac80211.c:
	699-720): the station's CMAC table, join info, CAM with the AID, the
	port with the BSS's beacon interval and DTIM, the rate adaptation
	(rtw89_phy_ra_assoc()), and mac80211's EDCA configuration.
*/
static void
rtwx_run(struct rtwx_softc* sc, struct ieee80211_node* ni)
{
	struct rtwx_ra_input ra;
	uint16_t basic;
	uint64_t mask = 0;

	memset(&ra, 0, sizeof(ra));
	rtwx_node_rates(sc, ni, &ra.supp_rates, &basic);
	sc->sc_tx_basic_index = rtwx_lowest_index(basic);
	sc->sc_tx_supp_index = rtwx_lowest_index(ra.supp_rates);

	status_t status = rtwx_vif_assoc(sc, IEEE80211_AID(ni->ni_associd),
		ni->ni_intval, ni->ni_dtimperiod);
	sc->sc_associated = true;
	sc->sc_last_beacon = system_time();
	sc->sc_port_valid = false;
	sc->sc_eapol_logged = 0;

	ra.ht = (ni->ni_flags & IEEE80211_NODE_HT) != 0;
	ra.vht = (ni->ni_flags & IEEE80211_NODE_VHT) != 0;
	ra.bw = sc->sc_chan.band_width;
	ra.rx_nss = 1;
	if (ra.vht) {
		ra.vht_rx_mcs_map = ni->ni_vht_rxmcs;
		for (int n = 1; n <= 4; n++) {
			if (((ni->ni_vht_rxmcs >> IEEE80211_VHT_MCS_FOR_SS_SHIFT(n)) & 3)
					!= IEEE80211_VHT_MCS_SS_NOT_SUPP)
				ra.rx_nss = n;
		}
		ra.stbc = (ni->ni_vhtcaps & IEEE80211_VHTCAP_RX_STBC_SS_MASK) != 0;
		ra.ldpc = (ni->ni_vhtcaps & IEEE80211_VHTCAP_RX_LDPC) != 0;
	} else if (ra.ht) {
		for (int i = 0; i < 4; i++) {
			ra.ht_rx_mask[i] = ni->ni_rxmcs[i];
			if (ni->ni_rxmcs[i] != 0)
				ra.rx_nss = i + 1;
		}
		ra.stbc = (ni->ni_htcaps & IEEE80211_HTCAP_RXSTBC_MASK) != 0;
		ra.ldpc = (ni->ni_htcaps & IEEE80211_HTCAP_LDPC) != 0;
	}
	// the short GI of the link's bandwidth (rtw89_phy_ra_sta_update())
	if (ra.bw == RTW89_CHANNEL_WIDTH_80)
		ra.sgi = ra.vht && (ni->ni_vhtcaps & IEEE80211_VHTCAP_SGI80) != 0;
	else if (ra.bw == RTW89_CHANNEL_WIDTH_40)
		ra.sgi = ra.ht && (ni->ni_htcaps & IEEE80211_HTCAP_SGI40) != 0;
	else
		ra.sgi = ra.ht && (ni->ni_htcaps & IEEE80211_HTCAP_SGI20) != 0;
	int raw = 2 * ((int8_t)ni->ni_rssi + 110);
	ra.rssi = raw < 0 ? 0 : raw > 255 ? 255 : raw;
	status_t raStatus = rtwx_ra_assoc(sc, &ra, &mask);
	rtwx_update_edca(sc);

	RTWX_NOTE("run: %s ch %u, %d dBm, AID %u, beacon %u TU, DTIM %u%s",
		ether_sprintf(ni->ni_bssid), sc->sc_chan.channel, (int8_t)ni->ni_rssi,
		IEEE80211_AID(ni->ni_associd), ni->ni_intval, ni->ni_dtimperiod,
		status == B_OK ? "" : ", chip side failed");
	static const char* const kWidth[] = { "20", "40", "80" };
	RTWX_NOTE("ra: %s%s%s, %u streams, sgi %d stbc %d ldpc %d, rate mask "
		"0x%016" B_PRIx64 ", management rate index %u%s",
		ra.vht ? "VHT" : ra.ht ? "HT" : "legacy",
		ra.vht || ra.ht ? kWidth[ra.bw] : "",
		(ni->ni_flags & IEEE80211_NODE_QOS) != 0 ? " WMM" : "", ra.rx_nss,
		ra.sgi, ra.stbc, ra.ldpc, mask, sc->sc_tx_basic_index,
		raStatus == B_OK ? "" : ", H2C failed");
	RTWX_NOTE("RTWX-STAGE 4 RUN %s ch %u", ether_sprintf(ni->ni_bssid),
		sc->sc_chan.channel);
}


/*!	The transition of rtwx_newstate(), as the RX and channel side of
	mac80211's software scan (ieee80211_scan_state_set_channel()) and
	iwn_newstate()/athn_newstate() in OpenBSD: SCAN puts the radio on the
	channel net80211 picked and arms the dwell timer, except from INIT,
	where ieee80211_begin_scan() picks the first channel and asks for
	SCAN again; AUTH and later put the radio on the channel of the BSS.
	A channel that cannot be set is skipped after the dwell time.
*/
static void
rtwx_newstate_task(void* arg)
{
	struct rtwx_softc* sc = arg;
	struct ieee80211com* ic = &sc->sc_ic;
	struct ifnet* ifp = &ic->ic_if;
	enum ieee80211_state ostate = ic->ic_state;
	enum ieee80211_state nstate = sc->sc_ns_state;

	if ((ifp->if_flags & IFF_RUNNING) == 0)
		return;

	// leaving RUN, or giving up a join before RUN
	if (nstate < ostate && nstate <= IEEE80211_S_AUTH
		&& (nstate != IEEE80211_S_AUTH || ostate == IEEE80211_S_RUN))
		rtwx_leave_bss(sc);

	switch (nstate) {
		case IEEE80211_S_INIT:
			rtwx_scan_end(sc);
			break;

		case IEEE80211_S_SCAN:
		{
			if (!sc->sc_scanning)
				rtwx_scan_begin(sc);
			if (ostate == IEEE80211_S_INIT)
				break;

			status_t status = rtwx_set_ic_channel(sc, ic->ic_bss->ni_chan,
				NULL);
			sc->sc_scan_hops++;
			if (status != B_OK) {
				sc->sc_scan_failed++;
				RTWX_DPRINTF(1, "scan: channel %u: %s",
					ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan),
					strerror(status));
			}
			timeout_add_msec(&sc->sc_scan_to, RTWX_SCAN_DWELL_MS);
			break;
		}

		case IEEE80211_S_AUTH:
		case IEEE80211_S_ASSOC:
		case IEEE80211_S_RUN:
		{
			rtwx_scan_end(sc);
			status_t status = rtwx_set_ic_channel(sc, ic->ic_bss->ni_chan,
				ic->ic_bss);
			if (status != B_OK) {
				RTWX_NOTE("%s: channel %u: %s",
					ieee80211_state_name[nstate],
					ieee80211_chan2ieee(ic, ic->ic_bss->ni_chan),
					strerror(status));
			}
			// idempotent, in case a queued AUTH was folded into a later state
			rtwx_join_bss(sc, ic->ic_bss);
			if (nstate == IEEE80211_S_ASSOC) {
				RTWX_NOTE("assoc: %s", ether_sprintf(ic->ic_bss->ni_bssid));
			} else if (ostate != IEEE80211_S_RUN)
				rtwx_run(sc, ic->ic_bss);
			break;
		}
	}

	sc->sc_newstate(ic, nstate, sc->sc_ns_arg);
}


//	#pragma mark - driver


static int
rtwx_probe(device_t dev)
{
	if (pci_get_vendor(dev) == PCI_VENDOR_REALTEK
		&& pci_get_device(dev) == PCI_PRODUCT_REALTEK_RTL8852BE)
		return BUS_PROBE_DEFAULT;

	return ENXIO;
}


/*!	Undoes what attach set up, in the reverse order; also the error path
	of attach. Called without Giant: the interrupt thread takes it, and
	removing the handler waits for that thread.
*/
static void
rtwx_release(struct rtwx_softc* sc, bool interfaceAttached)
{
	struct ieee80211com* ic = &sc->sc_ic;
	struct ifnet* ifp = &ic->ic_if;
	device_t dev = sc->sc_dev;

	if (interfaceAttached) {
		mtx_lock(&Giant);
		ifp->if_flags &= ~IFF_UP;
		rtwx_stop(ifp);
		mtx_unlock(&Giant);
		taskqueue_drain(taskqueue_fast, &sc->sc_newstate_task);
		callout_drain(&sc->sc_scan_to.c);
		callout_drain(&sc->sc_track_to.c);
		taskqueue_drain(taskqueue_fast, &sc->sc_track_task);
		callout_drain(&sc->sc_restart_to.c);
		task_del(systq, &sc->sc_restart_task);
		taskqueue_drain(taskqueue_fast, &sc->sc_restart_task);
	}

	if (sc->sc_ih != NULL) {
		pci_intr_disestablish(NULL, sc->sc_ih);
		sc->sc_ih = NULL;
	}
	if (sc->sc_msi) {
		pci_release_msi(dev);
		sc->sc_msi = false;
	}

	if (interfaceAttached) {
		mtx_lock(&Giant);
		ieee80211_ifdetach(ifp);
		mtx_unlock(&Giant);
		taskqueue_drain(taskqueue_fast, &ic->ic_rtm_80211info_task);
	}

	if (sc->sc_dmat != NULL)
		rtwx_pci_free_rings(sc);
	if (sc->sc_rx_join != NULL) {
		free(sc->sc_rx_join, M_DEVBUF, RTWX_RX_JOIN_MAX);
		sc->sc_rx_join = NULL;
	}
	if (sc->sc_fwfile != NULL) {
		firmware_put(sc->sc_fwfile, FIRMWARE_UNLOAD);
		sc->sc_fwfile = NULL;
	}
	if (sc->sc_mmio_area >= B_OK) {
		delete_area(sc->sc_mmio_area);
		sc->sc_mmio_area = -1;
	}

	// The memory space enable bit as attach found it. Bus mastering stays
	// off, even if it was on: the DMA memory may be leaked.
	uint16_t command = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2);
	if ((sc->sc_command & PCI_COMMAND_MEM_ENABLE) == 0) {
		pci_write_config(dev, PCI_COMMAND_STATUS_REG,
			command & ~PCI_COMMAND_MEM_ENABLE, 2);
	}
	if_free_inplace(ifp);
}


static int
rtwx_attach(device_t dev)
{
	struct rtwx_softc* sc = device_get_softc(dev);
	struct ieee80211com* ic = &sc->sc_ic;
	struct ifnet* ifp = &ic->ic_if;
	pci_intr_handle_t ih;
	const char* failure;

	memset(sc, 0, sizeof(*sc));
	sc->sc_dev = dev;
	sc->sc_mmio_area = -1;
	sc->sc_curr_ppdu_cnt = 0xff;
	if_alloc_inplace(ifp, IFT_ETHER);

	RTWX_NOTE("%s: RTL8852BE, PCI %u:%u.%u, %04x:%04x, subsystem %04x:%04x, "
		"revision 0x%02x", gDriverName, pci_get_bus(dev), pci_get_slot(dev),
		pci_get_function(dev), pci_get_vendor(dev), pci_get_device(dev),
		pci_get_subvendor(dev), pci_get_subdevice(dev), pci_get_revid(dev));

	rtwx_bringup = true;
	failure = rtwx_dump_pci_config(sc);
	sc->sc_command = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2);
	if (failure == NULL && (sc->sc_command & PCI_COMMAND_MEM_ENABLE) == 0) {
		// The 16-bit write leaves the status register (RW1C bits) alone.
		pci_write_config(dev, PCI_COMMAND_STATUS_REG,
			sc->sc_command | PCI_COMMAND_MEM_ENABLE, 2);
		uint16_t enabled = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2);
		RTWX_LOG("command 0x%04x -> 0x%04x: memory space enabled",
			sc->sc_command, enabled);
		if ((enabled & PCI_COMMAND_MEM_ENABLE) == 0)
			failure = "memory-space-enable-failed";
	}
	if (failure == NULL)
		failure = rtwx_map_registers(sc);
	if (failure == NULL && rtwx_debug >= 2 && !rtwx_dump_registers(sc, "before"))
		failure = "device-gone";
	if (failure == NULL) {
		sc->sc_fwfile = rtwx_load_firmware();
		if (sc->sc_fwfile == NULL)
			failure = "firmware-missing";
	}

	// MSI only: glue.c claims every interrupt on the vector
	if (failure == NULL) {
		if (pci_intr_map_msi(dev, &ih) != 0)
			failure = "msi";
		else
			sc->sc_msi = true;
	}
	if (failure == NULL) {
		sc->sc_ih = pci_intr_establish(NULL, ih, IPL_NET, rtwx_intr, sc,
			gDriverName);
		if (sc->sc_ih == NULL)
			failure = "interrupt";
		else
			RTWX_NOTE("attach: interrupts established (MSI), masked");
	}
	rtwx_read_settings();
	rtwx_pci_config_intr_mask(sc);

	if (failure == NULL && rtwx_pci_alloc_rings(sc) != B_OK)
		failure = "dma-alloc";
	if (failure == NULL) {
		sc->sc_rx_join = (uint8_t*)malloc(RTWX_RX_JOIN_MAX, M_DEVBUF, M_NOWAIT);
		if (sc->sc_rx_join == NULL)
			failure = "rx-join-alloc";
	}
	if (failure == NULL)
		failure = rtwx_probe_chip(sc);
	if (failure == NULL && rtwx_debug >= 2)
		rtwx_dump_registers(sc, "after");
	rtwx_bringup = false;

	if (failure != NULL) {
		RTWX_NOTE("RTWX-STAGE 3 ATTACH FAIL %s", failure);
		rtwx_release(sc, false);
		return ENXIO;
	}

	ic->ic_phytype = IEEE80211_T_OFDM;
	ic->ic_opmode = IEEE80211_M_STA;
	ic->ic_state = IEEE80211_S_INIT;
	ic->ic_caps = IEEE80211_C_WEP | IEEE80211_C_RSN | IEEE80211_C_QOS
		| IEEE80211_C_SHSLOT | IEEE80211_C_SHPREAMBLE;

	// HT20 as mwx_setup_ht(); rate selection is the firmware's. A-MSDUs
	// up to 7935 bytes and A-MPDUs up to 64 KiB without MPDU spacing, as
	// rtw89_init_ht_cap() (core.c:6051-6078) advertises them.
	ic->ic_htcaps = IEEE80211_HTCAP_SGI20 | IEEE80211_HTCAP_AMSDU7935
		| IEEE80211_HTCAP_CBW20_40 | IEEE80211_HTCAP_SGI40
		| (IEEE80211_HTCAP_SMPS_DIS << IEEE80211_HTCAP_SMPS_SHIFT);
	ic->ic_htxcaps = 0;
	ic->ic_txbfcaps = 0;
	ic->ic_aselcaps = 0;
	ic->ic_ampdu_params = IEEE80211_AMPDU_PARAM_SS_NONE | 0x3;	// 64k
	memset(ic->ic_sup_mcs, 0, sizeof(ic->ic_sup_mcs));
	ic->ic_sup_mcs[0] = 0xff;
	if (sc->sc_rx_nss > 1)
		ic->ic_sup_mcs[1] = 0xff;

	// VHT 80 MHz with SGI and MCS 0-9 on the RX streams, as iwx
	// advertises it; rtw89_init_vht_cap() (core.c:6080-6131) also offers
	// 11454-byte MPDUs, STBC, LDPC and beamformee, which this driver does
	// not set up.
	ic->ic_vhtcaps = IEEE80211_VHTCAP_MAX_MPDU_LENGTH_3895
		| (IEEE80211_VHTCAP_MAX_AMPDU_LEN_64K
			<< IEEE80211_VHTCAP_MAX_AMPDU_LEN_SHIFT)
		| (IEEE80211_VHTCAP_CHAN_WIDTH_80 << IEEE80211_VHTCAP_CHAN_WIDTH_SHIFT)
		| IEEE80211_VHTCAP_SGI80;
	ic->ic_vht_rxmcs = 0;
	for (int n = 1; n <= IEEE80211_VHT_NUM_SS; n++) {
		ic->ic_vht_rxmcs |= (n <= (sc->sc_rx_nss > 1 ? 2 : 1)
			? IEEE80211_VHT_MCS_0_9 : IEEE80211_VHT_MCS_SS_NOT_SUPP)
			<< IEEE80211_VHT_MCS_FOR_SS_SHIFT(n);
	}
	ic->ic_vht_txmcs = ic->ic_vht_rxmcs;

	rtwx_setup_channels(sc);
	ic->ic_ibss_chan = &ic->ic_channels[1];
	ic->ic_max_rssi = 0;	// RSSI in dBm
	IEEE80211_ADDR_COPY(ic->ic_myaddr, sc->sc_efuse.addr);

	ifp->if_softc = sc;
	ifp->if_flags = IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST;
	ifp->if_ioctl = rtwx_ioctl;
	ifp->if_start = rtwx_start;
	ifp->if_watchdog = rtwx_watchdog;
	memcpy(ifp->if_xname, gDriverName, IFNAMSIZ);

	if_attach(ifp);
	// OpenBSD's default send queue (IFQ_MAXLEN, net/ifq.h: 256) instead of
	// the 50 Haiku's if_attach() sets: a download's TCP ACKs fill 50 while
	// the BE ring waits for release reports, and senders get ENOBUFS
	ifq_set_maxlen(&ifp->if_snd, RTWX_IFQ_MAXLEN);
	ieee80211_ifattach(ifp);
	ieee80211_media_init(ifp, rtwx_media_change, ieee80211_media_status);
	IEEE80211_ADDR_COPY(IF_LLADDR(ifp), ic->ic_myaddr);

	sc->sc_newstate = ic->ic_newstate;
	ic->ic_newstate = rtwx_newstate;
	ic->ic_bgscan_start = NULL;
	ic->ic_updateedca = rtwx_updateedca;
	ic->ic_ampdu_rx_start = rtwx_ampdu_rx_start;
	ic->ic_ampdu_rx_stop = rtwx_ampdu_rx_stop;
	ic->ic_set_key = rtwx_set_key;
	ic->ic_delete_key = rtwx_delete_key;
	task_set(&sc->sc_newstate_task, rtwx_newstate_task, sc);
	timeout_set(&sc->sc_scan_to, rtwx_scan_timeout, sc);
	timeout_set(&sc->sc_track_to, rtwx_track_timeout, sc);
	timeout_set(&sc->sc_restart_to, rtwx_restart_timeout, sc);
	task_set(&sc->sc_track_task, rtwx_track_task, sc);
	task_set(&sc->sc_restart_task, rtwx_restart_task, sc);

	RTWX_NOTE("MAC %s, RFE type %u, cut %c, %u RX streams, firmware "
		"%u.%u.%u.%u", ether_sprintf(ic->ic_myaddr), sc->sc_efuse.rfe_type,
		'A' + (char)sc->sc_cv, sc->sc_rx_nss, sc->sc_fw.major, sc->sc_fw.minor,
		sc->sc_fw.sub, sc->sc_fw.index);
	RTWX_NOTE("RTWX-STAGE 3 ATTACH OK");
	return 0;
}


static int
rtwx_detach(device_t dev)
{
	struct rtwx_softc* sc = device_get_softc(dev);

	rtwx_release(sc, true);
	return 0;
}


static device_method_t rtwx_pci_methods[] = {
	DEVMETHOD(device_probe,		rtwx_probe),
	DEVMETHOD(device_attach,	rtwx_attach),
	DEVMETHOD(device_detach,	rtwx_detach),

	DEVMETHOD_END
};

static driver_t rtwx_pci_driver = {
	"rtwx",
	rtwx_pci_methods,
	sizeof(struct rtwx_softc)
};

DRIVER_MODULE(rtwx, pci, rtwx_pci_driver, NULL, NULL);
