/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _FACETIMEHD_REGS_H
#define _FACETIMEHD_REGS_H


#include <stdint.h>


/* PCI identification */
#define PCI_VENDOR_BROADCOM				0x14e4
#define PCI_DEVICE_BCM1570				0x1570

/* PCI BAR indices */
#define FTHD_BAR_S2_IO					0
#define FTHD_BAR_S2_MEM					2
#define FTHD_BAR_ISP_IO					4

/* PCI config space IRQ control registers on BCM1570 */
#define FTHD_PCI_CFG_IRQ_ACK			0x90
#define FTHD_PCI_CFG_IRQ_MASK			0x94
#define FTHD_PCI_CFG_IRQ_ENABLE_BIT		0x200

/* S2 PCIe link & misc registers (BAR 0) */
#define S2_PCIE_LINK_D000				0xd000
#define S2_PCIE_LINK_D120				0xd120
#define S2_PCIE_LINK_D124				0xd124
#define S2_PCIE_LINK_D128				0xd128
#define S2_PCIE_LINK_D12C				0xd12c
#define S2_REG_D104						0xd104
#define S2_REG_D108						0xd108

/* S2 DDR pre-init registers */
#define S2_DDR_PREINIT_BASE				0x1100
#define S2_DDR_PREINIT_COUNT			8

/* S2 PLL registers */
#define S2_PLL_REFCLK					0x0004
#define S2_PLL_REFCLK_25MHZ				(1u << 3)
#define S2_PLL_CMU_STATUS				0x000c
#define S2_PLL_CMU_STATUS_LOCKED		(1u << 15)
#define S2_PLL_CTRL_14					0x0014
#define S2_PLL_CTRL_20					0x0020
#define S2_PLL_CTRL_24					0x0024
#define S2_PLL_CTRL_2C					0x002c
#define S2_PLL_CTRL_9C					0x009c
#define S2_PLL_STATUS_A8				0x00a8
#define S2_PLL_BYPASS					(1u << 0)
#define S2_PLL_CTRL_100					0x0100
#define S2_PLL_CTRL_510					0x0510

/* S2 DDR controller registers */
#define S2_DDR_2004						0x2004
#define S2_DDR_2008						0x2008
#define S2_DDR_2014						0x2014
#define S2_DDR_STATUS_2018				0x2018
#define S2_DDR_STATUS_BUSY				(1u << 0)
#define S2_DDR_20A0						0x20a0
#define S2_DDR_20A4						0x20a4
#define S2_DDR_20A8						0x20a8
#define S2_DDR_20B0						0x20b0
#define S2_DDR_20F8						0x20f8
#define S2_DDR_2118						0x2118
#define S2_DDR_PLL_STATUS_241C			0x241c
#define S2_DDR_PLL_STATUS_241C_LOCKED	(1u << 10)
#define S2_DDR_2424						0x2424
#define S2_DDR_2430						0x2430
#define S2_DDR_2434						0x2434
#define S2_DDR_2438						0x2438
#define S2_DDR_PLL_STATUS_2444			0x2444
#define S2_DDR_PLL_STATUS_2444_LOCKED	(1u << 13)

/* S2 DDR40 PHY registers */
#define S2_DDR40_PHY_PLL_STATUS			0x2810
#define S2_DDR40_PHY_PLL_STATUS_LOCKED	(1u << 0)
#define S2_DDR40_PHY_PLL_CFG			0x2814
#define S2_DDR40_PHY_PLL_DIV			0x281c
#define S2_DDR40_PHY_AUX_CTL			0x2820
#define S2_DDR40_PHY_VDL_OVR_COARSE		0x2830
#define S2_DDR40_PHY_VDL_OVR_FINE		0x2834
#define S2_DDR40_PHY_ZQ_PVT_COMP_CTL	0x283c
#define S2_DDR40_PHY_DRV_PAD_CTL		0x2840
#define S2_DDR40_PHY_VDL_CTL			0x2848
#define S2_DDR40_PHY_VDL_STATUS			0x284c
#define S2_DDR40_PHY_VDL_STEP_MASK		0x0ffc
#define S2_DDR40_PHY_VDL_STEP_SHIFT		2
#define S2_DDR40_PHY_VDL_CHAN_STATUS	0x2854
#define S2_DDR40_PHY_VTT_CTL			0x285c
#define S2_DDR40_PHY_VTT_CONNECTIONS	0x2864
#define S2_DDR40_PHY_VTT_OVERRIDE		0x2868
#define S2_DDR40_STRAP_CTL				0x28b0
#define S2_DDR40_STRAP_CTL_2			0x28b4
#define S2_DDR40_STRAP_STATUS			0x28b8
#define S2_DDR40_WL_RD_DATA_DLY			0x2b60
#define S2_DDR40_WL_READ_CTL			0x2b64
#define S2_DDR40_WL_IDLE_PAD_CTL		0x2ba0
#define S2_DDR40_WL_DRV_PAD_CTL			0x2ba4
#define S2_DDR40_WL_CLK_PAD_DISABLE		0x2ba8
#define S2_DDR40_WL_WR_PREAMBLE_MODE	0x2bac

#define S2_REG_3200						0x3200
#define S2_REG_3204						0x3204
#define S2_REG_3208						0x3208

/* S2 IOMMU page table in BAR 0: 4096 32-bit PFN entries */
#define S2_IOMMU_TABLE_BASE				0x9000
#define S2_IOMMU_PAGE_COUNT				4096
#define S2_IOMMU_ISP_ADDR_BASE			0xc0000000u

/* ISP MMIO registers (BAR 4) */
#define ISP_FW_CHAN_START				0x00128
#define ISP_FW_CHAN_END					0x00220
#define ISP_REG_40004					0x40004
#define ISP_REG_40008					0x40008
#define ISP_IRQ_STATUS					0x41000
#define ISP_IRQ_ENABLE					0x41004
#define ISP_IRQ_DOORBELL				0x41020
#define ISP_IRQ_CLEAR					0x41024
#define ISP_IRQ_PENDING_MASK			0x000f0

#define ISP_FW_CHAN_CTRL				0xc3000
#define ISP_FW_QUEUE_CTRL				0xc3004
#define ISP_FW_SIZE						0xc3008
#define ISP_FW_HEAP_SIZE				0xc300c
#define ISP_FW_HEAP_ADDR				0xc3010
#define ISP_FW_HEAP_SIZE2				0xc3014
#define ISP_REG_C3018					0xc3018
#define ISP_REG_C301C					0xc301c

#define ISP_HANDSHAKE_MAGIC				0x08042006u
#define ISP_POWERDOWN_MARKER			0xf7fbdff9u

/* S2 DDR memory constants */
#define FTHD_S2_FW_REGION_SIZE			0x00800000u	/* 8 MiB */
#define FTHD_S2_DDR_VERIFY_WORDS		128
#define FTHD_FW_MAX_HEAP_SIZE			0x00400000u	/* 4 MiB */

/* IPC ring buffer entry layout (in S2 MEM) */
#define FTHD_RING_ENTRY_SIZE			64
#define FTHD_RING_OFF_ADDR_FLAGS		0
#define FTHD_RING_OFF_REQ_SIZE			4
#define FTHD_RING_OFF_RESP_SIZE			8

#define FTHD_CHAN_TYPE_H2T				0
#define FTHD_CHAN_TYPE_T2H				1

/* Frame rate scaling: 1/256 fps */
#define FTHD_FPS_SCALE					256u
#define FTHD_FPS_MIN					(2u * FTHD_FPS_SCALE)
#define FTHD_FPS_MAX					(30u * FTHD_FPS_SCALE)
#define FTHD_AE_FPS_MIN					(5u * FTHD_FPS_SCALE)

/* Firmware IPC opcodes */
enum fthd_isp_opcode {
	CISP_CMD_START							= 0x0000,
	CISP_CMD_STOP							= 0x0001,
	CISP_CMD_CONFIG_GET						= 0x0003,
	CISP_CMD_PRINT_ENABLE					= 0x0004,
	CISP_CMD_POWER_DOWN						= 0x000a,
	CISP_CMD_CH_START						= 0x0100,
	CISP_CMD_CH_STOP						= 0x0101,
	CISP_CMD_CH_BUFFER_RETURN				= 0x0104,
	CISP_CMD_CH_CAMERA_CONFIG_GET			= 0x0106,
	CISP_CMD_CH_CAMERA_CONFIG_SELECT		= 0x0107,
	CISP_CMD_CH_INFO_GET					= 0x010d,
	CISP_CMD_CH_BUFFER_RECYCLE_MODE_SET		= 0x010e,
	CISP_CMD_CH_BUFFER_RECYCLE_START		= 0x010f,
	CISP_CMD_CH_SET_FILE_LOAD				= 0x0111,
	CISP_CMD_CH_SIF_PIXEL_FORMAT_SET		= 0x0115,
	CISP_CMD_CH_CAMERA_ERR_HANDLE_CONFIG	= 0x0124,
	CISP_CMD_CH_AE_FRAME_RATE_MAX_SET		= 0x0208,
	CISP_CMD_CH_AE_FRAME_RATE_MIN_SET		= 0x020a,
	CISP_CMD_CH_AE_SPEED_SET				= 0x0218,
	CISP_CMD_CH_AE_STABILITY_SET			= 0x021a,
	CISP_CMD_CH_AE_STABILITY_TO_STABLE_SET	= 0x0229,
	CISP_CMD_CH_AWB_START					= 0x0300,
	CISP_CMD_CH_AWB_STOP					= 0x0301,
	CISP_CMD_CH_CROP_SET					= 0x0801,
	CISP_CMD_CH_OUTPUT_CONFIG_SET			= 0x0b01,
	CISP_CMD_CH_SCALER_BRIGHTNESS_SET		= 0x0b02,
	CISP_CMD_CH_SCALER_CONTRAST_SET			= 0x0b03,
	CISP_CMD_CH_SCALER_SATURATION_SET		= 0x0b04,
	CISP_CMD_CH_SCALER_HUE_SET				= 0x0b05,
	CISP_CMD_CH_DRC_START					= 0x0c00,
	CISP_CMD_CH_FACE_DETECTION_START		= 0x0d00,
	CISP_CMD_CH_FACE_DETECTION_STOP			= 0x0d01,
	CISP_CMD_CH_FACE_DETECTION_DISABLE		= 0x0d04,
	CISP_CMD_CH_FACE_DETECTION_ENABLE		= 0x0d05,
	CISP_CMD_APPLE_CH_STREAMING_MODE_SET	= 0x8106,
	CISP_CMD_APPLE_CH_AE_METERING_MODE_SET	= 0x8206,
	CISP_CMD_APPLE_CH_TEMPORAL_FILTER_START	= 0xc100,
	CISP_CMD_APPLE_CH_TEMPORAL_FILTER_STOP	= 0xc101,
	CISP_CMD_APPLE_CH_MOTION_HISTORY_START	= 0xc102,
	CISP_CMD_APPLE_CH_MOTION_HISTORY_STOP	= 0xc103,
	CISP_CMD_APPLE_CH_TEMPORAL_FILTER_ENABLE = 0xc113,
	CISP_CMD_APPLE_CH_TEMPORAL_FILTER_DISABLE = 0xc114,
	CISP_CMD_APPLE_CH_TONE_CURVE_ADAPT_START = 0xc300,
};

/* Wire-format structures exchanged with ISP firmware over S2 MEM */
struct fthd_isp_fw_args {
	uint32_t	version;
	uint32_t	fw_arg;
	uint32_t	full_stats_mode;
} __attribute__((packed));

struct fthd_isp_chan_desc {
	char		name[64];
	uint32_t	type;
	uint32_t	source;
	uint32_t	size;
	uint32_t	offset;
} __attribute__((packed));

struct fthd_isp_cmd_hdr {
	uint32_t	reserved;
	uint16_t	opcode;
	uint16_t	status;
} __attribute__((packed));

struct fthd_cmd_u32 {
	uint32_t	value;
} __attribute__((packed));

struct fthd_cmd_ch_u32 {
	uint32_t	channel;
	uint32_t	value;
} __attribute__((packed));

struct fthd_cmd_ch_u16 {
	uint32_t	channel;
	uint16_t	value;
	uint16_t	reserved;
} __attribute__((packed));

struct fthd_cmd_set_file {
	uint32_t	reserved;
	uint32_t	addr;
	uint32_t	length;
} __attribute__((packed));

struct fthd_cmd_ch_info {
	uint32_t	field0;
	uint32_t	field4;
	uint32_t	field8;
	uint32_t	fieldc;
	uint16_t	sensor_id0;
	uint16_t	field12;
	uint32_t	field14;
	uint16_t	sensor_id1;
	uint16_t	field1a;
	uint32_t	field1c;
	uint32_t	field20;
	uint8_t		reserved0[52];
	uint32_t	sensor_count;
	uint8_t		reserved1[40];
	uint8_t		sensor_serial[8];
	uint8_t		module_serial[18];
} __attribute__((packed));

struct fthd_cmd_cam_config {
	uint32_t	fields[8];
} __attribute__((packed));

struct fthd_cmd_ch_cam_config {
	uint32_t	reserved;
	uint32_t	channel;
	uint8_t		data[88];
} __attribute__((packed));

struct fthd_cmd_ch_crop {
	uint32_t	channel;
	uint32_t	x;
	uint32_t	y;
	uint32_t	width;
	uint32_t	height;
} __attribute__((packed));

struct fthd_cmd_ch_output_config {
	uint32_t	channel;
	uint32_t	width;
	uint32_t	height;
	uint32_t	reserved0;
	uint32_t	pixel_format;
	uint32_t	stride;
	uint32_t	width_dup;
	uint32_t	flags;
} __attribute__((packed));

struct fthd_cmd_ch_sif_format {
	uint32_t	channel;
	uint8_t		param1;
	uint8_t		param2;
	uint8_t		reserved0;
	uint8_t		reserved1;
} __attribute__((packed));

struct fthd_cmd_ch_err_handle {
	uint32_t	channel;
	uint16_t	param1;
	uint16_t	param2;
} __attribute__((packed));

struct fthd_cmd_ch_streaming_mode {
	uint32_t	channel;
	uint16_t	mode;
	uint16_t	reserved;
} __attribute__((packed));

struct fthd_dma_desc {
	uint32_t	addr0;
	uint32_t	addr1;
	uint32_t	addr2;
	uint32_t	reserved0;
	uint32_t	reserved1;
	uint32_t	reserved2;
	uint32_t	count;
	uint32_t	pool;
	uint64_t	tag;
} __attribute__((packed));

struct fthd_dma_desc_list {
	uint32_t				field0;
	uint32_t				count;
	struct fthd_dma_desc	desc[4];
	uint8_t					padding[216];
} __attribute__((packed));

#define FTHD_DMA_DESC_LIST_SIZE			0x180


#endif /* _FACETIMEHD_REGS_H */
