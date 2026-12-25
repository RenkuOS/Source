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


/*!	The fields of struct rtw89_rx_desc_info (core.h) the AX path uses. */
struct rtwx_rx_desc_info {
	uint16_t	pkt_size;
	uint8_t		pkt_type;
	uint8_t		drv_info_size;
	bool		long_rxdesc;
	bool		mac_info_valid;
	uint8_t		bw;
	uint16_t	data_rate;
	uint8_t		gi_ltf;
	uint8_t		ppdu_cnt;
	bool		icv_err;
	bool		crc32_err;
	bool		addr1_match;
	bool		hw_dec;
	bool		sw_dec;
	uint8_t		frame_type;
	uint32_t	offset;			// of the payload, from the buffer start
};


/* enum rtw89_net_type, rtw89_wifi_role, rtw89_upd_mode and rtw89_self_role
   (core.h:249-286) */
#define RTW89_NET_TYPE_NO_LINK		0
#define RTW89_NET_TYPE_INFRA		2
#define RTW89_WIFI_ROLE_STATION		1
#define RTW89_ROLE_CREATE			0
#define RTW89_SELF_ROLE_CLIENT		0


/*!	What rtw89_phy_ra_sta_update() takes from the AP's ieee80211_link_sta:
	its rates as a bitmap of the band's rate list (bit 0 CCK 1M on 2 GHz,
	OFDM 6M on 5 GHz), its HT RX MCS mask or VHT MCS map and capabilities,
	the bandwidth of the link, its spatial streams, and the signal in
	rtw89's raw units (2 per dB, +110 dBm).
*/
struct rtwx_ra_input {
	uint16_t			supp_rates;
	bool				ht;
	uint8_t				ht_rx_mask[4];
	bool				vht;
	uint16_t			vht_rx_mcs_map;	// 2 bits per stream, as in the IE
	uint8_t				bw;				// RTW89_CHANNEL_WIDTH_*
	bool				sgi;			// for that bandwidth
	bool				stbc;
	bool				ldpc;
	uint8_t				rx_nss;
	uint8_t				rssi;
};


/*!	The fields of struct rtw89_vif_link a station uses (core.h): MAC ID 0,
	port 0, MAC and PHY 0, address and BSSID CAM entry 0.
*/
struct rtwx_vif {
	uint8_t				mac_id;
	uint8_t				port;
	uint8_t				net_type;
	uint8_t				wifi_role;
	uint8_t				self_role;
	uint8_t				bssid[6];
	uint16_t			aid;
	uint16_t			beacon_int;		// TU, from the BSS
	uint8_t				dtim;
	// the security CAM entries of the address CAM (struct
	// rtw89_addr_cam_entry, core.h:4576-4600): 0-1 pairwise, 2-4 group
	uint8_t				sec_ent_valid;
	uint8_t				sec_ent[7];
	uint8_t				sec_ent_keyid[7];
};


#endif	/* _IF_RTWX_HW_H_ */
