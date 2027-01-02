/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "facetimehd_priv.h"

#include <util/AutoLock.h>


static uint32
lcg_next(uint32* state)
{
	*state = (*state * 1664525u) + 1013904223u;
	return *state;
}


static status_t
wait_s2_ddr_ready(FthdDevice* dev, int retries, bigtime_t delayUs)
{
	uint32 reg = 0;
	for (int i = 0; i < retries; i++) {
		reg = fthd_s2_read(dev, S2_DDR_STATUS_2018);
		if ((reg & S2_DDR_STATUS_BUSY) == 0)
			return B_OK;
		if (delayUs > 0)
			spin(delayUs);
	}
	FTHD_ERROR("S2 DDR status busy timeout (reg=0x%08" B_PRIx32 ")\n", reg);
	return B_BUSY;
}


static void
s2_pll_reset(FthdDevice* dev)
{
	fthd_s2_write(dev, S2_PLL_CTRL_2C, 0x40);
	fthd_s2_write(dev, S2_PLL_CTRL_2C, 0x0);
	fthd_s2_write(dev, S2_PLL_CTRL_100, 0xbcbc1500u);
	fthd_s2_write(dev, S2_PLL_CTRL_14, 0x0);
	snooze(10000);
	fthd_s2_write(dev, S2_PLL_CTRL_14, 0x3);
}


static status_t
s2_init_pcie_link(FthdDevice* dev)
{
	uint32 reg = fthd_s2_read(dev, S2_PCIE_LINK_D000);
	fthd_s2_write(dev, S2_PCIE_LINK_D000, reg | 0x10);

	fthd_s2_write(dev, S2_PCIE_LINK_D120, 0x1804);
	fthd_s2_write(dev, S2_PCIE_LINK_D124, 0xac5800);
	fthd_s2_write(dev, S2_PCIE_LINK_D120, 0x1804);

	reg = fthd_s2_read(dev, S2_PCIE_LINK_D124);
	if (reg != 0xac5800) {
		FTHD_ERROR("S2 PCIe link init failed (0x%08" B_PRIx32 ")\n", reg);
		return B_IO_ERROR;
	}

	fthd_s2_write(dev, S2_PCIE_LINK_D128, 0x1f08);
	fthd_s2_write(dev, S2_PCIE_LINK_D12C, 0x80008610u);
	fthd_s2_write(dev, S2_PCIE_LINK_D128, 0x1608);
	fthd_s2_write(dev, S2_PCIE_LINK_D12C, 0x8000fc00u);
	fthd_s2_write(dev, S2_PCIE_LINK_D128, 0x1f08);
	fthd_s2_write(dev, S2_PCIE_LINK_D12C, 0x80008610u);
	fthd_s2_write(dev, S2_PCIE_LINK_D128, 0x1708);
	fthd_s2_write(dev, S2_PCIE_LINK_D12C, 0x800005bfu);

	return B_OK;
}


static status_t
s2_pll_init(FthdDevice* dev, uint32 ddrSpeed)
{
	uint32 reg = fthd_s2_read(dev, S2_PLL_REFCLK);
	bool refClk25 = (reg & S2_PLL_REFCLK_25MHZ) != 0;

	FTHD_TRACE("S2 refclk: %s (0x%" B_PRIx32 "), target DDR %" B_PRIu32 " MHz\n",
		refClk25 ? "25 MHz" : "24 MHz", reg, ddrSpeed);

	if (ddrSpeed == 400) {
		if (refClk25) {
			fthd_s2_write(dev, S2_PLL_CTRL_510, 0x00400078);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x19280804);
		} else {
			fthd_s2_write(dev, S2_PLL_CTRL_20, 0x03200000);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x14280603);
		}
	} else if (ddrSpeed == 300) {
		if (refClk25) {
			fthd_s2_write(dev, S2_PLL_CTRL_510, 0x00480078);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x19280c06);
		} else {
			fthd_s2_write(dev, S2_PLL_CTRL_20, 0x03200000);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x14280804);
		}
	} else if (ddrSpeed == 200) {
		if (refClk25) {
			fthd_s2_write(dev, S2_PLL_CTRL_510, 0x00400078);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x19281008);
		} else {
			fthd_s2_write(dev, S2_PLL_CTRL_20, 0x03200000);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x14280c06);
		}
	} else {
		/* Default 450 MHz */
		if (refClk25) {
			fthd_s2_write(dev, S2_PLL_CTRL_510, 0x0048007d);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x19280904);
		} else {
			fthd_s2_write(dev, S2_PLL_CTRL_20, 0x04b00000);
			fthd_s2_write(dev, S2_PLL_CTRL_24, 0x14280904);
		}
	}

	s2_pll_reset(dev);

	int retries = 0;
	do {
		reg = fthd_s2_read(dev, S2_PLL_CMU_STATUS);
		if ((reg & S2_PLL_CMU_STATUS_LOCKED) != 0)
			break;
		spin(10);
		retries++;
	} while (retries <= 10000);

	if (retries > 10000) {
		FTHD_ERROR("S2 PLL failed to lock (0x%08" B_PRIx32 ")\n", reg);
		return B_TIMED_OUT;
	}

	reg = fthd_s2_read(dev, S2_PLL_STATUS_A8);
	fthd_s2_write(dev, S2_PLL_STATUS_A8, reg | S2_PLL_BYPASS);
	snooze(10000);

	return B_OK;
}


static status_t
s2_ddr_rewrite_mode_regs(FthdDevice* dev)
{
	fthd_s2_write(dev, S2_DDR_2014, 0x02000802);
	status_t status = wait_s2_ddr_ready(dev, 500, 5);
	if (status != B_OK)
		return status;

	fthd_s2_write(dev, S2_DDR_2014, 0x3);
	status = wait_s2_ddr_ready(dev, 500, 5);
	if (status != B_OK)
		return status;

	fthd_s2_write(dev, S2_DDR_2014, 0x1);
	status = wait_s2_ddr_ready(dev, 500, 5);
	if (status != B_OK)
		return status;

	uint32 modeVal = (dev->ddrSpeed == 450) ? 0x17003000u : 0x17002000u;
	fthd_s2_write(dev, S2_DDR_2014, modeVal);
	return wait_s2_ddr_ready(dev, 500, 5);
}


static status_t
s2_init_ddr_controller(FthdDevice* dev)
{
	uint32 cmd = dev->pci->read_pci_config(dev->pciDevice, PCI_command, 4);
	if ((cmd & 0x07) == 0) {
		FTHD_ERROR("PCI command register invalid (0x%" B_PRIx32 ")\n", cmd);
		return B_IO_ERROR;
	}

	for (uint32 i = 0; i < S2_DDR_PREINIT_COUNT; i++)
		fthd_s2_write(dev, S2_DDR_PREINIT_BASE + i * 4, 0x203);

	uint32 reg = fthd_s2_read(dev, S2_PLL_CTRL_9C);
	fthd_s2_write(dev, S2_PLL_CTRL_9C, reg & 0xfffffcffu);
	fthd_s2_write(dev, S2_PLL_CTRL_9C, reg | 0x300u);

	status_t status = s2_pll_init(dev, dev->ddrSpeed);
	if (status != B_OK)
		return status;

	/* DDR PHY soft reset */
	fthd_s2_write(dev, S2_PLL_STATUS_A8, 0x281);
	fthd_s2_write(dev, S2_PLL_CTRL_9C, 0xfffff);
	snooze(10000);
	fthd_s2_write(dev, S2_PLL_CTRL_9C, 0xffbff);

	fthd_s2_write(dev, S2_DDR40_WL_DRV_PAD_CTL, 0x2);
	fthd_s2_write(dev, S2_DDR40_WL_CLK_PAD_DISABLE, 0x2);

	/* Disable hardware frequency scaling */
	fthd_s2_write(dev, S2_DDR_20F8, 0x3f4);

	/* Stage 1 & 2 DDR PHY PLL lock */
	fthd_s2_write(dev, S2_DDR_2434, 0x40);
	fthd_s2_write(dev, S2_DDR_2438, 0x10000000);
	fthd_s2_write(dev, S2_DDR_2424, 0x4);
	fthd_s2_write(dev, S2_DDR_2430, 0x1f37291);

	int i;
	for (i = 0; i <= 10000; i++) {
		if ((fthd_s2_read(dev, S2_DDR_PLL_STATUS_2444)
				& S2_DDR_PLL_STATUS_2444_LOCKED) != 0) {
			break;
		}
		spin(10);
	}
	if (i > 10000) {
		FTHD_ERROR("DDR PHY PLL stage 1 lock timeout\n");
		return B_TIMED_OUT;
	}

	fthd_s2_write(dev, S2_DDR_2430, 0x1f37205);
	for (i = 0; i <= 10000; i++) {
		if ((fthd_s2_read(dev, S2_DDR_PLL_STATUS_241C)
				& S2_DDR_PLL_STATUS_241C_LOCKED) != 0) {
			break;
		}
		spin(10);
	}
	if (i > 10000) {
		FTHD_ERROR("DDR PHY PLL stage 2 lock timeout\n");
		return B_TIMED_OUT;
	}

	snooze(10000);

	/* Stage 3: DDR40 PHY PLL safe settings */
	fthd_s2_write(dev, S2_DDR40_PHY_PLL_DIV, 0x0c10);
	fthd_s2_write(dev, S2_DDR40_PHY_PLL_CFG, 0x0010);
	for (i = 0; i <= 10000; i++) {
		if ((fthd_s2_read(dev, S2_DDR40_PHY_PLL_STATUS)
				& S2_DDR40_PHY_PLL_STATUS_LOCKED) != 0) {
			break;
		}
		spin(10);
	}
	if (i > 10000) {
		FTHD_ERROR("DDR40 PHY PLL stage 3 lock timeout\n");
		return B_TIMED_OUT;
	}

	uint32 ddrModelVal = (dev->ddrModel == 2) ? 0x42500c2u : 0x46a00c2u;
	fthd_s2_write(dev, S2_DDR_20A0, 0x10737545);
	fthd_s2_write(dev, S2_DDR_20A4, 0x12643173);
	fthd_s2_write(dev, S2_DDR_20A8, 0xff3f);
	fthd_s2_write(dev, S2_DDR_20B0, ddrModelVal);
	fthd_s2_write(dev, S2_DDR_2118, 0x101f);
	fthd_s2_write(dev, S2_DDR40_PHY_AUX_CTL, 0x1c0);

	uint32 strapVal = (dev->ddrModel == 2) ? 0x2155558u : 0x2159518u;
	fthd_s2_write(dev, S2_DDR40_STRAP_CTL, strapVal);
	fthd_s2_write(dev, S2_DDR40_STRAP_CTL_2,
		(dev->ddrSpeed == 450) ? 0x108307u : 0x108286u);
	fthd_s2_write(dev, S2_DDR40_STRAP_CTL, 0x2159559);

	for (i = 0; i < 10000; i++) {
		if ((fthd_s2_read(dev, S2_DDR40_STRAP_STATUS) & 0x1) != 0)
			break;
		spin(10);
	}
	if (i >= 10000) {
		FTHD_ERROR("DDR40 strap valid timeout\n");
		return B_TIMED_OUT;
	}

	/* Program DDR40 PHY PLL for operating frequency */
	uint32 divBits = ((dev->ddrSpeed * 2) < 500) ? 0x2040u : 0x0810u;
	reg = fthd_s2_read(dev, S2_DDR40_PHY_PLL_DIV) & 0xffffc700u;
	fthd_s2_write(dev, S2_DDR40_PHY_PLL_DIV, reg | divBits);

	reg = fthd_s2_read(dev, S2_DDR40_PHY_PLL_CFG) & 0xfffffffdu;
	fthd_s2_write(dev, S2_DDR40_PHY_PLL_CFG, reg);

	for (i = 0; i < 100; i++) {
		if ((fthd_s2_read(dev, S2_DDR40_PHY_PLL_STATUS)
				& S2_DDR40_PHY_PLL_STATUS_LOCKED) != 0) {
			break;
		}
		spin(1);
	}
	if (i >= 100) {
		FTHD_ERROR("DDR40 operating PLL lock timeout\n");
		return B_TIMED_OUT;
	}

	/* DDR40 VDL calibration */
	fthd_s2_write(dev, S2_DDR40_PHY_VDL_CTL, 0);
	fthd_s2_write(dev, S2_DDR40_PHY_VDL_CTL, 0x103);
	for (i = 0; i < 100; i++) {
		reg = fthd_s2_read(dev, S2_DDR40_PHY_VDL_STATUS);
		if ((reg & 0x1) != 0)
			break;
		spin(1);
	}

	fthd_s2_write(dev, S2_DDR40_PHY_VDL_CTL, 0);
	fthd_s2_write(dev, S2_DDR40_PHY_VDL_CTL, 0);
	fthd_s2_write(dev, S2_DDR40_PHY_VDL_CTL, 0x200);
	for (i = 0; i < 1000; i++) {
		reg = fthd_s2_read(dev, S2_DDR40_PHY_VDL_STATUS);
		if ((reg & 0x1) != 0)
			break;
		spin(1);
	}

	uint32 stepSize;
	if ((reg & 0x2) != 0) {
		stepSize = (reg & S2_DDR40_PHY_VDL_STEP_MASK)
			>> S2_DDR40_PHY_VDL_STEP_SHIFT;
	} else {
		uint32 periodPs = 1000000u / dev->ddrSpeed;
		stepSize = (uint32)(((uint64)periodPs * 0x4ec4ec4fu) >> 22);
	}

	uint32 vdlFine = fthd_s2_read(dev, S2_DDR40_PHY_VDL_CHAN_STATUS);
	if ((vdlFine & 2) == 0) {
		vdlFine = ((vdlFine >> 8) & 0x3f) | 0x10100u;
		fthd_s2_write(dev, S2_DDR40_PHY_VDL_OVR_FINE, vdlFine);

		uint32 vdlCoarse = 0x10000u;
		uint32 s = stepSize >> 4;
		s += s * 2;
		if (s > 10)
			vdlCoarse = (((s + 118) >> 1) & 0x3f) | 0x10000u;
		fthd_s2_write(dev, S2_DDR40_PHY_VDL_OVR_COARSE, vdlCoarse);
	}

	/* Virtual VTT and PVT compensation */
	fthd_s2_write(dev, S2_DDR40_PHY_VTT_CONNECTIONS, 0x1cf7fff);
	fthd_s2_write(dev, S2_DDR40_PHY_VTT_OVERRIDE, 0x77fff);
	fthd_s2_write(dev, S2_DDR40_PHY_VTT_CTL, 0x4);

	fthd_s2_write(dev, S2_DDR40_PHY_ZQ_PVT_COMP_CTL, 0xc0fff);
	fthd_s2_write(dev, S2_DDR40_PHY_DRV_PAD_CTL, 0x2);
	fthd_s2_write(dev, S2_DDR40_WL_DRV_PAD_CTL, 0x2);

	uint32 periodPs = 1000000u / dev->ddrSpeed;
	uint32 rdDelay = 4;
	if (periodPs >= 400) {
		if (periodPs > 900)
			rdDelay = 1;
		rdDelay += 5;
	}

	fthd_s2_write(dev, S2_DDR40_WL_RD_DATA_DLY, rdDelay);
	fthd_s2_write(dev, S2_DDR40_WL_READ_CTL, 0x2);
	fthd_s2_write(dev, S2_DDR40_WL_WR_PREAMBLE_MODE, 0x3);

	reg = fthd_s2_read(dev, S2_DDR40_WL_IDLE_PAD_CTL);
	fthd_s2_write(dev, S2_DDR40_WL_IDLE_PAD_CTL, reg & 0xff0fffffu);
	spin(500);

	fthd_s2_write(dev, S2_DDR_2004, 0);
	snooze(10000);

	fthd_s2_write(dev, S2_DDR_2014, 0xab0a);
	status = wait_s2_ddr_ready(dev, 10000, 10);
	if (status != B_OK)
		return status;

	snooze(10000);

	fthd_s2_write(dev, S2_REG_3204, 0);
	uint32 memMask = (dev->ddrModel == 2) ? 0x0fffffffu : 0x1fffffffu;
	fthd_s2_write(dev, S2_REG_3208, memMask);
	fthd_s2_write(dev, S2_REG_3200, 0x1040);

	status = s2_ddr_rewrite_mode_regs(dev);
	if (status != B_OK)
		return status;

	fthd_s2_write(dev, S2_DDR_2014, 0x20000);
	fthd_s2_write(dev, S2_DDR_2008, 1);

	return B_OK;
}


static uint32
s2_ddr_verify_mem(FthdDevice* dev, uint32 wordCount)
{
	uint32 seed = 0x12345678u;
	for (uint32 i = 0; i < wordCount; i++)
		fthd_mem_write(dev, i * 4, lcg_next(&seed));

	seed = 0x12345678u;
	uint32 failedBits = 0;
	for (uint32 i = 0; i < wordCount; i++) {
		uint32 expected = lcg_next(&seed);
		uint32 actual = fthd_mem_read(dev, i * 4);
		failedBits |= expected ^ actual;
	}

	return (failedBits & 0xffffu) | ((failedBits >> 16) & 0xffffu);
}


void
fthd_hw_disable_aspm(FthdDevice* dev)
{
	uint8 capOffset = 0;
	if (dev->pci->find_pci_capability(dev->pciDevice, PCI_cap_id_pcie,
			&capOffset) != B_OK) {
		return;
	}

	/* PCIe Link Control is at capability offset + 0x10; bits 0..1 = ASPM, bit 8 = Clock PM */
	uint16 linkCtrl = dev->pci->read_pci_config(dev->pciDevice,
		capOffset + 0x10, 2);
	uint16 newCtrl = linkCtrl & ~((uint16)0x0103);
	if (newCtrl != linkCtrl) {
		dev->pci->write_pci_config(dev->pciDevice, capOffset + 0x10, 2,
			newCtrl);
		FTHD_TRACE("disabled PCIe ASPM/CLKPM (0x%04x -> 0x%04x)\n",
			linkCtrl, newCtrl);
	}
}


void
fthd_hw_irq_enable(FthdDevice* dev)
{
	MutexLocker workerLocker(dev->irqWorkerLock);
	atomic_set(&dev->irqEnabled, 1);
	fthd_isp_write(dev, ISP_IRQ_ENABLE, 0xf8);
	dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_MASK, 4,
		FTHD_PCI_CFG_IRQ_ENABLE_BIT);
}


void
fthd_hw_irq_disable(FthdDevice* dev)
{
	atomic_set(&dev->irqEnabled, 0);
	fthd_isp_write(dev, ISP_IRQ_ENABLE, 0);
	dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_MASK, 4, 0);

	/* Synchronize with any in-flight IRQ worker burst so it cannot touch
	 * channels or unmask PCI interrupts after this returns. */
	MutexLocker workerLocker(dev->irqWorkerLock);
	dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_MASK, 4, 0);
}


status_t
fthd_hw_init(FthdDevice* dev)
{
	status_t status = s2_init_pcie_link(dev);
	if (status != B_OK)
		return status;

	status = s2_init_ddr_controller(dev);
	if (status != B_OK)
		return status;

	uint32 failedBits = s2_ddr_verify_mem(dev, FTHD_S2_DDR_VERIFY_WORDS);
	if (failedBits != 0) {
		FTHD_ERROR("S2 DDR verification reported bit errors: 0x%04" B_PRIx32
			"\n", failedBits);
	} else {
		FTHD_TRACE("S2 DDR verification succeeded\n");
	}

	fthd_s2_write(dev, S2_REG_D108, 0x8);
	fthd_s2_write(dev, S2_REG_D104, 0xc);
	fthd_isp_write(dev, ISP_REG_40004, 0);

	return B_OK;
}


void
fthd_hw_deinit(FthdDevice* dev)
{
	fthd_isp_write(dev, ISP_IRQ_DOORBELL, 0);
	fthd_hw_irq_disable(dev);
}
