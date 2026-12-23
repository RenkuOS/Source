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
#define B_AX_TOGGLE BIT(31)
#define B_MAC_AX_SB_FW_MASK GENMASK(30, 24)
#define B_MAC_AX_SB_DRV_MASK GENMASK(23, 0)
#define B_MAC_AX_BTGS1_NOTIFY BIT(0)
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
#define XTAL_SI_XTAL_SC_XI 0x04
#define XTAL_SI_XTAL_SC_XO 0x05
#define B_AX_XTAL_SC_MASK GENMASK(6, 0)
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


/*
 * Stage 2a, MAC init: what rtw89_mac_init() and rtw89_core_start() write
 * on an 8852B after the firmware download. Composite masks (the OR of
 * several bits in reg.h) are given as their value, with the line of the
 * reg.h definition they are computed from.
 */

/* reg.h:256, 324-327, 521-523; mac.h:1706-1709 */
#define B_AX_OCP_L1_MASK GENMASK(15, 13)		/* in R_AX_SPS_DIG_ON_CTRL0 */
#define B_AX_WLRF1_CTRL_7 BIT(15)				/* in R_AX_WLRF_CTRL */
#define B_AX_WLRF1_CTRL_1 BIT(9)
#define B_AX_WLRF_CTRL_7 BIT(7)
#define B_AX_WLRF_CTRL_1 BIT(1)
#define R_AX_PHYREG_SET 0x8040
#define PHYREG_SET_ALL_CYCLE 0x8
#define PHYREG_SET_XYN_CYCLE 0xE
#define XTAL_SI_RF00S_EN GENMASK(2, 0)
#define XTAL_SI_RF10S_EN GENMASK(2, 0)

/* More of R_AX_DMAC_FUNC_EN and R_AX_DMAC_CLK_EN (reg.h:554, 575-584) */
#define B_AX_DMAC_CRPRT BIT(31)
#define B_AX_WD_RLS_CLK_EN BIT(27)
#define B_AX_TXPKT_CTRL_CLK_EN BIT(25)
#define B_AX_STA_SCH_CLK_EN BIT(24)
#define B_AX_PKT_IN_CLK_EN BIT(20)
#define B_AX_DLE_CPUIO_CLK_EN BIT(19)
#define B_AX_BBRPT_CLK_EN BIT(17)
#define B_AX_MAC_SEC_CLK_EN BIT(16)

/* More of R_AX_CMAC_FUNC_EN and R_AX_CK_EN (reg.h:2147, 2162-2168) */
#define B_AX_CMAC_CRPRT BIT(31)
#define B_AX_CMAC_CKEN BIT(30)
#define B_AX_PHYINTF_CKEN BIT(5)
#define B_AX_CMAC_DMA_CKEN BIT(4)
#define B_AX_PTCLTOP_CKEN BIT(3)
#define B_AX_SCHEDULER_CKEN BIT(2)
#define B_AX_TMAC_CKEN BIT(1)
#define B_AX_RMAC_CKEN BIT(0)

/* PCIe LTR (reg.h:594-623) */
#define R_AX_LTR_CTRL_0 0x8410
#define B_AX_LTR_SPACE_IDX_MASK GENMASK(13, 12)
#define B_AX_LTR_IDLE_TIMER_IDX_MASK GENMASK(10, 8)
#define B_AX_LTR_WD_NOEMP_CHK BIT(6)
#define B_AX_LTR_EN BIT(1)
#define B_AX_LTR_HW_EN BIT(0)
#define R_AX_LTR_CTRL_1 0x8414
#define B_AX_LTR_RX1_TH_MASK GENMASK(27, 16)
#define B_AX_LTR_RX0_TH_MASK GENMASK(11, 0)
#define R_AX_LTR_IDLE_LATENCY 0x8418
#define R_AX_LTR_ACTIVE_LATENCY 0x841C
#define PCI_LTR_IDLE_TIMER_3_2MS 7
#define PCI_LTR_SPC_500US 2

/* Error interrupt masks of the DMAC and CMAC (reg.h:666-681, 2204-2218) */
#define R_AX_DMAC_ERR_IMR 0x8520
#define DMAC_ERR_IMR_EN GENMASK(31, 0)
#define R_AX_DMAC_ERR_ISR 0x8524
#define R_AX_CMAC_ERR_IMR 0xC160
#define CMAC0_ERR_IMR_EN GENMASK(31, 0)
#define R_AX_CMAC_ERR_ISR 0xC164

/* Dispatcher error masks (reg.h:707-991) */
#define R_AX_HOST_DISPATCHER_ERR_IMR 0x8850
#define B_AX_HOST_DISP_IMR_CLR 0xff0fffff		/* reg.h:738 */
#define B_AX_HOST_DISP_IMR_SET 0x0c000161		/* reg.h:766 */
#define R_AX_CPU_DISPATCHER_ERR_IMR 0x8854
#define B_AX_CPU_DISP_IMR_CLR 0xff07ffff		/* reg.h:877 */
#define B_AX_CPU_DISP_IMR_SET 0x04000062		/* reg.h:904 */
#define R_AX_OTHER_DISPATCHER_ERR_IMR 0x8858
#define B_AX_OTHER_DISP_IMR_CLR 0x3f031f1f		/* reg.h:991 */

/* HCI flow control pages (reg.h:1088-1157) */
#define B_AX_HCI_FC_WP_CH811_FULL_COND_MASK GENMASK(9, 8)	/* R_AX_HCI_FC_CTRL */
#define B_AX_HCI_FC_WP_CH07_FULL_COND_MASK GENMASK(7, 6)
#define B_AX_HCI_FC_WD_FULL_COND_MASK GENMASK(5, 4)
#define B_AX_HCI_FC_MODE_MASK GENMASK(2, 1)
#define B_AX_PREC_PAGE_CH011_MASK GENMASK(8, 0)	/* in R_AX_CH_PAGE_CTRL */
#define R_AX_ACH0_PAGE_CTRL 0x8A10
#define B_AX_GRP BIT(31)
#define B_AX_MAX_PG_MASK GENMASK(28, 16)
#define B_AX_MIN_PG_MASK GENMASK(12, 0)
#define R_AX_ACH0_PAGE_INFO 0x8A50
#define B_AX_AVAL_PG_MASK GENMASK(27, 16)
#define B_AX_USE_PG_MASK GENMASK(12, 0)
#define R_AX_PUB_PAGE_INFO3 0x8A8C
#define B_AX_G1_AVAL_PG_MASK GENMASK(28, 16)
#define B_AX_G0_AVAL_PG_MASK GENMASK(12, 0)
#define R_AX_PUB_PAGE_CTRL1 0x8A90
#define B_AX_PUBPG_G1_MASK GENMASK(28, 16)
#define B_AX_PUBPG_G0_MASK GENMASK(12, 0)
#define R_AX_PUB_PAGE_CTRL2 0x8A94
#define B_AX_PUBPG_ALL_MASK GENMASK(12, 0)
#define R_AX_PUB_PAGE_INFO1 0x8A98
#define B_AX_G1_USE_PG_MASK GENMASK(28, 16)
#define B_AX_G0_USE_PG_MASK GENMASK(12, 0)
#define R_AX_PUB_PAGE_INFO2 0x8A9C
#define B_AX_PUB_AVAL_PG_MASK GENMASK(12, 0)
#define R_AX_WP_PAGE_CTRL1 0x8AA0
#define B_AX_PREC_PAGE_WP_CH811_MASK GENMASK(24, 16)
#define B_AX_PREC_PAGE_WP_CH07_MASK GENMASK(8, 0)
#define R_AX_WP_PAGE_CTRL2 0x8AA4
#define B_AX_WP_THRD_MASK GENMASK(12, 0)
#define R_AX_WP_PAGE_INFO1 0x8AA8
#define B_AX_WP_AVAL_PG_MASK GENMASK(28, 16)

/* WDE and PLE error masks (reg.h:1175-1239, 1457-1497) */
#define R_AX_WDE_ERR_IMR 0x8C38
#define B_AX_WDE_IMR_CLR 0x070ff0ff				/* reg.h:1197 */
#define B_AX_WDE_IMR_SET 0x070ff0ff				/* reg.h:1239 */
#define R_AX_PLE_ERR_IMR 0x9038
#define B_AX_PLE_IMR_CLR 0x070ff0ff				/* reg.h:1478 */
#define B_AX_PLE_IMR_SET 0x070ff0df				/* reg.h:1497 */

/* Release reports (reg.h:1607-1640) */
#define R_AX_WDRLS_CFG 0x9408
#define B_AX_WDRLS_MODE_MASK GENMASK(1, 0)
#define RTW89_RPR_MODE_POH 0					/* core.h:5906 */
#define R_AX_RLSRPT0_CFG0 0x9410
#define B_AX_RLSRPT0_FLTR_MAP_MASK GENMASK(27, 24)
#define R_AX_RLSRPT0_CFG1 0x9414
#define B_AX_RLSRPT0_TO_MASK GENMASK(23, 16)
#define B_AX_RLSRPT0_AGGNUM_MASK GENMASK(7, 0)
#define R_AX_WDRLS_ERR_IMR 0x9430
#define B_AX_WDRLS_IMR_EN_CLR 0x00003337		/* reg.h:1631 */
#define B_AX_WDRLS_IMR_SET 0x00003327			/* reg.h:1640 */

/* BB report errors (reg.h:1662-1737) */
#define R_AX_BBRPT_COM_ERR_IMR_ISR 0x960C
#define B_AX_BBRPT_COM_NULL_PLPKTID_ERR_INT_EN BIT(0)
#define R_AX_BBRPT_CHINFO_ERR_IMR_ISR 0x962C
#define B_AX_BBRPT_CHINFO_IMR_CLR 0x000000ff		/* reg.h:1716 */
#define R_AX_BBRPT_DFS_ERR_IMR_ISR 0x963C
#define B_AX_BBRPT_DFS_TO_ERR_INT_EN BIT(0)
#define R_AX_LA_ERRFLAG 0x966C
#define B_AX_LA_IMR_DATA_LOSS_ERR BIT(0)

/* CPU IO, packet in and MPDU processing (reg.h:1775-1847) */
#define R_AX_CPUIO_ERR_IMR 0x9840
#define B_AX_CPUIO_IMR_CLR 0x00001111			/* reg.h:1780 */
#define B_AX_CPUIO_IMR_SET 0x00001111			/* reg.h:1784 */
#define R_AX_PKTIN_ERR_IMR 0x9A20
#define B_AX_PKTIN_GETPKTID_ERR_INT_EN BIT(0)
#define R_AX_MPDU_TX_ERR_IMR 0x9BF4
#define B_AX_TX_HDR3_SIZE_ERR_INT_EN BIT(5)
#define B_AX_TX_OFFSET_ERR_INT_EN BIT(4)
#define B_AX_TX_MPDU_SIZE_ZERO_INT_EN BIT(3)
#define B_AX_TX_NXT_ERRPKTID_INT_EN BIT(2)
#define B_AX_TX_GET_ERRPKTID_INT_EN BIT(1)
#define R_AX_MPDU_PROC 0x9C00
#define B_AX_A_ICV_ERR BIT(1)
#define B_AX_APPEND_FCS BIT(0)
#define R_AX_ACTION_FWD0 0x9C04
#define TRXCFG_MPDU_PROC_ACT_FRWD 0x02A95A95
#define R_AX_TF_FWD 0x9C14
#define TRXCFG_MPDU_PROC_TF_FRWD 0x0000AA55
#define R_AX_HW_RPT_FWD 0x9C18
#define B_AX_FWD_PPDU_STAT_MASK GENMASK(1, 0)
#define RTW89_PRPT_DEST_HOST 1
#define R_AX_CUT_AMSDU_CTRL 0x9C40
#define TRXCFG_MPDU_PROC_CUT_CTRL 0x010E05F0
#define R_AX_MPDU_RX_ERR_IMR 0x9CF4
#define B_AX_RPT_ERR_INT_EN BIT(3)
#define B_AX_MHDRLEN_ERR_INT_EN BIT(1)
#define B_AX_GETPKTID_ERR_INT_EN BIT(0)

/* Security engine (reg.h:1850-1872) */
#define R_AX_SEC_ENG_CTRL 0x9D00
#define B_AX_TX_PARTIAL_MODE BIT(11)
#define B_AX_CLK_EN_CGCMP BIT(10)
#define B_AX_CLK_EN_WAPI BIT(9)
#define B_AX_CLK_EN_WEP_TKIP BIT(8)
#define B_AX_MC_DEC BIT(3)
#define B_AX_BC_DEC BIT(2)
#define B_AX_SEC_RX_DEC BIT(1)
#define B_AX_SEC_TX_ENC BIT(0)
#define R_AX_SEC_MPDU_PROC 0x9D04
#define B_AX_APPEND_ICV BIT(1)
#define B_AX_APPEND_MIC BIT(0)
#define R_AX_SEC_DEBUG 0x9D1C
#define B_AX_IMR_ERROR BIT(3)

/* STA scheduler and TX packet control (reg.h:1896-1968) */
#define R_AX_SS_CTRL 0x9E10
#define B_AX_SS_INIT_DONE_1 BIT(31)
#define B_AX_SS_WARM_INIT_FLG BIT(29)
#define B_AX_SS_NONEMPTY_SS2FINFO_EN BIT(28)
#define B_AX_SS_EN BIT(0)
#define R_AX_STA_SCHEDULER_ERR_IMR 0x9EF0
#define B_AX_PLE_B_PKTID_ERR_INT_EN BIT(2)
#define B_AX_RPT_HANG_TIMEOUT_INT_EN BIT(1)
#define B_AX_SEARCH_HANG_TIMEOUT_INT_EN BIT(0)
#define B_AX_STA_SCHEDULER_IMR_SET 0x00000007	/* reg.h:1930 */
#define R_AX_TXPKTCTL_ERR_IMR_ISR 0x9F1C
#define B_AX_TXPKTCTL_IMR_B0_CLR 0x0000030f		/* reg.h:1949 */
#define B_AX_TXPKTCTL_IMR_B0_SET 0x00000101		/* reg.h:1961 */
#define R_AX_TXPKTCTL_ERR_IMR_ISR_B1 0x9F2C
#define B_AX_TXPKTCTL_IMR_B1_CLR 0x0000030f		/* reg.h:1955 */
#define B_AX_TXPKTCTL_IMR_B1_SET 0x00000303		/* reg.h:1963 */

/* CMAC common (reg.h:2191-2200) */
#define R_AX_TX_SUB_CARRIER_VALUE 0xC088
#define B_AX_TXSC_80M_MASK GENMASK(11, 8)
#define B_AX_TXSC_40M_MASK GENMASK(7, 4)
#define B_AX_TXSC_20M_MASK GENMASK(3, 0)
#define R_AX_PTCL_RRSR1 0xC090
#define B_AX_RRSR_RATE_EN_MASK GENMASK(11, 8)
#define RRSR_OFDM_CCK_EN 3

/* Scheduler (reg.h:2265-2379) */
#define R_AX_PREBKF_CFG_0 0xC338
#define B_AX_PREBKF_TIME_MASK GENMASK(4, 0)
#define SCH_PREBKF_24US 0x18
#define R_AX_PREBKF_CFG_1 0xC33C
#define B_AX_SIFS_MACTXEN_T1_MASK GENMASK(6, 0)
#define SIFS_MACTXEN_T1 0x47
#define R_AX_CCA_CFG_0 0xC340
#define B_AX_BTCCA_EN BIT(5)
#define R_AX_CCA_CONTROL 0xC390
#define B_AX_TB_CHK_TX_NAV BIT(31)
#define B_AX_TB_CHK_BASIC_NAV BIT(30)
#define B_AX_TB_CHK_BTCCA BIT(29)
#define B_AX_TB_CHK_EDCCA BIT(28)
#define B_AX_TB_CHK_CCA_S80 BIT(27)
#define B_AX_TB_CHK_CCA_S40 BIT(26)
#define B_AX_TB_CHK_CCA_S20 BIT(25)
#define B_AX_TB_CHK_CCA_P20 BIT(24)
#define B_AX_SIFS_CHK_BTCCA BIT(21)
#define B_AX_SIFS_CHK_EDCCA BIT(20)
#define B_AX_SIFS_CHK_CCA_S80 BIT(19)
#define B_AX_SIFS_CHK_CCA_S40 BIT(18)
#define B_AX_SIFS_CHK_CCA_S20 BIT(17)
#define B_AX_SIFS_CHK_CCA_P20 BIT(16)
#define B_AX_CTN_CHK_TXNAV BIT(8)
#define B_AX_CTN_CHK_INTRA_NAV BIT(7)
#define B_AX_CTN_CHK_BASIC_NAV BIT(6)
#define B_AX_CTN_CHK_BTCCA BIT(5)
#define B_AX_CTN_CHK_EDCCA BIT(4)
#define B_AX_CTN_CHK_CCA_S80 BIT(3)
#define B_AX_CTN_CHK_CCA_S40 BIT(2)
#define B_AX_CTN_CHK_CCA_S20 BIT(1)
#define B_AX_CTN_CHK_CCA_P20 BIT(0)
#define R_AX_SCHEDULE_ERR_IMR 0xC3E8
#define B_AX_SORT_NON_IDLE_ERR_INT_EN BIT(1)
#define B_AX_FSM_TIMEOUT_ERR_INT_EN BIT(0)
#define R_AX_SCH_EXT_CTRL 0xC3FC
#define B_AX_PORT_RST_TSF_ADV BIT(1)

/* Protocol (reg.h:2551-2701) */
#define R_AX_PTCL_COMMON_SETTING_0 0xC600
#define B_AX_PTCL_TRIGGER_SS_EN_UL BIT(4)
#define B_AX_PTCL_TRIGGER_SS_EN_1 BIT(3)
#define B_AX_PTCL_TRIGGER_SS_EN_0 BIT(2)
#define B_AX_CMAC_TX_MODE_1 BIT(1)
#define B_AX_CMAC_TX_MODE_0 BIT(0)
#define R_AX_AGG_LEN_HT_0 0xC614
#define B_AX_RTS_TXTIME_TH_MASK GENMASK(15, 8)
#define B_AX_RTS_LEN_TH_MASK GENMASK(7, 0)
#define R_AX_AGG_LEN_VHT_0 0xC618
#define B_AX_AMPDU_MAX_LEN_VHT_MASK GENMASK(19, 0)
#define R_AX_SIFS_SETTING 0xC624
#define B_AX_HW_CTS2SELF_PKT_LEN_TH_MASK GENMASK(31, 24)
#define B_AX_HW_CTS2SELF_PKT_LEN_TH_TWW_MASK GENMASK(23, 18)
#define B_AX_HW_CTS2SELF_EN BIT(16)
#define S_AX_CTS2S_TH_1K 4
#define S_AX_CTS2S_TH_SEC_256B 1
#define R_AX_PTCLRPT_FULL_HDL 0xC660
#define B_AX_SPE_RPT_PATH_MASK GENMASK(5, 4)
#define FWD_TO_WLCPU 1
#define R_AX_PTCL_IMR0 0xC6C0
#define B_AX_PTCL_IMR_CLR_ALL GENMASK(31, 0)
#define B_AX_PTCL_IMR_SET 0x10800001			/* reg.h:2686 */
#define R_AX_PTCL_FSM_MON 0xC6E8
#define B_AX_PTCL_TX_ARB_TO_MODE BIT(6)
#define B_AX_PTCL_TX_ARB_TO_THR_MASK GENMASK(5, 0)
#define S_AX_PTCL_TO_2MS 0x3F

/* CMAC DMA (reg.h:2724-2788) */
#define R_AX_DLE_CTRL 0xC800
#define B_AX_DLE_IMR_CLR 0x0080c000				/* reg.h:2729 */
#define B_AX_DLE_IMR_SET 0x0000c000				/* reg.h:2732 */
#define R_AX_RXDMA_CTRL_0 0xC804
#define RX_FULL_MODE 0x3f						/* reg.h:2788 */

/* TMAC (reg.h:2964-3012) */
#define R_AX_TCR0 0xCA00
#define B_AX_TCR_UDF_THSD_MASK GENMASK(22, 16)
#define TCR_UDF_THSD 0x6
#define R_AX_TXD_FIFO_CTRL 0xCA1C
#define B_AX_TXDFIFO_HIGH_MCS_THRE_MASK GENMASK(15, 12)
#define TXDFIFO_HIGH_MCS_THRE 0x7
#define B_AX_TXDFIFO_LOW_MCS_THRE_MASK GENMASK(11, 8)
#define TXDFIFO_LOW_MCS_THRE 0x7

/* TRX protocol (reg.h:3038-3106) */
#define R_AX_RSP_CHK_SIG 0xCC00
#define B_AX_RSP_CHK_BASIC_NAV BIT(21)
#define B_AX_RSP_CHK_INTRA_NAV BIT(20)
#define B_AX_RSP_CHK_TXNAV BIT(19)
#define R_AX_TRXPTCL_RESP_0 0xCC04
#define B_AX_RSP_CHK_SEC_CCA_80 BIT(28)
#define B_AX_RSP_CHK_SEC_CCA_40 BIT(27)
#define B_AX_RSP_CHK_SEC_CCA_20 BIT(26)
#define B_AX_RSP_CHK_BTCCA BIT(25)
#define B_AX_RSP_CHK_EDCCA BIT(24)
#define B_AX_RSP_CHK_CCA BIT(23)
#define B_AX_WMAC_SPEC_SIFS_OFDM_MASK GENMASK(15, 8)
#define B_AX_WMAC_SPEC_SIFS_CCK_MASK GENMASK(7, 0)
#define WMAC_SPEC_SIFS_OFDM_52B 0x11
#define WMAC_SPEC_SIFS_CCK 0xA
#define R_AX_TRXPTCL_RRSR_CTL_0 0xCC08
#define B_AX_WMAC_RESP_RSC_MASK GENMASK(11, 10)
#define B_AX_WMAC_RESP_REF_RATE_SEL BIT(9)
#define R_AX_MAC_LOOPBACK 0xCC20
#define B_AX_MACLBK_EN BIT(0)
#define R_AX_WMAC_NAV_CTL 0xCC80
#define B_AX_WMAC_NAV_UPPER_EN BIT(26)
#define B_AX_WMAC_PLCP_UP_NAV_EN BIT(17)
#define B_AX_WMAC_TF_UP_NAV_EN BIT(16)
#define B_AX_WMAC_NAV_UPPER_MASK GENMASK(15, 8)
#define NAV_25MS 0xC4
#define R_AX_RXTRIG_TEST_USER_2 0xCCB0
#define B_AX_RXTRIG_FCSCHK_EN BIT(20)
#define R_AX_TMAC_ERR_IMR_ISR 0xCCEC
#define B_AX_TMAC_IMR_CLR 0x00000780			/* reg.h:3182 */
#define B_AX_TMAC_IMR_SET 0x00000780			/* reg.h:3186 */
#define R_AX_PHYINFO_ERR_IMR 0xCCFC

/* RMAC (reg.h:3303-3445) */
#define R_AX_RCR 0xCE00
#define B_AX_CH_EN_MASK GENMASK(3, 0)
#define R_AX_DLK_PROTECT_CTL 0xCE02
#define B_AX_RX_DLK_CCA_TIME_MASK GENMASK(15, 8)
#define B_AX_RX_DLK_DATA_TIME_MASK GENMASK(7, 4)
#define R_AX_PLCP_HDR_FLTR 0xCE04
#define B_AX_HE_SIGB_CRC_CHK BIT(6)
#define B_AX_VHT_MU_SIGB_CRC_CHK BIT(5)
#define B_AX_VHT_SU_SIGB_CRC_CHK BIT(4)
#define B_AX_SIGA_CRC_CHK BIT(3)
#define B_AX_LSIG_PARITY_CHK_EN BIT(2)
#define B_AX_CCK_SIG_CHK BIT(1)
#define B_AX_CCK_CRC_CHK BIT(0)
#define R_AX_RX_FLTR_OPT 0xCE20
#define B_AX_RX_MPDU_MAX_LEN_MASK GENMASK(21, 16)
#define DEFAULT_AX_RX_FLTR 0x030044be			/* reg.h:3348 */
#define R_AX_CTRL_FLTR 0xCE24
#define R_AX_MGNT_FLTR 0xCE28
#define R_AX_DATA_FLTR 0xCE2C
#define RX_FLTR_FRAME_TO_HOST 0x55555555
#define R_AX_ADDR_CAM_CTRL 0xCE34
#define B_AX_ADDR_CAM_RANGE_MASK GENMASK(23, 16)
#define B_AX_ADDR_CAM_CLR BIT(8)
#define B_AX_ADDR_CAM_EN BIT(0)
#define R_AX_RESPBA_CAM_CTRL 0xCE3C
#define B_AX_SSN_SEL BIT(2)
#define B_AX_BACAM_RST_MASK GENMASK(1, 0)
#define S_AX_BACAM_RST_ALL 2
#define R_AX_PPDU_STAT 0xCE40
#define B_AX_PPDU_STAT_RPT_CRC32 BIT(5)
#define B_AX_APP_PLCP_HDR_RPT BIT(3)
#define B_AX_APP_MAC_INFO_RPT BIT(1)
#define B_AX_PPDU_STAT_RPT_EN BIT(0)
#define R_AX_RX_SR_CTRL 0xCE4A
#define B_AX_SR_EN BIT(0)
#define R_AX_BSSID_SRC_CTRL 0xCE4B
#define B_AX_PLCP_SRC_EN BIT(0)
#define R_AX_RMAC_ERR_ISR 0xCEF4
#define B_AX_RMAC_IMR_CLR 0x000ff000			/* reg.h:3437 */
#define B_AX_RMAC_IMR_SET 0x000e4000			/* reg.h:3445 */

/* Host interrupt masks rtw89_pci_config_intr_mask() sets (pci.h:188-259) */
#define B_AX_HS0ISR_IND_INT_EN BIT(24)
#define B_AX_RPQBD_FULL_INT_EN BIT(20)
#define B_AX_RDU_INT_EN BIT(19)
#define B_AX_RXDMA_STUCK_INT_EN BIT(18)
#define B_AX_TXDMA_STUCK_INT_EN BIT(17)
#define B_AX_RPQDMA_INT_EN BIT(2)
#define B_AX_RXP1DMA_INT_EN BIT(1)
#define B_AX_RXDMA_INT_EN BIT(0)
#define B_AX_HC10ISR_IND_INT_EN BIT(28)

/* mac.h:599 */
#define TRXCFG_WAIT_CNT 2000


/*
 * Stage 2b, PHY tables: the BB registers are at RTW89_PHY_CR_BASE in the
 * register window (rtw89_phy_gen_ax.cr_base, phy.c:9042); the addresses
 * below are relative to it, as in reg.h.
 */
#define RTW89_PHY_CR_BASE 0x10000

/* core.h:47-50 */
#define MASKDWORD 0xffffffff
#define RFREG_MASK 0xfffff
#define INV_RF_DATA 0xffffffff
#define BYPASS_CR_DATA 0xbabecafe

/* RF addresses with this bit go to the direct window (phy.h:11) */
#define RTW89_RF_ADDR_ADSEL_MASK BIT(16)

/* Table headlines and conditions (phy.h:13-29) */
#define PHY_HEADLINE_MASK GENMASK(31, 28)
#define PHY_HEADLINE_VALID 0xf
#define PHY_TARGET_MASK GENMASK(27, 0)
#define PHY_COND_MASK GENMASK(31, 28)
#define PHY_COND_RFE_MASK GENMASK(23, 16)
#define PHY_COND_CV_MASK GENMASK(7, 0)
#define PHY_COND_BRANCH_IF 0x8
#define PHY_COND_BRANCH_ELIF 0x9
#define PHY_COND_BRANCH_ELSE 0xa
#define PHY_COND_BRANCH_END 0xb
#define PHY_COND_CHECK 0x4
#define PHY_COND_DONT_CARE 0xff

/* Software SI access to the RF registers (reg.h:8858-8868, 9138-9141) */
#define R_SWSI_DATA_V1 0x0370
#define B_SWSI_DATA_BIT_MASK_EN_V1 BIT(31)
#define B_SWSI_DATA_PATH_V1 GENMASK(30, 28)
#define B_SWSI_DATA_ADDR_V1 GENMASK(27, 20)
#define B_SWSI_DATA_VAL_V1 GENMASK(19, 0)
#define R_SWSI_BIT_MASK_V1 0x0374
#define R_SWSI_READ_ADDR_V1 0x0378
#define B_SWSI_READ_ADDR_V1 GENMASK(10, 0)
#define B_SWSI_READ_ADDR_PATH_V1 GENMASK(10, 8)
#define B_SWSI_READ_ADDR_ADDR_V1 GENMASK(7, 0)
#define R_SWSI_V1 0x174C
#define B_SWSI_R_DATA_DONE_V1 BIT(26)
#define B_SWSI_R_BUSY_V1 BIT(25)
#define B_SWSI_W_BUSY_V1 BIT(24)

/* BB reset (reg.h:8891-8893, 9081-9082, 9425-9426) */
#define R_RSTB_ASYNC 0x0704
#define B_RSTB_ASYNC_ALL BIT(1)
#define R_S0_HW_SI_DIS 0x1200
#define B_S0_HW_SI_DIS_W_R_TRIG GENMASK(30, 28)
#define R_S1_HW_SI_DIS 0x3200
#define B_S1_HW_SI_DIS_W_R_TRIG GENMASK(30, 28)

/* TX power reset and TSSI tracking (reg.h:9887-9937, 10079-10098) */
#define R_P0_TSSI_TRK 0x5818
#define B_P0_TSSI_TRK_EN BIT(30)
#define R_P0_TXPW_RSTB 0x58DC
#define B_P0_TXPW_RSTB_MANON BIT(30)
#define R_P1_TSSI_TRK 0x7818
#define B_P1_TSSI_TRK_EN BIT(30)
#define R_P1_TXPW_RSTB 0x78DC
#define B_P1_TXPW_RSTB_MANON BIT(30)

/* NCTL (reg.h:9019-9024, 9932, 10093, 10126; phy.c:2001) */
#define R_IOQ_IQK_DPK 0x0C60
#define R_GNT_BT_WGT_EN 0x0C6C
#define R_P0_PATH_RST 0x58AC
#define R_P1_PATH_RST 0x78AC
#define R_NCTL_CFG 0x8000
#define R_NCTL_POLL 0x8080

/* RF registers (reg.h:8535-8639) */
#define RR_MOD 0x00
#define RR_MOD_MASK GENMASK(19, 16)
#define RR_CFGCH 0x18
#define RR_TM 0x42
#define RR_TM_TRI BIT(19)
#define RR_TM_VAL GENMASK(6, 1)


/*
 * Stage 2c, RF calibration: the BB, RF and MAC registers the 8852B RCK,
 * DACK, RX DCK and IQK use, taken mechanically from reg.h (the comment
 * gives the line); BB addresses are relative to RTW89_PHY_CR_BASE.
 */
#define B_ADDCK0 GENMASK(9, 8)	/* reg.h:10408 */
#define B_ADDCK0D_VAL GENMASK(25, 16)	/* reg.h:10403 */
#define B_ADDCK0D_VAL2 GENMASK(31, 26)	/* reg.h:10402 */
#define B_ADDCK0_MAN GENMASK(5, 4)	/* reg.h:10409 */
#define B_ADDCK0_TRG BIT(11)	/* reg.h:10406 */
#define B_ADDCK0_VAL GENMASK(3, 0)	/* reg.h:10411 */
#define B_ADDCK1 GENMASK(9, 8)	/* reg.h:10466 */
#define B_ADDCK1D_VAL GENMASK(25, 16)	/* reg.h:10463 */
#define B_ADDCK1D_VAL2 GENMASK(31, 26)	/* reg.h:10462 */
#define B_ADDCK1_MAN GENMASK(5, 4)	/* reg.h:10467 */
#define B_ADDCK1_TRG BIT(11)	/* reg.h:10465 */
#define B_ADDCKR0_A0 GENMASK(19, 10)	/* reg.h:10418 */
#define B_ADDCKR0_A1 GENMASK(9, 0)	/* reg.h:10420 */
#define B_ADDCKR1_A0 GENMASK(19, 10)	/* reg.h:10475 */
#define B_ADDCKR1_A1 GENMASK(9, 0)	/* reg.h:10476 */
#define B_ANAPAR_15 GENMASK(31, 16)	/* reg.h:8844 */
#define B_ANAPAR_ADCCLK BIT(30)	/* reg.h:8846 */
#define B_ANAPAR_EN BIT(16)	/* reg.h:8849 */
#define B_ANAPAR_FLTRST BIT(22)	/* reg.h:8847 */
#define B_ANAPAR_PW15 GENMASK(31, 24)	/* reg.h:8840 */
#define B_ANAPAR_PW15_H GENMASK(27, 24)	/* reg.h:8841 */
#define B_AX_CTN_TXEN_ALL_MASK GENMASK(15, 0)	/* reg.h:2307 */
#define B_CFIR_LUT_G2 BIT(2)	/* reg.h:10248 */
#define B_CFIR_LUT_G3 BIT(3)	/* reg.h:10247 */
#define B_CFIR_LUT_GP GENMASK(1, 0)	/* reg.h:10250 */
#define B_CFIR_LUT_GP_V1 GENMASK(2, 0)	/* reg.h:10249 */
#define B_CFIR_LUT_SEL BIT(8)	/* reg.h:10244 */
#define B_CFIR_LUT_SET BIT(4)	/* reg.h:10245 */
#define B_CIRST_SYN GENMASK(11, 10)	/* reg.h:8857 */
#define B_COEF_SEL_IQC BIT(0)	/* reg.h:10216 */
#define B_DACK10 GENMASK(4, 1)	/* reg.h:10423 */
#define B_DACK10S GENMASK(31, 24)	/* reg.h:10439 */
#define B_DACK11 GENMASK(4, 1)	/* reg.h:10429 */
#define B_DACK11S GENMASK(31, 24)	/* reg.h:10449 */
#define B_DACK_BIAS00 GENMASK(11, 2)	/* reg.h:10352 */
#define B_DACK_BIAS01 GENMASK(11, 2)	/* reg.h:10361 */
#define B_DACK_BIAS10 GENMASK(11, 2)	/* reg.h:10437 */
#define B_DACK_BIAS11 GENMASK(11, 2)	/* reg.h:10447 */
#define B_DACK_DADCK00 GENMASK(31, 24)	/* reg.h:10357 */
#define B_DACK_DADCK01 GENMASK(31, 24)	/* reg.h:10366 */
#define B_DACK_DADCK10 GENMASK(31, 24)	/* reg.h:10443 */
#define B_DACK_DADCK11 GENMASK(31, 24)	/* reg.h:10453 */
#define B_DACK_S0M0 GENMASK(31, 24)	/* reg.h:10354 */
#define B_DACK_S0M1 GENMASK(31, 24)	/* reg.h:10363 */
#define B_DACK_S0P0_OK BIT(31)	/* reg.h:10350 */
#define B_DACK_S0P1_OK BIT(31)	/* reg.h:10359 */
#define B_DACK_S0P2_OK BIT(2)	/* reg.h:10355 */
#define B_DACK_S0P3_OK BIT(2)	/* reg.h:10364 */
#define B_DACK_S1P0_OK BIT(31)	/* reg.h:10435 */
#define B_DACK_S1P1_OK BIT(31)	/* reg.h:10445 */
#define B_DACK_S1P2_OK BIT(2)	/* reg.h:10441 */
#define B_DACK_S1P3_OK BIT(2)	/* reg.h:10451 */
#define B_DCOF0_V GENMASK(4, 1)	/* reg.h:10339 */
#define B_DCOF8_V GENMASK(4, 1)	/* reg.h:10345 */
#define B_DPD_BF_OFDM GENMASK(16, 12)	/* reg.h:9519 */
#define B_DPD_BF_SCA GENMASK(6, 0)	/* reg.h:9520 */
#define B_DPD_CFG GENMASK(22, 0)	/* reg.h:10264 */
#define B_DRCK_LAT BIT(9)	/* reg.h:10368 */
#define B_DRCK_RS_DONE BIT(3)	/* reg.h:10383 */
#define B_DRCK_RS_LPS GENMASK(19, 15)	/* reg.h:10382 */
#define B_DRCK_V1_CV GENMASK(4, 0)	/* reg.h:10380 */
#define B_DRCK_V1_KICK BIT(6)	/* reg.h:10379 */
#define B_DRCK_V1_SEL BIT(9)	/* reg.h:10378 */
#define B_IQKCH_BAND GENMASK(3, 0)	/* reg.h:10321 */
#define B_IQKCH_BW GENMASK(7, 4)	/* reg.h:10320 */
#define B_IQKCH_CH GENMASK(15, 8)	/* reg.h:10319 */
#define B_IQKINF2_FCNT GENMASK(23, 16)	/* reg.h:10323 */
#define B_IQKINF2_KCNT GENMASK(15, 8)	/* reg.h:10324 */
#define B_IQKINF_FAIL GENMASK(3, 0)	/* reg.h:10313 */
#define B_IQKINF_FCOR BIT(0)	/* reg.h:10317 */
#define B_IQKINF_FFIN BIT(1)	/* reg.h:10316 */
#define B_IQKINF_FTX BIT(2)	/* reg.h:10315 */
#define B_IQKINF_F_RX BIT(3)	/* reg.h:10314 */
#define B_IQKINF_VER GENMASK(31, 24)	/* reg.h:10310 */
#define B_IQK_DIF4_RXT GENMASK(27, 16)	/* reg.h:10144 */
#define B_IQK_DIF4_TXT GENMASK(11, 0)	/* reg.h:10145 */
#define B_IQK_RES_K BIT(28)	/* reg.h:10224 */
#define B_IQK_RES_RXCFIR GENMASK(3, 0)	/* reg.h:10226 */
#define B_IQK_RES_TXCFIR GENMASK(11, 8)	/* reg.h:10225 */
#define B_IQRSN_K1 BIT(28)	/* reg.h:10290 */
#define B_IQRSN_K2 BIT(16)	/* reg.h:10291 */
#define B_NCTL_N1_CIP GENMASK(7, 0)	/* reg.h:10134 */
#define B_NCTL_RPT_FLG BIT(26)	/* reg.h:10132 */
#define B_P0_NRBW_DBG BIT(30)	/* reg.h:9099 */
#define B_P0_RFCTM_EN BIT(29)	/* reg.h:9899 */
#define B_P0_RXCK_ON BIT(19)	/* reg.h:9087 */
#define B_P0_RXCK_VAL GENMASK(18, 16)	/* reg.h:9088 */
#define B_P1_DBGMOD_ON BIT(30)	/* reg.h:9440 */
#define B_P1_RXCK_ON BIT(19)	/* reg.h:9430 */
#define B_P1_RXCK_VAL GENMASK(18, 16)	/* reg.h:9431 */
#define B_UPD_CLK_ADC_ON BIT(24)	/* reg.h:8889 */
#define B_UPD_CLK_ADC_VAL GENMASK(26, 25)	/* reg.h:8888 */
#define RR_BBDC 0x10005	/* reg.h:8567 */
#define RR_BBDC_SEL BIT(0)	/* reg.h:8568 */
#define RR_BIASA 0x60	/* reg.h:8671 */
#define RR_BIASA_A GENMASK(2, 0)	/* reg.h:8678 */
#define RR_DCK 0x92	/* reg.h:8734 */
#define RR_DCK1 0x93	/* reg.h:8740 */
#define RR_DCK1_CLR GENMASK(3, 0)	/* reg.h:8744 */
#define RR_DCK_FINE BIT(1)	/* reg.h:8738 */
#define RR_DCK_LV BIT(0)	/* reg.h:8739 */
#define RR_LOKVB 0x0a	/* reg.h:8571 */
#define RR_LOKVB_COI GENMASK(19, 14)	/* reg.h:8572 */
#define RR_LOKVB_COQ GENMASK(9, 4)	/* reg.h:8573 */
#define RR_LUTWA 0x33	/* reg.h:8627 */
#define RR_LUTWA_M1 GENMASK(7, 0)	/* reg.h:8629 */
#define RR_LUTWD0 0x3f	/* reg.h:8632 */
#define RR_LUTWE 0xef	/* reg.h:8808 */
#define RR_LUTWE_LOK BIT(2)	/* reg.h:8809 */
#define RR_MODOPT 0x01	/* reg.h:8556 */
#define RR_MOD_IQK GENMASK(19, 4)	/* reg.h:8537 */
#define RR_MOD_RGM GENMASK(13, 4)	/* reg.h:8541 */
#define RR_MOD_V_RX 0x3	/* reg.h:8547 */
#define RR_RCKC 0x1b	/* reg.h:8612 */
#define RR_RCKC_CA GENMASK(14, 10)	/* reg.h:8613 */
#define RR_RCKS 0x1c	/* reg.h:8614 */
#define RR_RSV1 0x05	/* reg.h:8565 */
#define RR_RSV1_RST BIT(0)	/* reg.h:8566 */
#define RR_RSV4 0x1f	/* reg.h:8620 */
#define RR_RXA2 0x8c	/* reg.h:8713 */
#define RR_RXA2_CC2 GENMASK(8, 7)	/* reg.h:8718 */
#define RR_RXA2_HATT GENMASK(6, 0)	/* reg.h:8720 */
#define RR_RXBB 0x83	/* reg.h:8696 */
#define RR_RXBB_C1G GENMASK(9, 8)	/* reg.h:8700 */
#define RR_RXBB_C2G GENMASK(16, 10)	/* reg.h:8698 */
#define RR_RXK 0x20	/* reg.h:8623 */
#define RR_RXKPLL 0x1e	/* reg.h:8617 */
#define RR_RXK_SEL2G BIT(8)	/* reg.h:8624 */
#define RR_RXK_SEL5G BIT(7)	/* reg.h:8625 */
#define RR_TXG1 0x51	/* reg.h:8642 */
#define RR_TXG1_ATT1 BIT(11)	/* reg.h:8644 */
#define RR_TXG1_ATT2 BIT(19)	/* reg.h:8643 */
#define RR_TXG2 0x52	/* reg.h:8645 */
#define RR_TXG2_ATT0 BIT(11)	/* reg.h:8646 */
#define RR_TXGA 0x55	/* reg.h:8648 */
#define RR_TXGA_LOK_EXT GENMASK(4, 0)	/* reg.h:8650 */
#define RR_TXIG 0x11	/* reg.h:8574 */
#define RR_TXIG_GR0 GENMASK(1, 0)	/* reg.h:8577 */
#define RR_TXIG_GR1 GENMASK(6, 4)	/* reg.h:8576 */
#define RR_TXIG_TG GENMASK(16, 12)	/* reg.h:8575 */
#define RR_TXMO 0x58	/* reg.h:8658 */
#define RR_TXMO_COI GENMASK(19, 15)	/* reg.h:8659 */
#define RR_TXMO_COQ GENMASK(14, 10)	/* reg.h:8660 */
#define RR_TXVBUF 0x7c	/* reg.h:8688 */
#define RR_TXVBUF_DACEN BIT(5)	/* reg.h:8689 */
#define RR_XALNA2 0x90	/* reg.h:8731 */
#define RR_XALNA2_SW2 GENMASK(9, 8)	/* reg.h:8732 */
#define RR_XGLNA2 0x85	/* reg.h:8706 */
#define RR_XGLNA2_SW GENMASK(1, 0)	/* reg.h:8707 */
#define R_ADDCK0 0xC0F4	/* reg.h:10405 */
#define R_ADDCK0D 0xC0F0	/* reg.h:10401 */
#define R_ADDCK1 0xC1F4	/* reg.h:10464 */
#define R_ADDCK1D 0xC1F0	/* reg.h:10461 */
#define R_ADDCKR0 0xC0FC	/* reg.h:10417 */
#define R_ADDCKR1 0xC1fC	/* reg.h:10474 */
#define R_ANAPAR 0x032C	/* reg.h:8843 */
#define R_ANAPAR_PW15 0x030C	/* reg.h:8839 */
#define R_AX_CTN_TXEN 0xC348	/* reg.h:2289 */
#define R_CFIR_LUT 0x8154	/* reg.h:10242 */
#define R_CFIR_SYS 0x8120	/* reg.h:10222 */
#define R_CIRST 0x035c	/* reg.h:8856 */
#define R_COEF_SEL 0x8104	/* reg.h:10214 */
#define R_DACK10 0xC100	/* reg.h:10421 */
#define R_DACK10S 0xC15C	/* reg.h:10438 */
#define R_DACK11 0xC120	/* reg.h:10428 */
#define R_DACK11S 0xC180	/* reg.h:10448 */
#define R_DACK_BIAS00 0xc048	/* reg.h:10351 */
#define R_DACK_BIAS01 0xC06C	/* reg.h:10360 */
#define R_DACK_BIAS10 0xC148	/* reg.h:10436 */
#define R_DACK_BIAS11 0xC16C	/* reg.h:10446 */
#define R_DACK_DADCK00 0xC060	/* reg.h:10356 */
#define R_DACK_DADCK01 0xC084	/* reg.h:10365 */
#define R_DACK_DADCK10 0xC160	/* reg.h:10442 */
#define R_DACK_DADCK11 0xC184	/* reg.h:10452 */
#define R_DACK_S0P0 0xC040	/* reg.h:10349 */
#define R_DACK_S0P1 0xC064	/* reg.h:10358 */
#define R_DACK_S0P2 0xC05C	/* reg.h:10353 */
#define R_DACK_S0P3 0xC080	/* reg.h:10362 */
#define R_DACK_S1P0 0xC140	/* reg.h:10434 */
#define R_DACK_S1P1 0xC164	/* reg.h:10444 */
#define R_DBG32_D 0x1730	/* reg.h:9127 */
#define R_DCOF0 0xC000	/* reg.h:10337 */
#define R_DCOF8 0xC020	/* reg.h:10344 */
#define R_DPD_BF 0x44a0	/* reg.h:9518 */
#define R_DPD_CH0A 0x81BC	/* reg.h:10260 */
#define R_DRCK_FH 0xC094	/* reg.h:10367 */
#define R_DRCK_RS 0xC0D0	/* reg.h:10381 */
#define R_DRCK_V1 0xC0CC	/* reg.h:10377 */
#define R_IQKCH 0x9FE4	/* reg.h:10318 */
#define R_IQKINF 0x9FE0	/* reg.h:10309 */
#define R_IQKINF2 0x9FE8	/* reg.h:10322 */
#define R_IQK_DIF4 0x802C	/* reg.h:10143 */
#define R_IQK_RES 0x8124	/* reg.h:10223 */
#define R_IQRSN 0x8220	/* reg.h:10289 */
#define R_KIP_IQP 0x81CC	/* reg.h:10270 */
#define R_KIP_SYSCFG 0x8088	/* reg.h:10165 */
#define R_NCTL_N1 0x8010	/* reg.h:10133 */
#define R_NCTL_RPT 0x8008	/* reg.h:10131 */
#define R_P0_NRBW 0x12B8	/* reg.h:9098 */
#define R_P0_RFCTM 0x5864	/* reg.h:9897 */
#define R_P0_RXCK 0x12A0	/* reg.h:9083 */
#define R_P1_DBGMOD 0x32B8	/* reg.h:9439 */
#define R_P1_RXCK 0x32A0	/* reg.h:9427 */
#define R_PATH0_SAMPL_DLY_T_V1 0xC0D4	/* reg.h:10384 */
#define R_PATH1_SAMPL_DLY_T_V1 0xC1D4	/* reg.h:10454 */
#define R_RXIQC 0x813c	/* reg.h:10228 */
#define R_TXIQC 0x8138	/* reg.h:10227 */
#define R_UPD_CLK_ADC 0x0700	/* reg.h:8886 */


/*
 * Stage 2d, channel, TX power and Wi-Fi only coexistence: the MAC, BB and
 * RF registers the 8852B channel switch, TX power and coexistence init
 * use, taken mechanically from reg.h and coex.h (the comment gives the
 * line); BB addresses are relative to RTW89_PHY_CR_BASE. R_AX_LTE_SW_CFG_*
 * are offsets behind the LTE indirect access, not MMIO addresses.
 */
#define BTC_BREAK_PARAM 0xf0ffffff	/* reg.h:3671 */
#define B_ADC_FIFO_RST GENMASK(31, 24)	/* reg.h:9318 */
#define B_ANT_RX_1RCCA_SEG0 GENMASK(17, 14)	/* reg.h:9706 */
#define B_ANT_RX_1RCCA_SEG1 GENMASK(21, 18)	/* reg.h:9705 */
#define B_ANT_RX_BT_SEG0 GENMASK(25, 22)	/* reg.h:9704 */
#define B_ANT_RX_SEG0 GENMASK(3, 0)	/* reg.h:9716 */
#define B_ASSIGN_SBD_OPT_EN_V1 BIT(31)	/* reg.h:9505 */
#define B_AX_BAND_MODE BIT(4)	/* reg.h:2593 */
#define B_AX_BTCCA_BRK_TXOP_EN BIT(9)	/* reg.h:2281 */
#define B_AX_BTMODE_MASK GENMASK(7, 6)	/* reg.h:93 */
#define B_AX_BT_CNT_RST BIT(16)	/* reg.h:3686 */
#define B_AX_BT_RPT_SAMPLE_RATE_MASK GENMASK(5, 0)	/* reg.h:3759 */
#define B_AX_CHECK_CCK_EN BIT(0)	/* reg.h:2596 */
#define B_AX_ENBT BIT(5)	/* reg.h:98 */
#define B_AX_GNT_BT_BB_S0_SW_CTRL BIT(10)	/* reg.h:3792 */
#define B_AX_GNT_BT_BB_S0_SW_VAL BIT(11)	/* reg.h:3791 */
#define B_AX_GNT_BT_BB_S1_SW_CTRL BIT(26)	/* reg.h:3780 */
#define B_AX_GNT_BT_BB_S1_SW_VAL BIT(27)	/* reg.h:3779 */
#define B_AX_GNT_BT_POLARITY BIT(8)	/* reg.h:3680 */
#define B_AX_GNT_BT_RFC_S0_SW_CTRL BIT(14)	/* reg.h:3788 */
#define B_AX_GNT_BT_RFC_S0_SW_VAL BIT(15)	/* reg.h:3787 */
#define B_AX_GNT_BT_RFC_S1_SW_CTRL BIT(30)	/* reg.h:3776 */
#define B_AX_GNT_BT_RFC_S1_SW_VAL BIT(31)	/* reg.h:3775 */
#define B_AX_GNT_WL_BB_S0_SW_CTRL BIT(8)	/* reg.h:3794 */
#define B_AX_GNT_WL_BB_S0_SW_VAL BIT(9)	/* reg.h:3793 */
#define B_AX_GNT_WL_BB_S1_SW_CTRL BIT(24)	/* reg.h:3782 */
#define B_AX_GNT_WL_BB_S1_SW_VAL BIT(25)	/* reg.h:3781 */
#define B_AX_GNT_WL_RFC_S0_SW_CTRL BIT(12)	/* reg.h:3790 */
#define B_AX_GNT_WL_RFC_S0_SW_VAL BIT(13)	/* reg.h:3789 */
#define B_AX_GNT_WL_RFC_S1_SW_CTRL BIT(28)	/* reg.h:3778 */
#define B_AX_GNT_WL_RFC_S1_SW_VAL BIT(29)	/* reg.h:3777 */
#define B_AX_PLT_EN BIT(8)	/* reg.h:2627 */
#define B_AX_PTA_WL_PRI_MASK_BCNQ BIT(8)	/* reg.h:3646 */
#define B_AX_PTA_WL_TX_EN BIT(1)	/* reg.h:3658 */
#define B_AX_PWR_REF GENMASK(27, 10)	/* reg.h:3495 */
#define B_AX_PWR_UL_CFO_MASK GENMASK(2, 0)	/* reg.h:3510 */
#define B_AX_PWR_UL_TB_1T_MASK GENMASK(4, 0)	/* reg.h:3537 */
#define B_AX_PWR_UL_TB_2T_MASK GENMASK(4, 0)	/* reg.h:3541 */
#define B_AX_PWR_UL_TB_CTRL_EN BIT(31)	/* reg.h:3535 */
#define B_AX_RTK_BT_ENABLE BIT(0)	/* reg.h:3754 */
#define B_AX_RTS_LIMIT_IN_OFDM6 BIT(1)	/* reg.h:2595 */
#define B_AX_RX_PLT_GNT_WL BIT(4)	/* reg.h:2631 */
#define B_AX_STATIS_BT_EN BIT(2)	/* reg.h:3694 */
#define B_AX_TX_PLT_GNT_WL BIT(0)	/* reg.h:2635 */
#define B_AX_WL_ACT_MSK BIT(3)	/* reg.h:3693 */
#define B_AX_WL_RX_CTRL BIT(8)	/* reg.h:3803 */
#define B_AX_WMAC_RFMOD_MASK GENMASK(1, 0)	/* reg.h:2172 */
#define B_BTC_PRI_MASK_TX_RESP_V1 BIT(3)	/* reg.h:3675 */
#define B_BT_DYN_DC_EST_EN_MSK BIT(31)	/* reg.h:9503 */
#define B_BT_SHARE BIT(14)	/* reg.h:9713 */
#define B_CHBW_MOD_PRICH GENMASK(11, 8)	/* reg.h:9715 */
#define B_CHBW_MOD_SBW GENMASK(13, 12)	/* reg.h:9714 */
#define B_CH_IDX_SEG0 GENMASK(23, 16)	/* reg.h:8905 */
#define B_DCFO GENMASK(7, 0)	/* reg.h:9483 */
#define B_DCFO_COMP_S0_MSK GENMASK(11, 0)	/* reg.h:9509 */
#define B_DCFO_OPT_EN BIT(29)	/* reg.h:9514 */
#define B_DCFO_WEIGHT_MSK GENMASK(27, 24)	/* reg.h:9512 */
#define B_DPD_PWR_CW GENMASK(17, 9)	/* reg.h:9871 */
#define B_DPD_REF GENMASK(8, 0)	/* reg.h:9872 */
#define B_DPD_TSSI_CW GENMASK(26, 18)	/* reg.h:9870 */
#define B_ENABLE_CCK BIT(5)	/* reg.h:8890 */
#define B_FC0_BW_INV GENMASK(6, 0)	/* reg.h:9707 */
#define B_FC0_BW_SET GENMASK(31, 30)	/* reg.h:9703 */
#define B_GNT_BT_WGT_EN BIT(21)	/* reg.h:9025 */
#define B_MAC_SEL_MOD GENMASK(4, 2)	/* reg.h:8949 */
#define B_P0_EN_SOUND_WO_NDP BIT(1)	/* reg.h:9058 */
#define B_P0_RFMODE_FTM_RX GENMASK(11, 0)	/* reg.h:9097 */
#define B_P0_RFMODE_ORI_RX_ALL GENMASK(23, 12)	/* reg.h:9095 */
#define B_P0_RFMODE_ORI_TXRX_FTM_TX GENMASK(31, 4)	/* reg.h:9092 */
#define B_P0_RPL1_20_MASK GENMASK(15, 8)	/* reg.h:9725 */
#define B_P0_RPL1_40_MASK GENMASK(23, 16)	/* reg.h:9724 */
#define B_P0_RPL1_41_MASK GENMASK(31, 24)	/* reg.h:9723 */
#define B_P0_RPL1_BIAS_MASK GENMASK(7, 0)	/* reg.h:9728 */
#define B_P0_RPL1_MASK 0xffffff00	/* reg.h:9726 */
#define B_P0_RPL1_SHIFT 8	/* reg.h:9727 */
#define B_P0_RTL2_42_MASK GENMASK(7, 0)	/* reg.h:9733 */
#define B_P0_RTL2_80_MASK GENMASK(15, 8)	/* reg.h:9732 */
#define B_P0_RTL2_81_MASK GENMASK(23, 16)	/* reg.h:9731 */
#define B_P0_RTL2_8A_MASK GENMASK(31, 24)	/* reg.h:9730 */
#define B_P0_RTL3_82_MASK GENMASK(7, 0)	/* reg.h:9738 */
#define B_P0_RTL3_83_MASK GENMASK(15, 8)	/* reg.h:9737 */
#define B_P0_RTL3_84_MASK GENMASK(23, 16)	/* reg.h:9736 */
#define B_P0_RTL3_89_MASK GENMASK(31, 24)	/* reg.h:9735 */
#define B_P0_TXPW_RSTB_TSSI BIT(31)	/* reg.h:9938 */
#define B_P1_EN_SOUND_WO_NDP BIT(1)	/* reg.h:9412 */
#define B_P1_RFMODE_FTM_RX GENMASK(11, 0)	/* reg.h:9438 */
#define B_P1_RFMODE_ORI_RX_ALL GENMASK(23, 12)	/* reg.h:9436 */
#define B_P1_RFMODE_ORI_TXRX_FTM_TX GENMASK(31, 4)	/* reg.h:9433 */
#define B_P1_TXPW_RSTB_TSSI BIT(31)	/* reg.h:10099 */
#define B_PATH0_5MDET_EN BIT(12)	/* reg.h:9784 */
#define B_PATH0_BAND_SEL_MSK_V1 BIT(17)	/* reg.h:9628 */
#define B_PATH0_BTG_PATH_V1 BIT(22)	/* reg.h:9633 */
#define B_PATH0_BT_SHARE_V1 BIT(19)	/* reg.h:9631 */
#define B_PATH0_R_G_OFST_MASK GENMASK(23, 16)	/* reg.h:9623 */
#define B_PATH1_5MDET_EN BIT(12)	/* reg.h:9798 */
#define B_PATH1_BAND_SEL_MSK_V1 BIT(17)	/* reg.h:9674 */
#define B_PATH1_BTG_PATH_V1 BIT(22)	/* reg.h:9679 */
#define B_PATH1_BT_SHARE_V1 BIT(19)	/* reg.h:9677 */
#define B_PATH1_G_LNA6_OP1DB_V1 GENMASK(31, 24)	/* reg.h:9656 */
#define B_PATH1_G_TIA0_LNA6_OP1DB_V1 GENMASK(7, 0)	/* reg.h:9670 */
#define B_PD_HIT_DIS BIT(9)	/* reg.h:9018 */
#define B_PMAC_GNT_P1 GENMASK(20, 17)	/* reg.h:8938 */
#define B_RXCCA_DIS BIT(31)	/* reg.h:9345 */
#define B_RXHETB_MAX_NSS GENMASK(25, 23)	/* reg.h:9060 */
#define B_RXHE_MAX_NSS GENMASK(16, 14)	/* reg.h:9061 */
#define B_RXHE_USER_MAX GENMASK(13, 6)	/* reg.h:9062 */
#define B_RXHT_MCS_LIMIT GENMASK(9, 8)	/* reg.h:9052 */
#define B_RXSCOBC_TH GENMASK(18, 0)	/* reg.h:9365 */
#define B_RXSCOCCK_TH GENMASK(18, 0)	/* reg.h:9367 */
#define B_RXVHT_MCS_LIMIT GENMASK(22, 21)	/* reg.h:9054 */
#define B_RX_RPL_OFST_CCK_MASK GENMASK(6, 0)	/* reg.h:9363 */
#define B_TXFIR_C01 GENMASK(23, 0)	/* reg.h:9325 */
#define B_TXFIR_C23 GENMASK(23, 0)	/* reg.h:9327 */
#define B_TXFIR_C45 GENMASK(23, 0)	/* reg.h:9329 */
#define B_TXFIR_C67 GENMASK(23, 0)	/* reg.h:9331 */
#define B_TXFIR_C89 GENMASK(23, 0)	/* reg.h:9333 */
#define B_TXFIR_CAB GENMASK(23, 0)	/* reg.h:9335 */
#define B_TXFIR_CCD GENMASK(23, 0)	/* reg.h:9337 */
#define B_TXFIR_CEF GENMASK(23, 0)	/* reg.h:9339 */
#define B_TXSHAPE_TRIANGULAR_CFG GENMASK(25, 24)	/* reg.h:9515 */
#define CFGCH_BAND0_5G 1	/* reg.h:8593 */
#define CFGCH_BAND1_5G 1	/* reg.h:8585 */
#define CFGCH_BW_20M 3	/* reg.h:8603 */
#define MAC_AX_BT_MODE_0_3 0	/* reg.h:94 */
#define MAC_AX_RTK_RATE 5	/* reg.h:3760 */
#define RR_BIASA_TXA GENMASK(19, 16)	/* reg.h:8672 */
#define RR_BIASA_TXG GENMASK(15, 12)	/* reg.h:8673 */
#define RR_CFGCH_BAND0 GENMASK(9, 8)	/* reg.h:8591 */
#define RR_CFGCH_BAND1 GENMASK(17, 16)	/* reg.h:8583 */
#define RR_CFGCH_BCN BIT(13)	/* reg.h:8589 */
#define RR_CFGCH_BW GENMASK(11, 10)	/* reg.h:8601 */
#define RR_CFGCH_BW2 BIT(12)	/* reg.h:8590 */
#define RR_CFGCH_CH GENMASK(7, 0)	/* reg.h:8602 */
#define RR_CFGCH_POW_LCK BIT(15)	/* reg.h:8587 */
#define RR_CFGCH_TRX_AH BIT(14)	/* reg.h:8588 */
#define RR_CFGCH_V1 0x10018	/* reg.h:8582 */
#define RR_LCKST 0xcf	/* reg.h:8782 */
#define RR_LCKST_BIN BIT(0)	/* reg.h:8783 */
#define RR_LCK_TRG 0xd3	/* reg.h:8784 */
#define RR_LCK_TRGSEL BIT(8)	/* reg.h:8785 */
#define RR_LDO 0xb1	/* reg.h:8767 */
#define RR_LDO_SEL GENMASK(8, 6)	/* reg.h:8768 */
#define RR_LPF 0xb7	/* reg.h:8775 */
#define RR_LPF_BUSY BIT(8)	/* reg.h:8776 */
#define RR_LUTWA_M2 GENMASK(4, 0)	/* reg.h:8630 */
#define RR_LUTWD0_LB GENMASK(5, 0)	/* reg.h:8634 */
#define RR_LUTWE2 0xee	/* reg.h:8805 */
#define RR_LUTWE2_RTXBW BIT(2)	/* reg.h:8806 */
#define RR_MMD 0xd5	/* reg.h:8787 */
#define RR_MMD_RST_EN BIT(8)	/* reg.h:8788 */
#define RR_MMD_RST_SYN BIT(6)	/* reg.h:8789 */
#define RR_POW 0xa0	/* reg.h:8759 */
#define RR_POW_SYN GENMASK(3, 2)	/* reg.h:8760 */
#define RR_SX 0xaf	/* reg.h:8764 */
#define RR_SYNFB 0xc5	/* reg.h:8779 */
#define RR_SYNFB_LK BIT(15)	/* reg.h:8780 */
#define RR_SYNLUT 0xdd	/* reg.h:8794 */
#define RR_SYNLUT_MOD BIT(4)	/* reg.h:8795 */
#define RR_TM2 0x43	/* reg.h:8640 */
#define RR_TM2_OFF GENMASK(19, 16)	/* reg.h:8641 */
#define RR_WLSEL 0x02	/* reg.h:8563 */
#define R_ADC_FIFO 0x20fc	/* reg.h:9317 */
#define R_ASSIGN_SBD_OPT_V1 0x4440	/* reg.h:9504 */
#define R_AX_BTC_FUNC_EN 0xDA20	/* reg.h:3656 */
#define R_AX_BT_COEX_CFG_2 0xDA34	/* reg.h:3677 */
#define R_AX_BT_COEX_CFG_5 0xDA6C	/* reg.h:3756 */
#define R_AX_BT_PLT 0xC67C	/* reg.h:2623 */
#define R_AX_CSR_MODE 0xDA40	/* reg.h:3684 */
#define R_AX_GPIO_MUXCFG 0x0040	/* reg.h:81 */
#define R_AX_LTE_CTRL 0xDAF0	/* reg.h:3762 */
#define R_AX_LTE_RDATA 0xDAF8	/* reg.h:3764 */
#define R_AX_LTE_SW_CFG_1 0x0038	/* reg.h:3773 */
#define R_AX_LTE_SW_CFG_2 0x003C	/* reg.h:3801 */
#define R_AX_LTE_WDATA 0xDAF4	/* reg.h:3763 */
#define R_AX_PWR_BY_RATE 0xd2c0	/* reg.h:3547 */
#define R_AX_PWR_COEXT_CTRL 0xD220	/* reg.h:3500 */
#define R_AX_PWR_LMT 0xd2ec	/* reg.h:3553 */
#define R_AX_PWR_MACID_LMT_TABLE0 0xD36C	/* reg.h:3562 */
#define R_AX_PWR_MACID_LMT_TABLE127 0xD568	/* reg.h:3563 */
#define R_AX_PWR_RATE_CTRL 0xD200	/* reg.h:3493 */
#define R_AX_PWR_RATE_OFST_CTRL 0xD204	/* reg.h:3499 */
#define R_AX_PWR_RU_LMT 0xd33c	/* reg.h:3559 */
#define R_AX_PWR_UL_CTRL0 0xD240	/* reg.h:3508 */
#define R_AX_PWR_UL_CTRL2 0xD248	/* reg.h:3509 */
#define R_AX_PWR_UL_TB_1T 0xD28C	/* reg.h:3536 */
#define R_AX_PWR_UL_TB_2T 0xD290	/* reg.h:3540 */
#define R_AX_PWR_UL_TB_CTRL 0xD288	/* reg.h:3534 */
#define R_AX_TDMA_MODE 0xDA4C	/* reg.h:3744 */
#define R_AX_TXRATE_CHK 0xC628	/* reg.h:2590 */
#define R_AX_WL_PRI_MSK 0xDA10	/* reg.h:3645 */
#define R_AX_WMAC_RFMOD 0xC010	/* reg.h:2170 */
#define R_BTC_BREAK_TABLE 0xDA2C	/* reg.h:3670 */
#define R_BTC_BT_COEX_MSK_TABLE 0xDA30	/* reg.h:3673 */
#define R_BT_DYN_DC_EST_EN_V1 0x4420	/* reg.h:9502 */
#define R_CHBW_MOD_V1 0x49C4	/* reg.h:9712 */
#define R_DCFO 0x4264	/* reg.h:9482 */
#define R_DCFO_COMP_S0 0x448C	/* reg.h:9508 */
#define R_DCFO_OPT 0x4494	/* reg.h:9513 */
#define R_DCFO_WEIGHT 0x4490	/* reg.h:9510 */
#define R_FC0_BW_V1 0x49C0	/* reg.h:9702 */
#define R_MAC_PIN_SEL 0x0734	/* reg.h:8903 */
#define R_MAC_SEL 0x09A4	/* reg.h:8944 */
#define R_P0_AGC_RSVD 0x4ACC	/* reg.h:9756 */
#define R_P0_EN_SOUND_WO_NDP 0x0D7C	/* reg.h:9057 */
#define R_P0_RFMODE 0x12AC	/* reg.h:9091 */
#define R_P0_RFMODE_FTM_RX 0x12B0	/* reg.h:9096 */
#define R_P0_RFMODE_ORI_RX 0x12AC	/* reg.h:9094 */
#define R_P0_RPL1 0x49B0	/* reg.h:9722 */
#define R_P0_RPL2 0x49B4	/* reg.h:9729 */
#define R_P0_RPL3 0x49B8	/* reg.h:9734 */
#define R_P1_AGC_RSVD 0x4AD8	/* reg.h:9759 */
#define R_P1_EN_SOUND_WO_NDP 0x2D7C	/* reg.h:9411 */
#define R_P1_RFMODE 0x32AC	/* reg.h:9432 */
#define R_P1_RFMODE_FTM_RX 0x32B0	/* reg.h:9437 */
#define R_P1_RFMODE_ORI_RX 0x32AC	/* reg.h:9435 */
#define R_P1_RPL1 0x4A00	/* reg.h:9743 */
#define R_P1_RPL2 0x4A04	/* reg.h:9744 */
#define R_P1_RPL3 0x4A08	/* reg.h:9745 */
#define R_PATH0_5MDET_V1 0x46F8	/* reg.h:9783 */
#define R_PATH0_BAND_SEL_V1 0x4738	/* reg.h:9627 */
#define R_PATH0_BTG_PATH_V1 0x4738	/* reg.h:9632 */
#define R_PATH0_BT_SHARE_V1 0x4738	/* reg.h:9630 */
#define R_PATH0_G_TIA1_LNA6_OP1DB_V1 0x4694	/* reg.h:9622 */
#define R_PATH1_5MDET_V1 0x47B8	/* reg.h:9797 */
#define R_PATH1_BAND_SEL_V1 0x4AA4	/* reg.h:9673 */
#define R_PATH1_BTG_PATH_V1 0x4AA4	/* reg.h:9678 */
#define R_PATH1_BT_SHARE_V1 0x4AA4	/* reg.h:9676 */
#define R_PATH1_G_LNA6_OP1DB_V1 0x476C	/* reg.h:9655 */
#define R_PATH1_G_TIA0_LNA6_OP1DB_V1 0x4778	/* reg.h:9669 */
#define R_PATH1_G_TIA1_LNA6_OP1DB_V1 0x4778	/* reg.h:9671 */
#define R_PD_CTRL 0x0C3C	/* reg.h:9017 */
#define R_PMAC_GNT 0x0980	/* reg.h:8935 */
#define R_RXCCA 0x2344	/* reg.h:9344 */
#define R_RXHE 0x0D80	/* reg.h:9059 */
#define R_RXHT_MCS_LIMIT 0x0D18	/* reg.h:9051 */
#define R_RXSCOBC 0x23B0	/* reg.h:9364 */
#define R_RXSCOCCK 0x23B4	/* reg.h:9366 */
#define R_RXVHT_MCS_LIMIT 0x0D18	/* reg.h:9053 */
#define R_RX_RPL_OFST 0x23AC	/* reg.h:9362 */
#define R_TXFIR0 0x2300	/* reg.h:9324 */
#define R_TXFIR2 0x2304	/* reg.h:9326 */
#define R_TXFIR4 0x2308	/* reg.h:9328 */
#define R_TXFIR6 0x230c	/* reg.h:9330 */
#define R_TXFIR8 0x2310	/* reg.h:9332 */
#define R_TXFIRA 0x2314	/* reg.h:9334 */
#define R_TXFIRC 0x2318	/* reg.h:9336 */
#define R_TXFIRE 0x231c	/* reg.h:9338 */
#define BTC_BT_SS_GROUP 0x0	/* coex.h:96 */
#define BTC_BT_TX_GROUP 0x2	/* coex.h:97 */


/*
 * Stage 3, interrupts and RX: the status bits the interrupt handler clears
 * and the RX filter bits of a scan, taken mechanically from reg.h and pci.h
 * (the comment gives the line).
 */
#define B_AX_A_BCN_CHK_EN BIT(7)	/* reg.h:3340 */
#define B_AX_A_MC BIT(3)	/* reg.h:3344 */
#define B_AX_A_BC BIT(2)	/* reg.h:3345 */
#define B_AX_A_A1_MATCH BIT(1)	/* reg.h:3346 */
#define B_AX_RX_FLTR_CFG_MASK ((uint32_t)~B_AX_RX_MPDU_MAX_LEN_MASK)	/* reg.h:3353 */
#define B_AX_RDU_INT BIT(19)	/* pci.h:221 */
#define B_AX_RPQBD_FULL_INT BIT(20)	/* pci.h:220 */
#define B_AX_RPQDMA_INT BIT(2)	/* pci.h:238 */
#define B_AX_RXP1DMA_INT BIT(1)	/* pci.h:239 */
#define B_AX_RXDMA_INT BIT(0)	/* pci.h:240 */

/*
 * Stage 4a, TX and the station interface: the port 0 registers of
 * rtw89_mac_port_update() and the indirect access window of the MAC ID
 * tables, taken mechanically from reg.h and mac.h (the comment gives the
 * line). R_AX_INDIR_ACCESS_ENTRY lies at 256 KiB, see RTWX_MMIO_WINDOW.
 */
#define R_AX_FILTER_MODEL_ADDR 0x0C04	/* reg.h:357 */
#define R_AX_PORT_CFG_P0 0xC400	/* reg.h:2381 */
#define B_AX_BRK_SETUP BIT(16)	/* reg.h:2386 */
#define B_AX_TBTT_PROHIB_EN BIT(13)	/* reg.h:2389 */
#define B_AX_BCNTX_EN BIT(12)	/* reg.h:2390 */
#define B_AX_NET_TYPE_MASK GENMASK(11, 10)	/* reg.h:2391 */
#define B_AX_TSFTR_RST BIT(5)	/* reg.h:2396 */
#define B_AX_RX_BSSID_FIT_EN BIT(4)	/* reg.h:2397 */
#define B_AX_TSF_UDT_EN BIT(3)	/* reg.h:2398 */
#define B_AX_PORT_FUNC_EN BIT(2)	/* reg.h:2399 */
#define B_AX_TXBCN_RPT_EN BIT(1)	/* reg.h:2400 */
#define B_AX_RXBCN_RPT_EN BIT(0)	/* reg.h:2401 */
#define R_AX_TBTT_PROHIB_P0 0xC404	/* reg.h:2403 */
#define B_AX_TBTT_HOLD_MASK GENMASK(27, 16)	/* reg.h:2408 */
#define B_AX_TBTT_SETUP_MASK GENMASK(7, 0)	/* reg.h:2409 */
#define R_AX_BCN_AREA_P0 0xC408	/* reg.h:2411 */
#define B_AX_BCN_MSK_AREA_MASK GENMASK(27, 16)	/* reg.h:2416 */
#define R_AX_BCNERLYINT_CFG_P0 0xC40C	/* reg.h:2419 */
#define B_AX_BCNERLY_MASK GENMASK(11, 0)	/* reg.h:2424 */
#define R_AX_TBTTERLYINT_CFG_P0 0xC40E	/* reg.h:2426 */
#define B_AX_TBTTERLY_MASK GENMASK(11, 0)	/* reg.h:2431 */
#define R_AX_TBTT_AGG_P0 0xC412	/* reg.h:2433 */
#define B_AX_TBTT_AGG_NUM_MASK GENMASK(15, 8)	/* reg.h:2438 */
#define R_AX_BCN_SPACE_CFG_P0 0xC414	/* reg.h:2440 */
#define B_AX_BCN_SPACE_MASK GENMASK(15, 0)	/* reg.h:2446 */
#define R_AX_DTIM_CTRL_P0 0xC426	/* reg.h:2480 */
#define B_AX_DTIM_NUM_MASK GENMASK(15, 8)	/* reg.h:2485 */
#define R_AX_BCN_CNT_TMR_P0 0xC434	/* reg.h:2497 */
#define R_AX_MBSSID_CTRL 0xC568	/* reg.h:2526 */
#define B_AX_P0MB_ALL_MASK GENMASK(23, 1)	/* reg.h:2528 */
#define R_AX_P0MB_HGQ_WINDOW_CFG_0 0xC590	/* reg.h:2546 */
#define R_AX_MBSSID_DROP_0 0xC63C	/* reg.h:2604 */
#define B_AX_PORT_DROP_4_0_MASK GENMASK(20, 16)	/* reg.h:2608 */
#define R_AX_PTCL_BSS_COLOR_0 0xC6A0	/* reg.h:2637 */
#define B_AX_BSS_COLOB_AX_PORT_0_MASK GENMASK(5, 0)	/* reg.h:2642 */
#define R_AX_MD_TSFT_STMP_CTL 0xCA08	/* reg.h:2995 */
#define B_AX_UPD_HGQMD BIT(1)	/* reg.h:2999 */
#define B_AX_UPD_TIMIE BIT(0)	/* reg.h:3000 */
#define R_AX_BCN_PSR_RPT_P0 0xCE84	/* reg.h:3406 */
#define B_AX_BCAID_P0_MASK GENMASK(10, 0)	/* reg.h:3408 */
#define R_AX_INDIR_ACCESS_ENTRY 0x40000	/* mac.h:302 */


/*
 * Stage 5b, 40 and 80 MHz channels: the RF bandwidth codes, the CCK primary
 * channel and the 5 MHz edge mask, taken mechanically from reg.h (the
 * comment gives the line); BB addresses are relative to RTW89_PHY_CR_BASE.
 */
#define CFGCH_BW_40M 2	/* reg.h:8604 */
#define CFGCH_BW_80M 1	/* reg.h:8605 */
#define R_RXSC 0x237C	/* reg.h:9348 */
#define B_RXSC_EN BIT(0)	/* reg.h:9349 */
#define B_PATH0_5MDET_SB2 BIT(8)	/* reg.h:9785 */
#define B_PATH0_5MDET_SB0 BIT(6)	/* reg.h:9786 */
#define B_PATH0_5MDET_TH GENMASK(5, 0)	/* reg.h:9787 */
#define B_PATH1_5MDET_SB2 BIT(8)	/* reg.h:9799 */
#define B_PATH1_5MDET_SB0 BIT(6)	/* reg.h:9800 */
#define B_PATH1_5MDET_TH GENMASK(5, 0)	/* reg.h:9801 */


#endif	/* _IF_RTWX_REG_H_ */
