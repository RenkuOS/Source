/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Register definitions of the RTL8852B (802.11ax generation "AX", PCIe),
 * taken from Linux v7.3.9 (commit d88db0afbbce),
 * drivers/net/wireless/realtek/rtw89/reg.h, pci.h, core.h and mac.h. Those
 * files are licensed GPL-2.0 OR BSD-3-Clause; they are used here under
 * BSD-3-Clause. Only the definitions this driver uses are kept, with the
 * names and values they have there; the comment after each group gives
 * the file and line it comes from.
 */
#ifndef _IF_RTWX_REG_H_
#define _IF_RTWX_REG_H_


#include "rtwx_bits.h"


/* What a read returns when the chip is not there (core.h:51-52) */
#define RTW89_R32_EA 0xEAEAEAEA
#define RTW89_R32_DEAD 0xDEADBEEF

/*
 * The MMIO window rtw89 uses is BAR 2 (pci.c:3365, rtw89_pci_setup_mapping).
 * Registers from R_AX_CMAC_REG_START to R_AX_CMAC_REG_END are read through
 * rtw89_pci_ops_read32_cmac(), which writes R_AX_CK_EN when the read comes
 * back dead (pci.c:1998-2054, mac.h:586-589).
 */
#define R_AX_CMAC_REG_START 0xC000				/* reg.h:2143 */
#define R_AX_CMAC_REG_END 0xFFFF				/* reg.h:3771 */
#define MAC_REG_POOL_COUNT 10					/* mac.h:586 */

/* System and power control (reg.h:8-52) */
#define R_AX_SYS_WL_EFUSE_CTRL 0x000A
#define B_AX_AUTOLOAD_SUS BIT(5)

#define R_AX_SYS_ISO_CTRL 0x0000
#define B_AX_PWC_EV2EF_B15 BIT(15)
#define B_AX_PWC_EV2EF_B14 BIT(14)
#define B_AX_ISO_EB2CORE BIT(8)

#define R_AX_SYS_FUNC_EN 0x0002
#define B_AX_FEN_BB_GLB_RSTN BIT(1)
#define B_AX_FEN_BBRSTB BIT(0)

#define R_AX_SYS_PW_CTRL 0x0004
#define B_AX_DIS_WLBT_PDNSUSEN_SOPC BIT(18)
#define B_AX_RDY_SYSPWR BIT(17)
#define B_AX_EN_WLON BIT(16)
#define B_AX_APDM_HPDN BIT(15)
#define B_AX_AFSM_PCIE_SUS_EN BIT(12)
#define B_AX_AFSM_WLSUS_EN BIT(11)
#define B_AX_APFM_SWLPS BIT(10)
#define B_AX_APFM_OFFMAC BIT(9)
#define B_AX_APFN_ONMAC BIT(8)

#define R_AX_SYS_CLK_CTRL 0x0008
#define B_AX_CPU_CLK_EN BIT(14)

#define R_AX_SYS_SWR_CTRL1 0x0010
#define B_AX_SYM_CTRL_SPS_PWMFREQ BIT(10)

#define R_AX_SYS_ADIE_PAD_PWR_CTRL 0x0018
#define B_AX_SYM_PADPDN_WL_PTA_1P3 BIT(6)
#define B_AX_SYM_PADPDN_WL_RFC_1P3 BIT(5)

#define R_AX_AFE_LDO_CTRL 0x0020
#define B_AX_AON_OFF_PC_EN BIT(23)

/* Efuse access (reg.h:63-72) */
#define R_AX_EFUSE_CTRL 0x0030
#define B_AX_EF_RDY BIT(29)
#define B_AX_EF_ADDR_MASK GENMASK(26, 16)

#define R_AX_EFUSE_CTRL_1_V1 0x0038
#define B_AX_EF_BURST BIT(19)

/* GPIO 9, the rfkill input of the 8852B (reg.h:111-118) */
#define R_AX_GPIO_EXT_CTRL 0x0060
#define B_AX_GPIO_MOD_9 BIT(25)
#define B_AX_GPIO_IO_SEL_9 BIT(17)
#define B_AX_GPIO_IN_9 BIT(1)

/* reg.h:120-181 */
#define R_AX_SYS_SDIO_CTRL 0x0070
#define B_AX_PCIE_CALIB_EN_V1 BIT(12)

#define R_AX_PLATFORM_ENABLE 0x0088
#define B_AX_AXIDMA_EN BIT(3)
#define B_AX_APB_WRAP_EN BIT(2)
#define B_AX_WCPU_EN BIT(1)
#define B_AX_PLATFORM_EN BIT(0)

#define R_AX_WLLPS_CTRL 0x0090
#define B_AX_DIS_WLBT_LPSEN_LOPC BIT(1)
#define SW_LPS_OPTION 0x0001A0B2

#define R_AX_SCOREBOARD 0x00AC
#define MAC_AX_NOTIFY_TP_MAJOR 0x81
#define MAC_AX_NOTIFY_PWR_MAJOR 0x80

#define R_AX_PMC_DBG_CTRL2 0x00CC
#define B_AX_SYSON_DIS_PMCR_AX_WRMSK BIT(2)

/* Chip version (reg.h:195-198) */
#define R_AX_SYS_CFG1 0x00F0
#define B_AX_CHIP_VER_MASK GENMASK(15, 12)

#define R_AX_SYS_STATUS1 0x00F4

/* WCPU halt mailboxes and firmware download state (reg.h:210-250) */
#define R_AX_HALT_H2C_CTRL 0x0160
#define R_AX_HALT_H2C 0x0168
#define R_AX_HALT_C2H_CTRL 0x0164
#define R_AX_HALT_C2H 0x016C

#define R_AX_WCPU_FW_CTRL 0x01E0
#define B_AX_WCPU_FWDL_STS_MASK GENMASK(7, 5)
#define B_AX_FWDL_PATH_RDY BIT(2)
#define B_AX_H2C_PATH_RDY BIT(1)
#define B_AX_WCPU_FWDL_EN BIT(0)

#define R_AX_BOOT_REASON 0x01E6
#define B_AX_BOOT_REASON_MASK GENMASK(2, 0)

#define R_AX_UDM0 0x01F0
#define R_AX_UDM1 0x01F4
#define R_AX_UDM2 0x01F8

/* Switching regulators (reg.h:253-268) */
#define R_AX_SPS_DIG_ON_CTRL0 0x0200
#define B_AX_REG_ZCDC_H_MASK GENMASK(18, 17)

#define R_AX_SPS_ANA_ON_CTRL2 0x0228
#define RTL8852B_RFE_05_SPS_ANA 0x4A82

/* Indirect access to the XTAL SI registers (reg.h:270-280) */
#define R_AX_WLAN_XTAL_SI_CTRL 0x0270
#define B_AX_WL_XTAL_SI_CMD_POLL BIT(31)
#define B_AX_WL_XTAL_SI_MODE_MASK GENMASK(25, 24)
#define XTAL_SI_NORMAL_WRITE 0x00
#define XTAL_SI_NORMAL_READ 0x01
#define B_AX_WL_XTAL_SI_BITMASK_MASK GENMASK(23, 16)
#define B_AX_WL_XTAL_SI_DATA_MASK GENMASK(15, 8)
#define B_AX_WL_XTAL_SI_ADDR_MASK GENMASK(7, 0)

/* Pin multiplexing of GPIO 9 and EESK (reg.h:299-311) */
#define R_AX_GPIO8_15_FUNC_SEL 0x02D4
#define B_AX_PINMUX_GPIO9_FUNC_SEL_MASK GENMASK(7, 4)

#define R_AX_EECS_EESK_FUNC_SEL 0x02D8
#define B_AX_PINMUX_EESK_FUNC_SEL_MASK GENMASK(7, 4)
#define PINMUX_EESK_FUNC_SEL_BT_LOG 0x1

/* reg.h:322-323 */
#define R_AX_WLRF_CTRL 0x02F0
#define B_AX_AFC_AFEDIG BIT(17)

/* Power state of the MAC (reg.h:329-334) */
#define R_AX_IC_PWR_STATE 0x03F0
#define B_AX_WHOLE_SYS_PWR_STE_MASK GENMASK(25, 16)
#define B_AX_WLMAC_PWR_STE_MASK GENMASK(9, 8)
#define MAC_AX_MAC_OFF 0
#define MAC_AX_MAC_ON 1
#define MAC_AX_MAC_LPS 2

/* reg.h:340-344 */
#define R_AX_SPS_DIG_OFF_CTRL0 0x0400
#define B_AX_R1_L1_MASK GENMASK(7, 6)
#define B_AX_C3_L1_MASK GENMASK(5, 4)
#define B_AX_C2_L1_MASK GENMASK(3, 2)
#define B_AX_C1_L1_MASK GENMASK(1, 0)

/* DMAC function enable (reg.h:553-570) */
#define R_AX_DMAC_FUNC_EN 0x8400
#define B_AX_MAC_FUNC_EN BIT(30)
#define B_AX_DMAC_FUNC_EN BIT(29)
#define B_AX_MPDU_PROC_EN BIT(28)
#define B_AX_WD_RLS_EN BIT(27)
#define B_AX_DLE_WDE_EN BIT(26)
#define B_AX_TXPKT_CTRL_EN BIT(25)
#define B_AX_STA_SCH_EN BIT(24)
#define B_AX_DLE_PLE_EN BIT(23)
#define B_AX_PKT_BUF_EN BIT(22)
#define B_AX_DMAC_TBL_EN BIT(21)
#define B_AX_PKT_IN_EN BIT(20)
#define B_AX_DLE_CPUIO_EN BIT(19)
#define B_AX_DISPATCHER_EN BIT(18)
#define B_AX_BBRPT_EN BIT(17)
#define B_AX_MAC_SEC_EN BIT(16)
#define B_AX_DMACREG_GCKEN BIT(15)

/* CMAC function and clock enable (reg.h:2145-2161) */
#define R_AX_CMAC_FUNC_EN 0xC000
#define B_AX_CMAC_EN BIT(30)
#define B_AX_CMAC_TXEN BIT(29)
#define B_AX_CMAC_RXEN BIT(28)
#define B_AX_FORCE_CMACREG_GCKEN BIT(15)
#define B_AX_PHYINTF_EN BIT(5)
#define B_AX_CMAC_DMA_EN BIT(4)
#define B_AX_PTCLTOP_EN BIT(3)
#define B_AX_SCHEDULER_EN BIT(2)
#define B_AX_TMAC_EN BIT(1)
#define B_AX_RMAC_EN BIT(0)

#define R_AX_CK_EN 0xC004
#define B_AX_CMAC_ALLCKEN GENMASK(31, 0)

/* XTAL SI registers and fields (mac.h:1690-1722) */
#define XTAL_SI_XTAL_XMD_2 0x24
#define XTAL_SI_LDO_LPS GENMASK(6, 4)
#define XTAL_SI_XTAL_XMD_4 0x26
#define XTAL_SI_LPS_CAP GENMASK(3, 0)
#define XTAL_SI_CV 0x41
#define XTAL_SI_ACV_MASK GENMASK(3, 0)
#define XTAL_SI_LOW_ADDR 0x62
#define XTAL_SI_LOW_ADDR_MASK GENMASK(7, 0)
#define XTAL_SI_CTRL 0x63
#define XTAL_SI_MODE_SEL_MASK GENMASK(7, 6)
#define XTAL_SI_RDY BIT(5)
#define XTAL_SI_HIGH_ADDR_MASK GENMASK(2, 0)
#define XTAL_SI_READ_VAL 0x7A
#define XTAL_SI_WL_RFC_S0 0x80
#define XTAL_SI_RF00 BIT(0)
#define XTAL_SI_WL_RFC_S1 0x81
#define XTAL_SI_RF10 BIT(0)
#define XTAL_SI_ANAPAR_WL 0x90
#define XTAL_SI_SRAM2RFC BIT(7)
#define XTAL_SI_GND_SHDN_WL BIT(6)
#define XTAL_SI_SHDN_WL BIT(5)
#define XTAL_SI_RFC2RF BIT(4)
#define XTAL_SI_OFF_EI BIT(3)
#define XTAL_SI_OFF_WEI BIT(2)
#define XTAL_SI_PON_EI BIT(1)
#define XTAL_SI_PON_WEI BIT(0)
#define XTAL_SI_SRAM_CTRL 0xA1
#define XTAL_SI_SRAM_DIS BIT(1)
#define FULL_BIT_MASK GENMASK(7, 0)

/* Chip cut version A (core.h:202, enum rtw89_cv) */
#define CHIP_CAV 0

/* Interrupt mask and status (pci.h:162-165, 183, 213, 258, 263) */
#define R_AX_HIMR0 0x01A0
#define B_AX_WDT_TIMEOUT_INT_EN BIT(22)
#define B_AX_HALT_C2H_INT_EN BIT(21)
#define R_AX_HISR0 0x01A4
#define R_AX_PCIE_HIMR00 0x10B0
#define R_AX_PCIE_HISR00 0x10B4
#define R_AX_PCIE_HIMR10 0x13B0
#define R_AX_PCIE_HISR10 0x13B4

/* Ring indexes (pci.h:539-559) */
#define R_AX_RXQ_RXBD_IDX 0x1050
#define R_AX_RPQ_RXBD_IDX 0x1054
#define R_AX_ACH0_TXBD_IDX 0x1058
#define R_AX_ACH1_TXBD_IDX 0x105C
#define R_AX_ACH2_TXBD_IDX 0x1060
#define R_AX_ACH3_TXBD_IDX 0x1064
#define R_AX_CH8_TXBD_IDX 0x1078 /* Management Queue band 0 */
#define R_AX_CH9_TXBD_IDX 0x107C /* HI Queue band 0 */
#define R_AX_CH12_TXBD_IDX 0x1080 /* FWCMD Queue */
#define TXBD_HW_IDX_MASK GENMASK(27, 16)
#define TXBD_HOST_IDX_MASK GENMASK(11, 0)

/* Ring base addresses (pci.h:561-562, 585-590) */
#define R_AX_ACH0_TXBD_DESA_L 0x1110
#define R_AX_ACH0_TXBD_DESA_H 0x1114
#define R_AX_CH12_TXBD_DESA_L 0x1160
#define R_AX_CH12_TXBD_DESA_H 0x1164
#define R_AX_RXQ_RXBD_DESA_L 0x1100
#define R_AX_RXQ_RXBD_DESA_H 0x1104
#define R_AX_RPQ_RXBD_DESA_L 0x1108
#define R_AX_RPQ_RXBD_DESA_H 0x110C

/* Ring sizes, 16-bit registers (pci.h:621-637) */
#define B_AX_DESC_NUM_MSK GENMASK(11, 0)
#define R_AX_RXQ_RXBD_NUM 0x1020
#define R_AX_RPQ_RXBD_NUM 0x1022
#define R_AX_ACH0_TXBD_NUM 0x1024
#define R_AX_CH12_TXBD_NUM 0x1038

/* PCIe DMA engine (pci.h:673-683) */
#define R_AX_PCIE_INIT_CFG1 0x1000
#define B_AX_RXBD_MODE BIT(18)
#define B_AX_RXHCI_EN BIT(13)
#define B_AX_TXHCI_EN BIT(11)

/* pci.h:693-718 */
#define R_AX_PCIE_DMA_STOP1 0x1010
#define B_AX_STOP_PCIEIO BIT(20)
#define B_AX_STOP_WPDMA BIT(19)
#define B_AX_STOP_CH12 BIT(18)
#define B_AX_STOP_CH9 BIT(17)
#define B_AX_STOP_CH8 BIT(16)
#define B_AX_STOP_ACH3 BIT(11)
#define B_AX_STOP_ACH2 BIT(10)
#define B_AX_STOP_ACH1 BIT(9)
#define B_AX_STOP_ACH0 BIT(8)
#define B_AX_STOP_RPQ BIT(1)
#define B_AX_STOP_RXQ BIT(0)
#define B_AX_TX_STOP1_MASK_V1 (B_AX_STOP_ACH0 | B_AX_STOP_ACH1 | \
	B_AX_STOP_ACH2 | B_AX_STOP_ACH3 | \
	B_AX_STOP_CH8 | B_AX_STOP_CH9 | \
	B_AX_STOP_CH12)

/* pci.h:750-774 */
#define R_AX_PCIE_DMA_BUSY1 0x101C
#define B_AX_PCIEIO_RX_BUSY BIT(22)
#define B_AX_PCIEIO_TX_BUSY BIT(21)
#define B_AX_PCIEIO_BUSY BIT(20)
#define B_AX_WPDMA_BUSY BIT(19)
#define B_AX_CH12_BUSY BIT(18)
#define B_AX_CH9_BUSY BIT(17)
#define B_AX_CH8_BUSY BIT(16)
#define B_AX_ACH3_BUSY BIT(11)
#define B_AX_ACH2_BUSY BIT(10)
#define B_AX_ACH1_BUSY BIT(9)
#define B_AX_ACH0_BUSY BIT(8)
#define B_AX_RPQ_BUSY BIT(1)
#define B_AX_RXQ_BUSY BIT(0)
#define DMA_BUSY1_CHECK_V1 (B_AX_ACH0_BUSY | B_AX_ACH1_BUSY | B_AX_ACH2_BUSY | \
	B_AX_ACH3_BUSY | B_AX_CH8_BUSY | B_AX_CH9_BUSY | \
	B_AX_CH12_BUSY)


/*
 * Stage 1c, PCI: what rtw89_pci_ops_mac_pre_init_ax() and the ring set up
 * of the 8852B touch.
 */

/* reg.h:30, 121-130 */
#define B_AX_PSUS_OFF_CAPC_EN BIT(14)			/* in R_AX_SYS_PW_CTRL */
#define B_AX_PCIE_DIS_L2_CTRL_LDO_HCI BIT(15)	/* in R_AX_SYS_SDIO_CTRL */
#define B_AX_PCIE_DIS_WLSUS_AFT_PDN BIT(14)		/* in R_AX_SYS_SDIO_CTRL */
#define R_AX_HCI_OPT_CTRL 0x0074
#define BIT_WAKE_CTRL BIT(5)

/* MDIO access to the PCIe PHY (pci.h:10-57, 74-75, 177-180) */
#define MDIO_PG0_G1 0
#define MDIO_PG1_G1 1
#define MDIO_PG0_G2 2
#define MDIO_PG1_G2 3
#define RAC_REG_REV2 0x1B
#define BAC_CMU_EN_DLY_MASK GENMASK(15, 12)
#define PCIE_DPHY_DLY_25US 0x1
#define RAC_REG_FLD_0 0x1D
#define BAC_AUTOK_N_MASK GENMASK(3, 2)
#define PCIE_AUTOK_4 0x3
#define RAC_CTRL_PPR_V1 0x30
#define B_AX_CALIB_EN BIT(13)
#define R_AX_MDIO_WDATA 0x10A4
#define R_AX_MDIO_RDATA 0x10A6
#define R_AX_MDIO_CFG 0x10A0
#define B_AX_MDIO_PHY_ADDR_MASK GENMASK(13, 12)
#define B_AX_MDIO_RFLAG BIT(9)
#define B_AX_MDIO_WFLAG BIT(8)

/* pci.h:1168-1169, enum rtw89_pcie_phy */
#define PCIE_PHY_GEN1 0
#define PCIE_PHY_GEN2 1

/* PCI configuration space, vendor part (pci.h:1140-1157) */
#define RTW89_PCIE_PHY_RATE 0x82
#define RTW89_PCIE_PHY_RATE_MASK GENMASK(1, 0)
#define RTW89_PCIE_L1_CTRL 0x0719
#define RTW89_PCIE_BIT_EN_64BITS BIT(5)
#define RTW89_PCIE_BIT_L1 BIT(3)

/* More of R_AX_PCIE_INIT_CFG1 (pci.h:674-687) */
#define B_AX_PCIE_RXRST_KEEP_REG BIT(23)
#define B_AX_PCIE_TXRST_KEEP_REG BIT(22)
#define B_AX_PCIE_MAX_RXDMA_MASK GENMASK(16, 14)
#define B_AX_LATENCY_CONTROL BIT(12)
#define B_AX_PCIE_MAX_TXDMA_MASK GENMASK(10, 8)
#define B_AX_RST_BDRAM BIT(3)

/* pci.h:895-901 */
#define R_AX_PCIE_INIT_CFG2 0x1004
#define B_AX_WD_ITVL_IDLE GENMASK(27, 24)
#define B_AX_WD_ITVL_ACT GENMASK(19, 16)
#define R_AX_PCIE_PS_CTRL 0x1008
#define B_AX_L1OFF_PWR_OFF_EN BIT(5)

/* Ring index clear (pci.h:726-742) */
#define R_AX_TXBD_RWPTR_CLR1 0x1014
#define B_AX_CLR_CH12_IDX BIT(10)
#define B_AX_CLR_CH9_IDX BIT(9)
#define B_AX_CLR_CH8_IDX BIT(8)
#define B_AX_CLR_ACH3_IDX BIT(3)
#define B_AX_CLR_ACH2_IDX BIT(2)
#define B_AX_CLR_ACH1_IDX BIT(1)
#define B_AX_CLR_ACH0_IDX BIT(0)
#define R_AX_RXBD_RWPTR_CLR 0x1018
#define B_AX_CLR_RPQ_IDX BIT(1)
#define B_AX_CLR_RXQ_IDX BIT(0)

/* The other TX channels of the 8852B (pci.h:563-580, 626-634) */
#define R_AX_ACH1_TXBD_DESA_L 0x1118
#define R_AX_ACH2_TXBD_DESA_L 0x1120
#define R_AX_ACH3_TXBD_DESA_L 0x1128
#define R_AX_CH8_TXBD_DESA_L 0x1150
#define R_AX_CH9_TXBD_DESA_L 0x1158
#define R_AX_ACH1_TXBD_NUM 0x1026
#define R_AX_ACH2_TXBD_NUM 0x1028
#define R_AX_ACH3_TXBD_NUM 0x102A
#define R_AX_CH8_TXBD_NUM 0x1034
#define R_AX_CH9_TXBD_NUM 0x1036

/* BD RAM partition (pci.h:643-671) */
#define R_AX_ACH0_BDRAM_CTRL 0x1200
#define R_AX_ACH1_BDRAM_CTRL 0x1204
#define R_AX_ACH2_BDRAM_CTRL 0x1208
#define R_AX_ACH3_BDRAM_CTRL 0x120C
#define R_AX_CH8_BDRAM_CTRL 0x1220
#define R_AX_CH9_BDRAM_CTRL 0x1224
#define R_AX_CH12_BDRAM_CTRL 0x1228
#define BDRAM_SIDX_MASK GENMASK(7, 0)
#define BDRAM_MAX_MASK GENMASK(15, 8)
#define BDRAM_MIN_MASK GENMASK(23, 16)

/* pci.h:938-953, reg.h:418-423 */
#define R_AX_LBC_WATCHDOG 0x11D8
#define B_AX_LBC_TIMER GENMASK(7, 4)
#define B_AX_LBC_FLAG BIT(1)
#define B_AX_LBC_EN BIT(0)
#define R_AX_PCIE_EXP_CTRL 0x13F0
#define B_AX_MAX_TAG_NUM GENMASK(18, 16)
#define B_AX_SIC_EN_FORCE_CLKREQ BIT(4)
#define R_AX_PCIE_DBG_CTRL 0x11C0
#define B_AX_ASFF_FULL_NO_STK BIT(1)
#define B_AX_EN_STUCK_DBG BIT(0)

/* reg.h:704-705, 1793-1794 */
#define R_AX_TX_ADDRESS_INFO_MODE_SETTING 0x8810
#define B_AX_HOST_ADDR_INFO_8B_SEL BIT(0)
#define R_AX_PKTIN_SETTING 0x9A00
#define B_AX_WD_ADDR_INFO_LENGTH BIT(1)

/*
 * The 8852B values of struct rtw89_pci_info (rtw8852be.c:12-35), as the
 * enum values of pci.h:1208-1290 encode them.
 */
#define MAC_AX_TX_BURST_2048B 7
#define MAC_AX_RX_BURST_128B 3
#define MAC_AX_WD_DMA_INTVL_256NS 1
#define MAC_AX_TAG_NUM_8 7
#define MAC_AX_LBC_TMR_2MS 8

/* Buffer descriptors (pci.h:1122-1131, 1466-1534) */
#define RTW89_PCI_TXBD_NUM_MAX 256
#define RTW89_PCI_RX_BUF_SIZE (11454 + 40 + 4)
#define RTW89_PCI_POLL_BDRAM_RST_CNT 100
#define RTW89_PCI_MULTITAG 8
#define RTW89_PCI_TXBD_OPT_LS BIT(14)


/*
 * Stage 1c, firmware: the DMAC pre-init for the download, the download
 * itself and the H2C/C2H registers.
 */

/* reg.h:547-582 */
#define R_AX_HCI_FUNC_EN 0x8380
#define B_AX_HCI_RXDMA_EN BIT(1)
#define B_AX_HCI_TXDMA_EN BIT(0)
#define R_AX_DMAC_CLK_EN 0x8404
#define B_AX_DLE_WDE_CLK_EN BIT(26)
#define B_AX_DLE_PLE_CLK_EN BIT(23)
#define B_AX_DISPATCHER_CLK_EN BIT(18)

/* reg.h:354-355 */
#define R_AX_SEC_CTRL 0x0C00
#define B_AX_SEC_IDMEM_SIZE_CONFIG_MASK GENMASK(17, 16)

/* Data link engine: WDE and PLE (reg.h:1159-1162, 1373-1402, 1577-1599) */
#define R_AX_WDE_PKTBUF_CFG 0x8C08
#define B_AX_WDE_FREE_PAGE_NUM_MASK GENMASK(28, 16)
#define B_AX_WDE_START_BOUND_MASK GENMASK(13, 8)
#define B_AX_WDE_PAGE_SEL_MASK GENMASK(1, 0)
#define R_AX_PLE_PKTBUF_CFG 0x9008
#define B_AX_PLE_FREE_PAGE_NUM_MASK GENMASK(28, 16)
#define B_AX_PLE_START_BOUND_MASK GENMASK(13, 8)
#define B_AX_PLE_PAGE_SEL_MASK GENMASK(1, 0)
#define B_AX_WDE_MAX_SIZE_MASK GENMASK(27, 16)
#define B_AX_WDE_MIN_SIZE_MASK GENMASK(11, 0)
#define R_AX_WDE_QTA0_CFG 0x8C40
#define R_AX_WDE_QTA1_CFG 0x8C44
#define R_AX_WDE_QTA3_CFG 0x8C4C
#define R_AX_WDE_QTA4_CFG 0x8C50
#define R_AX_WDE_INI_STATUS 0x8D00
#define WDE_MGN_INI_RDY (BIT(1) | BIT(0))
#define B_AX_PLE_MAX_SIZE_MASK GENMASK(27, 16)
#define B_AX_PLE_MIN_SIZE_MASK GENMASK(11, 0)
#define R_AX_PLE_QTA0_CFG 0x9040
#define R_AX_PLE_INI_STATUS 0x9100
#define PLE_MGN_INI_RDY (BIT(1) | BIT(0))

/* PLE quota registers 0-10 are consecutive (reg.h:1579-1593) */
#define RTWX_PLE_QTA_CFG(n) (R_AX_PLE_QTA0_CFG + 4 * (n))

/* mac.h:597-614 */
#define DLE_BOUND_UNIT (8 * 1024)
#define RTW89_WDE_PG_64 64
#define RTW89_PLE_PG_128 128
#define S_AX_WDE_PAGE_SEL_64 0
#define S_AX_PLE_PAGE_SEL_128 1

/* HCI flow control (reg.h:1086-1096) */
#define R_AX_HCI_FC_CTRL 0x8A00
#define B_AX_HCI_FC_CH12_FULL_COND_MASK GENMASK(11, 10)
#define B_AX_HCI_FC_CH12_EN BIT(3)
#define B_AX_HCI_FC_EN BIT(0)
#define R_AX_CH_PAGE_CTRL 0x8A04
#define B_AX_PREC_PAGE_CH12_MASK GENMASK(24, 16)

/* H2C and C2H registers (reg.h:533-543, 246-251) */
#define R_AX_H2CREG_DATA0 0x8140
#define R_AX_C2HREG_DATA0 0x8150
#define R_AX_H2CREG_CTRL 0x8160
#define B_AX_H2CREG_TRIGGER BIT(0)
#define R_AX_C2HREG_CTRL 0x8164
#define B_AX_UDM1_HALMAC_C2H_ENQ_CNT_MASK GENMASK(15, 12)
#define B_AX_UDM1_HALMAC_H2C_DEQ_CNT_MASK GENMASK(11, 8)
#define R_AX_UDM3 0x01FC

/* Firmware debug (reg.h:103-108, 164, 199, 551; mac.h:675, 683) */
#define R_AX_DBG_CTRL 0x0058
#define B_AX_DBG_SEL1 GENMASK(23, 16)
#define B_AX_DBG_SEL0 GENMASK(7, 0)
#define R_AX_DBG_PORT_SEL 0x00C0
#define B_AX_SEL_0XC0_MASK GENMASK(17, 16)		/* in R_AX_SYS_STATUS1 */
#define R_AX_BOOT_DBG 0x83F0
#define FW_PROG_CNTR_DBG_SEL 0xF2
#define MAC_DBG_SEL 1


#endif	/* _IF_RTWX_REG_H_ */
