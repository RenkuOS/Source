/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */

/*!	realtekwifi89: the Realtek RTL8852BE (PCI 10ec:b852, chip RTL8852B).

	Stage 1b does what rtw89 does at probe time up to the efuse: at attach
	it logs the PCI configuration and the chip registers ("before"), reads
	the chip version, powers the MAC on (power cycling it first if it is
	already on), reads and parses the efuse, powers the MAC off again, logs
	the same registers ("after"), checks that the firmware file is
	reachable, and then fails the attach, so that no interface is
	published.

	What it writes:
	 - PCI configuration space: if memory space decoding is off (as UEFI
	   leaves it on the IdeaPad Slim 3i), the memory space enable bit, and
	   only that bit, for the duration of the probe; the command register
	   is then written back to the value found. Bus mastering, INTx disable
	   and the power state are never changed.
	 - Chip registers: those of the rtw89 power on, efuse read and power
	   off sequences of the 8852B, in if_rtwx_8852b.c and if_rtwx_efuse.c.
	   Interrupt masks, DMA engines and rings are left as found; the
	   firmware is not downloaded.
	The register window is mapped without the compat layer's
	bus_alloc_resource(), which would set the memory enable bit and leave
	it set. No DMA, no interrupt, no net80211.

	Every line starts with "rtwx: ", and the last one is the stage result,
	"RTWX-STAGE 1b OK" or "RTWX-STAGE 1b FAIL <step>".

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
	return failure;
}


//	#pragma mark - chip registers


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


//	#pragma mark - probe sequence


static int64
rtwx_elapsed_ms(bigtime_t start)
{
	return (system_time() - start + 500) / 1000;
}


/*!	What rtw89_chip_info_setup() (core.c:7371-7425) does on a PCIe 8852B
	up to the efuse, without the firmware:
	 - rtw89_read_chip_ver() (core.c:7377),
	 - rtw89_mac_pwr_on() (core.c:7379), which also reads the secure boot
	   bits of the efuse,
	 - from rtw89_chip_efuse_info_setup() (core.c:7262-7298) only
	   parse_efuse_map and parse_phycap_map. rtw89_mac_partial_init()
	   before them (mac.c:4307-4340) enables the HCI DMA, sets up the DLE
	   and HFC, runs the PCI mac_pre_init and downloads the firmware; that
	   needs DMA and is stage 1c. The efuse reads do not depend on it: rtw89
	   already reads the efuse inside the power on (mac.c:1557-1563),
	   before it. rtw89_mac_setup_phycap() asks the firmware, so it waits for
	   stage 1c too, and so does rtw89_hci_mac_pre_deinit(), the undo of
	   mac_pre_init.
	 - rtw89_mac_pwr_off() (core.c:7422). Unlike rtw89, the MAC is also
	   powered off when the power on failed.
	Between rtw89_pci_probe() (pci.c:4769-4852) and this, rtw89 enables bus
	mastering (pci_set_master(), pci.c:3282) and allocates the rings, both
	of which wait for stage 1c; it writes no chip register there.
	Returns the step that failed, or NULL.
*/
static const char*
rtwx_probe_chip(struct rtwx_softc* sc)
{
	const char* failure = NULL;

	if (rtwx_read_chip_ver(sc) != B_OK)
		return sc->sc_gone ? "chip-version-device-gone" : "chip-version";
	RTWX_LOG("chip: CV %u (%c-cut), ACV %u", sc->sc_cv, 'A' + (char)sc->sc_cv,
		sc->sc_acv);

	bigtime_t start = system_time();
	status_t status = rtwx_mac_pwr_on(sc);
	RTWX_LOG("power on: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	bool poweredOn = status == B_OK;
	if (!poweredOn)
		failure = "power-on";
	else {
		RTWX_LOG("power on: WLMAC power state %" B_PRIu32 " (1 is ON)",
			rtwx_read32_mask(sc, R_AX_IC_PWR_STATE, B_AX_WLMAC_PWR_STE_MASK));

		start = system_time();
		status = rtwx_parse_efuse_map(sc);
		if (status == B_OK && !sc->sc_gone)
			status = rtwx_parse_phycap_map(sc);
		RTWX_LOG("efuse read: %s, %" B_PRId64 " ms", strerror(status),
			rtwx_elapsed_ms(start));
		if (status == B_BAD_DATA)
			failure = "efuse-blank";
		else if (status != B_OK)
			failure = "efuse";
		else {
			static const uint8_t kZero[6];
			static const uint8_t kBlank[6]
				= { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
			if (memcmp(sc->sc_efuse.addr, kZero, 6) == 0
				|| memcmp(sc->sc_efuse.addr, kBlank, 6) == 0
				|| (sc->sc_efuse.addr[0] & 0x01) != 0)
				failure = "efuse-mac-address";
		}
	}

	if (sc->sc_gone)
		return poweredOn ? "efuse-device-gone" : "power-on-device-gone";

	start = system_time();
	status = rtwx_mac_pwr_off(sc);
	RTWX_LOG("power off: %s, %" B_PRId64 " ms", strerror(status),
		rtwx_elapsed_ms(start));
	if (sc->sc_gone)
		return "power-off-device-gone";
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


/*!	Checks that the firmware package is installed: loads the file through
	the compat firmware API and frees it again.
*/
static const char*
rtwx_check_firmware(void)
{
	const struct firmware* firmware = firmware_get(RTWX_FIRMWARE_NAME);
	if (firmware == NULL) {
		RTWX_LOG("firmware %s: not found under data/firmware/%s",
			RTWX_FIRMWARE_NAME, gDriverName);
		return "firmware-missing";
	}

	const uint8_t* data = (const uint8_t*)firmware->data;
	const char* failure = NULL;
	RTWX_LOG("firmware %s: %zu bytes (expected %d)", RTWX_FIRMWARE_NAME,
		firmware->datasize, RTWX_FIRMWARE_SIZE);
	if (firmware->datasize != RTWX_FIRMWARE_SIZE)
		failure = "firmware-size";
	if (firmware->datasize >= 8) {
		// struct rtw89_mfw_hdr (fw.h:4348-4372): signature 0xff, image
		// count, two reserved bytes, version major.minor.sub.idx.
		RTWX_LOG("firmware header: signature 0x%02x, %u images, "
			"version %u.%u.%u.%u", data[0], data[1], data[4], data[5],
			data[6], data[7]);
	}

	firmware_put(firmware, FIRMWARE_UNLOAD);
	return failure;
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


static int
rtwx_attach(device_t dev)
{
	struct rtwx_softc* sc = device_get_softc(dev);
	const char* failure;
	const char* firmwareFailure;
	uint16_t command;
	bool memoryEnabled = false;

	memset(sc, 0, sizeof(*sc));
	sc->sc_dev = dev;
	sc->sc_mmio_area = -1;

	RTWX_LOG("%s: stage 1b (power on, efuse, power off), PCI %u:%u.%u, "
		"%04x:%04x, subsystem %04x:%04x, revision 0x%02x", gDriverName,
		pci_get_bus(dev), pci_get_slot(dev), pci_get_function(dev),
		pci_get_vendor(dev), pci_get_device(dev), pci_get_subvendor(dev),
		pci_get_subdevice(dev), pci_get_revid(dev));

	failure = rtwx_dump_pci_config(sc);
	command = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2);
	if (failure == NULL && (command & PCI_COMMAND_MEM_ENABLE) == 0) {
		// The 16-bit write leaves the status register (RW1C bits) alone.
		pci_write_config(dev, PCI_COMMAND_STATUS_REG,
			command | PCI_COMMAND_MEM_ENABLE, 2);
		memoryEnabled = true;
		uint16_t enabled = pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2);
		RTWX_LOG("command 0x%04x -> 0x%04x: memory space enabled for the "
			"probe only", command, enabled);
		if ((enabled & PCI_COMMAND_MEM_ENABLE) == 0)
			failure = "memory-space-enable-failed";
	}
	if (failure == NULL)
		failure = rtwx_map_registers(sc);
	else
		RTWX_LOG("chip registers not read: %s", failure);
	if (failure == NULL && !rtwx_dump_registers(sc, "before"))
		failure = "device-gone";
	if (failure == NULL) {
		failure = rtwx_probe_chip(sc);
		if (!sc->sc_gone)
			rtwx_dump_registers(sc, "after");
	}

	if (sc->sc_mmio_area >= B_OK)
		delete_area(sc->sc_mmio_area);
	if (memoryEnabled) {
		pci_write_config(dev, PCI_COMMAND_STATUS_REG, command, 2);
		RTWX_LOG("command restored to 0x%04x (reads back 0x%04x)", command,
			(uint16_t)pci_read_config(dev, PCI_COMMAND_STATUS_REG, 2));
	}

	firmwareFailure = rtwx_check_firmware();
	if (failure == NULL)
		failure = firmwareFailure;

	if (failure == NULL)
		RTWX_LOG("RTWX-STAGE 1b OK");
	else
		RTWX_LOG("RTWX-STAGE 1b FAIL %s", failure);

	// Stage 1b never attaches: no interface is published.
	return ENXIO;
}


static device_method_t rtwx_pci_methods[] = {
	DEVMETHOD(device_probe,		rtwx_probe),
	DEVMETHOD(device_attach,	rtwx_attach),

	DEVMETHOD_END
};

static driver_t rtwx_pci_driver = {
	"rtwx",
	rtwx_pci_methods,
	sizeof(struct rtwx_softc)
};

DRIVER_MODULE(rtwx, pci, rtwx_pci_driver, NULL, NULL);
