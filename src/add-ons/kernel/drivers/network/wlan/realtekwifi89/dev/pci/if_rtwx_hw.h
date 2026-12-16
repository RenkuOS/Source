/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Data layouts of the RTL8852B taken from Linux v7.3.9 (commit
 * d88db0afbbce) drivers/net/wireless/realtek/rtw89: pci.h, core.h and
 * fw.h. Those files are licensed GPL-2.0 OR BSD-3-Clause; they are used
 * here under BSD-3-Clause. The comments give the file and line each layout
 * comes from.
 */
#ifndef _IF_RTWX_HW_H_
#define _IF_RTWX_HW_H_


/*!	A TX or RX buffer descriptor (pci.h:1466-1534); the DMA address is
	below 4 GB, so the high bits in "option" stay 0.
*/
struct rtwx_pci_bd {
	uint16_t			length;
	uint16_t			option;
	uint32_t			address;
} __attribute__((packed));


/*!	What the probe reads from the efuse; the fields rtw89 keeps in
	struct rtw89_efuse that later stages need.
*/
struct rtwx_efuse {
	bool				valid;			// autoload done
	bool				power_k_valid;
	bool				secure_boot;
	uint8_t				addr[6];
	uint8_t				rfe_type;
	uint8_t				xtal_cap;
	uint8_t				thermal[2];		// path A, B
};


/*!	The image selected from the firmware file (struct rtw89_fw_suit). */
struct rtwx_firmware {
	const uint8_t*		data;
	size_t				size;
	uint8_t				type;
	uint8_t				cv;
	uint8_t				major;
	uint8_t				minor;
	uint8_t				sub;
	uint8_t				index;
	uint32_t			commit;
	uint8_t				cmd_version;
};


#endif	/* _IF_RTWX_HW_H_ */
