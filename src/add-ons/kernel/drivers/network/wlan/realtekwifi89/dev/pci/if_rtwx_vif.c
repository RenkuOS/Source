/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The station interface of the RTL8852B (generation AX): the MAC port,
 * the MAC ID tables and the firmware's view of the role, the join state
 * and the address CAM, as rtw89 sets them up when mac80211 adds a station
 * interface. One interface, MAC ID 0, port 0, address and BSSID CAM entry
 * 0. Ported from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: mac.c, mac.h, fw.c, fw.h, cam.c,
 * cam.h, core.c and core.h. Those files are licensed GPL-2.0 OR
 * BSD-3-Clause; they are used here under BSD-3-Clause. The comments give
 * the file and line each function comes from.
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

#include "if_rtwxvar.h"


/* mac.c:4547-4555 */
#define BCN_INTERVAL					100
#define BCN_ERLY_DEF					160
#define BCN_SETUP_DEF					2
#define BCN_HOLD_DEF					200
#define BCN_MASK_DEF					0
#define TBTT_ERLY_DEF					5
#define TBTT_AGG_DEF					1
#define BCN_ERLY_SET_DLY				(10 * 2)

/* the MAC ID tables (mac.h) */
#define CMAC_TBL_BASE_ADDR				0x18840000	/* mac.h:310 */
#define DMAC_TBL_BASE_ADDR				0x18800000	/* mac.h:316 */
#define CCTL_INFO_SIZE					32			/* mac.h:353 */

/* enum rtw89_rf_path_bit (core.h:927-933) */
#define RF_A							BIT(0)
#define RF_B							BIT(1)
#define RF_AB							(RF_A | RF_B)

/* H2C categories, classes and functions (fw.h:4691-4880) */
#define H2C_CAT_MAC						0x1
#define H2C_CAT_OUTSRC					0x2
#define H2C_CL_OUTSRC_RA				0x1
#define H2C_FUNC_OUTSRC_RA_MACIDCFG		0x0
#define H2C_FUNC_USR_EDCA				0xF
#define H2C_CL_MAC_SEC_CAM				0xa
#define H2C_FUNC_MAC_SEC_UPD			0x1
#define H2C_CL_BA_CAM					0xc
#define H2C_FUNC_MAC_BA_CAM				0x0

/* struct rtw89_h2c_ba_cam (fw.h:1920-1935); the 8852B has BA CAM v0 with
   two static entries (rtw8852b.c:1017-1019) */
#define RTWX_BA_CAM_H2C_LEN				8
#define RTW89_H2C_BA_CAM_W0_VALID		BIT(0)
#define RTW89_H2C_BA_CAM_W0_INIT_REQ	BIT(1)
#define RTW89_H2C_BA_CAM_W0_ENTRY_IDX	GENMASK(3, 2)
#define RTW89_H2C_BA_CAM_W0_TID			GENMASK(7, 4)
#define RTW89_H2C_BA_CAM_W0_MACID		GENMASK(15, 8)
#define RTW89_H2C_BA_CAM_W0_BMAP_SIZE	GENMASK(19, 16)
#define RTW89_H2C_BA_CAM_W0_SSN			GENMASK(31, 20)
#define H2C_CL_MAC_FW_OFLD				0x9
#define H2C_CL_MAC_FR_EXCHG				0x5
#define H2C_FUNC_MAC_CCTLINFO_UD		0x2
#define H2C_CL_MAC_ADDR_CAM_UPDATE		0x6
#define H2C_FUNC_MAC_ADDR_CAM_UPD		0x0
#define H2C_CL_MAC_MEDIA_RPT			0x8
#define H2C_FUNC_MAC_JOININFO			0x0
#define H2C_FUNC_MAC_FWROLE_MAINTAIN	0x4
#define H2C_FUNC_MAC_MACID_PAUSE		0x8

/* struct rtw89_h2c_role_maintain (fw.h:1809-1819) */
#define RTW89_H2C_ROLE_MAINTAIN_W0_MACID		GENMASK(7, 0)
#define RTW89_H2C_ROLE_MAINTAIN_W0_SELF_ROLE	GENMASK(9, 8)
#define RTW89_H2C_ROLE_MAINTAIN_W0_UPD_MODE		GENMASK(12, 10)
#define RTW89_H2C_ROLE_MAINTAIN_W0_WIFI_ROLE	GENMASK(16, 13)
#define RTW89_H2C_ROLE_MAINTAIN_W0_BAND			GENMASK(18, 17)
#define RTW89_H2C_ROLE_MAINTAIN_W0_PORT			GENMASK(21, 19)

/* struct rtw89_h2c_join (fw.h:1827-1849) */
#define RTW89_H2C_JOININFO_W0_MACID		GENMASK(7, 0)
#define RTW89_H2C_JOININFO_W0_OP		BIT(8)
#define RTW89_H2C_JOININFO_W0_BAND		BIT(9)
#define RTW89_H2C_JOININFO_W0_WMM		GENMASK(11, 10)
#define RTW89_H2C_JOININFO_W0_TGR		BIT(12)
#define RTW89_H2C_JOININFO_W0_PORT_ID	GENMASK(23, 21)
#define RTW89_H2C_JOININFO_W0_NET_TYPE	GENMASK(25, 24)
#define RTW89_H2C_JOININFO_W0_WIFI_ROLE	GENMASK(29, 26)
#define RTW89_H2C_JOININFO_W0_SELF_ROLE	GENMASK(31, 30)

/* struct rtw89_h2c_addr_cam_v0 (cam.h:15-117) */
#define RTWX_ADDR_CAM_H2C_LEN			60
#define ADDR_CAM_W1_IDX					GENMASK(7, 0)
#define ADDR_CAM_W1_OFFSET				GENMASK(15, 8)
#define ADDR_CAM_W1_LEN					GENMASK(23, 16)
#define ADDR_CAM_W2_VALID				BIT(0)
#define ADDR_CAM_W2_NET_TYPE			GENMASK(2, 1)
#define ADDR_CAM_W2_MASK_SEL			GENMASK(15, 14)
#define ADDR_CAM_W2_SMA_HASH			GENMASK(23, 16)
#define ADDR_CAM_W2_TMA_HASH			GENMASK(31, 24)
#define ADDR_CAM_W3_BSSID_CAM_IDX		GENMASK(5, 0)
#define ADDR_CAM_W8_MACID				GENMASK(7, 0)
#define ADDR_CAM_W8_PORT_INT			GENMASK(10, 8)
#define ADDR_CAM_W8_TSF_SYNC			GENMASK(13, 11)
#define ADDR_CAM_W9_AID12				GENMASK(11, 0)
#define ADDR_CAM_W9_SEC_ENT_MODE		GENMASK(17, 16)
#define ADDR_CAM_W9_SEC_ENT0_KEYID		GENMASK(19, 18)
#define ADDR_CAM_W10_SEC_ENT_VALID		GENMASK(7, 0)
#define ADDR_CAM_W12_BSSID_IDX			GENMASK(7, 0)
#define ADDR_CAM_W12_BSSID_OFFSET		GENMASK(15, 8)
#define ADDR_CAM_W12_BSSID_LEN			GENMASK(23, 16)
#define ADDR_CAM_W13_BSSID_VALID		BIT(0)
#define ADDR_CAM_W13_BSSID_MASK			GENMASK(7, 2)
#define ADDR_CAM_ENT_SIZE				0x40		/* mac.h:15 */
#define BSSID_CAM_ENT_SIZE				0x08		/* mac.h:17 */
#define RTW89_BSSID_MATCH_ALL			GENMASK(5, 0)	/* cam.h:12 */
#define RTW89_NO_MSK					0			/* core.h:288-293 */
#define RTW89_ADDR_CAM_SEC_NORMAL		2			/* core.h:310 */

/* the CMAC table H2C (fw.c:3644, fw.h:734-1394) */
#define H2C_CMC_TBL_LEN					68

/* struct rtw89_h2c_ra (fw.h:420-454) */
#define RTWX_RA_H2C_LEN					16
#define RTW89_H2C_RA_W0_MODE			GENMASK(5, 1)
#define RTW89_H2C_RA_W0_BW_CAP			GENMASK(7, 6)
#define RTW89_H2C_RA_W0_MACID			GENMASK(15, 8)
#define RTW89_H2C_RA_W0_INIT_RATE_LV	GENMASK(19, 18)
#define RTW89_H2C_RA_W0_UPD_ALL			BIT(20)
#define RTW89_H2C_RA_W0_SGI				BIT(21)
#define RTW89_H2C_RA_W0_LDPC			BIT(22)
#define RTW89_H2C_RA_W0_STBC			BIT(23)
#define RTW89_H2C_RA_W0_SS_NUM			GENMASK(26, 24)
#define RTW89_H2C_RA_W2_RAMASK_HI32		GENMASK(30, 0)
#define RTW89_H2C_RA_W3_FIX_GILTF_EN	BIT(11)
#define RTW89_H2C_RA_W3_FIX_GILTF		GENMASK(14, 12)

/* enum rtw89_ra_mode (core.h:4440-4447) */
#define RTW89_RA_MODE_CCK				BIT(0)
#define RTW89_RA_MODE_OFDM				BIT(1)
#define RTW89_RA_MODE_HT				BIT(2)
#define RTW89_RA_MODE_VHT				BIT(3)

/* RA masks (phy.h:31-38) and RA_FLOOR_* (phy.c:156-157) */
#define RA_MASK_CCK_RATES				0x000000000000000fULL
#define RA_MASK_OFDM_RATES				0x0000000000000ff0ULL
#define RA_MASK_SUBCCK_RATES			0x5ULL
#define RA_MASK_SUBOFDM_RATES			0x10ULL
#define RA_MASK_HT_1SS_RATES			0x00000000000ff000ULL
#define RA_MASK_HT_2SS_RATES			0x00000000ff000000ULL
#define RA_MASK_VHT_1SS_RATES			0x00000000003ff000ULL
#define RA_MASK_VHT_2SS_RATES			0x00000003ff000000ULL
#define RA_FLOOR_TABLE_SIZE				7
#define RA_FLOOR_UP_GAP					3

/* the security CAM key H2C (fw.h:496-543, 4671; cam.c:10) */
#define H2C_SEC_CAM_LEN					24
#define RTW89_SEC_CAM_LEN				20
#define RTW89_SEC_KEY_TYPE_CCMP128		6		/* core.h:321 */

/* rtw89_fw_h2c_set_edca() (fw.c:5273-5300, fw.h:546-573) */
#define H2C_EDCA_LEN					12
#define FW_EDCA_PARAM_TXOPLMT_MSK		GENMASK(26, 16)
#define FW_EDCA_PARAM_CWMAX_MSK			GENMASK(15, 12)
#define FW_EDCA_PARAM_CWMIN_MSK			GENMASK(11, 8)
#define FW_EDCA_PARAM_AIFS_MSK			GENMASK(7, 0)

/* enum rtw89_rate_section values (core.h:344-357) */
#define RTW89_HW_RATE_CCK1				0x0
#define RTW89_HW_RATE_OFDM6				0x4


//	#pragma mark - H2C helpers


static status_t
rtwx_vif_h2c_mac(struct rtwx_softc* sc, uint8_t class_, uint8_t function,
	bool recAck, bool doneAck, const void* payload, uint32_t length)
{
	return rtwx_fw_h2c_send(sc, H2C_CAT_MAC, class_, function, recAck,
		doneAck, payload, length);
}


/*!	One field of the CMAC table H2C: the value in dword \a word, and the
	field's mask bits set in the mask dword 8 further on, as every
	SET_CMC_TBL_*() of fw.h does.
*/
static void
rtwx_cmc_set(uint32_t* table, int word, uint32_t field, uint32_t value)
{
	uint32_t v = le32toh(table[word]);
	v = (v & ~field) | ((value << __builtin_ctz(field)) & field);
	table[word] = htole32(v);
	table[word + 8] = htole32(le32toh(table[word + 8]) | field);
}


/*!	SET_CTRL_INFO_MACID() and SET_CTRL_INFO_OPERATION() (fw.h:734-742). */
static void
rtwx_cmc_init(uint32_t* table, uint8_t macId)
{
	memset(table, 0, H2C_CMC_TBL_LEN);
	table[0] = htole32(FIELD_PREP(GENMASK(6, 0), macId) | BIT(7));
}


//	#pragma mark - MAC port (mac.c:4557-5016, 5104-5135)


/*!	rtw89_mac_port_cfg_func_sw() (mac.c:4557-4601) for a station on port
	0: with the port running, one beacon interval to finish, then the
	port function off and the TSF reset.
*/
static void
rtwx_port_cfg_func_sw(struct rtwx_softc* sc)
{
	if ((rtwx_read32(sc, R_AX_PORT_CFG_P0) & B_AX_PORT_FUNC_EN) == 0)
		return;

	rtwx_delay((sc->sc_vif.beacon_int + 1) * 1000);
	rtwx_write32_clr(sc, R_AX_PORT_CFG_P0, B_AX_PORT_FUNC_EN | B_AX_BRK_SETUP);
	rtwx_write32_set(sc, R_AX_PORT_CFG_P0, B_AX_TSFTR_RST);
	rtwx_write32(sc, R_AX_BCN_CNT_TMR_P0, 0);
}


static void
rtwx_port_cfg_bit(struct rtwx_softc* sc, uint32_t bits, bool enable)
{
	if (enable)
		rtwx_write32_set(sc, R_AX_PORT_CFG_P0, bits);
	else
		rtwx_write32_clr(sc, R_AX_PORT_CFG_P0, bits);
}


/*!	rtw89_mac_port_update() (mac.c:5104-5135) on port 0 of MAC 0, a
	station: no beacon TX, beacon RX reports off, the net type, beacon
	protection and BSSID match and TSF sync while linked, the beacon
	interval and timing defaults, the port on. The TSF resync of all ports
	only matters with an AP interface (mac.c:4983-5015).
*/
void
rtwx_port_update(struct rtwx_softc* sc)
{
	struct rtwx_vif* vif = &sc->sc_vif;
	bool linked = vif->net_type != RTW89_NET_TYPE_NO_LINK;
	bool infra = vif->net_type == RTW89_NET_TYPE_INFRA;

	rtwx_port_cfg_func_sw(sc);
	rtwx_port_cfg_bit(sc, B_AX_TXBCN_RPT_EN, false);
	rtwx_port_cfg_bit(sc, B_AX_RXBCN_RPT_EN, false);
	rtwx_write32_mask(sc, R_AX_PORT_CFG_P0, B_AX_NET_TYPE_MASK, vif->net_type);
	rtwx_port_cfg_bit(sc, B_AX_TBTT_PROHIB_EN | B_AX_BRK_SETUP, linked);
	rtwx_port_cfg_bit(sc, B_AX_RX_BSSID_FIT_EN, infra);
	rtwx_port_cfg_bit(sc, B_AX_TSF_UDT_EN, infra);
	rtwx_port_cfg_bit(sc, B_AX_BCNTX_EN, false);
	rtwx_write32_mask(sc, R_AX_BCN_SPACE_CFG_P0, B_AX_BCN_SPACE_MASK,
		vif->beacon_int != 0 ? vif->beacon_int : BCN_INTERVAL);
	rtwx_write8(sc, R_AX_P0MB_HGQ_WINDOW_CFG_0, 0);
	rtwx_write8_set(sc, R_AX_MD_TSFT_STMP_CTL, B_AX_UPD_HGQMD | B_AX_UPD_TIMIE);
	rtwx_write16_mask(sc, R_AX_DTIM_CTRL_P0, B_AX_DTIM_NUM_MASK, vif->dtim);
	uint32_t drop = rtwx_read32(sc, R_AX_MBSSID_DROP_0);
	drop &= ~FIELD_PREP(B_AX_PORT_DROP_4_0_MASK, BIT(0));
	rtwx_write32(sc, R_AX_MBSSID_DROP_0, drop & ~BIT(0));
	rtwx_write32_mask(sc, R_AX_TBTT_PROHIB_P0, B_AX_TBTT_SETUP_MASK,
		BCN_SETUP_DEF);
	rtwx_write32_mask(sc, R_AX_TBTT_PROHIB_P0, B_AX_TBTT_HOLD_MASK,
		BCN_HOLD_DEF);
	rtwx_write32_mask(sc, R_AX_BCN_AREA_P0, B_AX_BCN_MSK_AREA_MASK,
		BCN_MASK_DEF);
	rtwx_write16_mask(sc, R_AX_TBTTERLYINT_CFG_P0, B_AX_TBTTERLY_MASK,
		TBTT_ERLY_DEF);
	rtwx_write16_mask(sc, R_AX_TBTT_AGG_P0, B_AX_TBTT_AGG_NUM_MASK,
		TBTT_AGG_DEF);
	rtwx_write32_mask(sc, R_AX_PTCL_BSS_COLOR_0, B_AX_BSS_COLOB_AX_PORT_0_MASK,
		0);
	rtwx_write32_clr(sc, R_AX_MBSSID_CTRL, B_AX_P0MB_ALL_MASK);
	rtwx_port_cfg_bit(sc, B_AX_PORT_FUNC_EN, true);
	rtwx_delay(BCN_ERLY_SET_DLY);
	rtwx_write32_mask(sc, R_AX_BCNERLYINT_CFG_P0, B_AX_BCNERLY_MASK,
		BCN_ERLY_DEF);
	rtwx_write32_mask(sc, R_AX_BCN_PSR_RPT_P0, B_AX_BCAID_P0_MASK, 0);
}


//	#pragma mark - MAC ID tables (mac.c:4403-4457)


/*!	rtw89_mac_dmac_tbl_init() and rtw89_mac_cmac_tbl_init() (mac.c:
	4403-4435) for MAC ID \a macId, written through the indirect access
	window; skipped with secure boot, as rtw89 does.
*/
static void
rtwx_mac_tbl_init(struct rtwx_softc* sc, uint8_t macId)
{
	if (sc->sc_efuse.secure_boot)
		return;

	for (int i = 0; i < 4; i++) {
		rtwx_write32(sc, R_AX_FILTER_MODEL_ADDR,
			DMAC_TBL_BASE_ADDR + (macId << 4) + (i << 2));
		rtwx_write32(sc, R_AX_INDIR_ACCESS_ENTRY, 0);
	}

	static const uint32_t kCmacTable[8] = {
		0x4, 0x400A0004, 0, 0, 0, 0xE43000B, 0, 0xB8109
	};
	rtwx_write32(sc, R_AX_FILTER_MODEL_ADDR,
		CMAC_TBL_BASE_ADDR + macId * CCTL_INFO_SIZE);
	for (int i = 0; i < 8; i++)
		rtwx_write32(sc, R_AX_INDIR_ACCESS_ENTRY + i * 4, kCmacTable[i]);
}


/*!	rtw89_mac_set_macid_pause() with rtw89_fw_h2c_macid_pause() (mac.c:
	4437-4457, fw.c:5212-5270): struct rtw89_fw_macid_pause_grp, the old
	format (the firmware has no MACID_PAUSE_SLEEP feature).
*/
static status_t
rtwx_fw_h2c_macid_pause(struct rtwx_softc* sc, uint8_t macId, bool pause)
{
	uint32_t payload[8];
	uint8_t shift = macId & 0x1f;
	uint8_t group = macId >> 5;

	memset(payload, 0, sizeof(payload));
	payload[4 + group] = htole32(BIT(shift));
	if (pause)
		payload[group] = htole32(BIT(shift));
	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_FW_OFLD, H2C_FUNC_MAC_MACID_PAUSE,
		true, false, payload, sizeof(payload));
}


//	#pragma mark - role and join (fw.c:4981-5172)


/* rtw89_fw_h2c_role_maintain() (fw.c:4981-5029) for the station */
status_t
rtwx_fw_h2c_role_maintain(struct rtwx_softc* sc, uint8_t mode)
{
	const struct rtwx_vif* vif = &sc->sc_vif;
	uint32_t w0 = htole32(
		FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_MACID, vif->mac_id)
		| FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_SELF_ROLE, vif->self_role)
		| FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_UPD_MODE, mode)
		| FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_WIFI_ROLE, vif->wifi_role)
		| FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_BAND, 0)
		| FIELD_PREP(RTW89_H2C_ROLE_MAINTAIN_W0_PORT, vif->port));
	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_MEDIA_RPT,
		H2C_FUNC_MAC_FWROLE_MAINTAIN, false, true, &w0, sizeof(w0));
}


/*!	rtw89_fw_h2c_join_info() (fw.c:5077-5172), the AX format (one dword):
	\a disconnected is the "op" bit; no trigger frames without HE.
*/
status_t
rtwx_fw_h2c_join_info(struct rtwx_softc* sc, bool disconnected)
{
	const struct rtwx_vif* vif = &sc->sc_vif;
	uint32_t w0 = htole32(FIELD_PREP(RTW89_H2C_JOININFO_W0_MACID, vif->mac_id)
		| (disconnected ? RTW89_H2C_JOININFO_W0_OP : 0)
		| FIELD_PREP(RTW89_H2C_JOININFO_W0_WMM, 0)
		| FIELD_PREP(RTW89_H2C_JOININFO_W0_PORT_ID, vif->port)
		| FIELD_PREP(RTW89_H2C_JOININFO_W0_NET_TYPE, vif->net_type)
		| FIELD_PREP(RTW89_H2C_JOININFO_W0_WIFI_ROLE, vif->wifi_role)
		| FIELD_PREP(RTW89_H2C_JOININFO_W0_SELF_ROLE, vif->self_role));
	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_MEDIA_RPT, H2C_FUNC_MAC_JOININFO,
		false, true, &w0, sizeof(w0));
}


//	#pragma mark - address CAM (cam.c:646-928, fw.c:2322-2376)


static uint8_t
rtwx_cam_addr_hash(const uint8_t* address)
{
	uint8_t hash = 0;
	for (int i = 0; i < 6; i++)
		hash ^= address[i];
	return hash;
}


/*!	rtw89_fw_h2c_cam() (fw.c:2322-2376) for the interface's own entry, with
	rtw89_cam_fill_addr_cam_info() and rtw89_cam_fill_bssid_cam_info()
	(cam.c:763-928): address CAM 0 (our address as SMA, the BSSID as TMA,
	MAC ID 0, port 0, the AID once associated, the security CAM entries
	of the keys) and BSSID CAM 0. The AX format (v0) has no update mode
	field.
*/
status_t
rtwx_fw_h2c_cam(struct rtwx_softc* sc)
{
	const struct rtwx_vif* vif = &sc->sc_vif;
	const uint8_t* sma = sc->sc_ic.ic_myaddr;
	const uint8_t* tma = vif->bssid;
	uint32_t w[RTWX_ADDR_CAM_H2C_LEN / 4];

	memset(w, 0, sizeof(w));
	w[1] = htole32(FIELD_PREP(ADDR_CAM_W1_IDX, 0)
		| FIELD_PREP(ADDR_CAM_W1_OFFSET, 0)
		| FIELD_PREP(ADDR_CAM_W1_LEN, ADDR_CAM_ENT_SIZE));
	w[2] = htole32(ADDR_CAM_W2_VALID
		| FIELD_PREP(ADDR_CAM_W2_NET_TYPE, vif->net_type)
		| FIELD_PREP(ADDR_CAM_W2_MASK_SEL, RTW89_NO_MSK)
		| FIELD_PREP(ADDR_CAM_W2_SMA_HASH, rtwx_cam_addr_hash(sma))
		| FIELD_PREP(ADDR_CAM_W2_TMA_HASH, rtwx_cam_addr_hash(tma)));
	w[3] = htole32(FIELD_PREP(ADDR_CAM_W3_BSSID_CAM_IDX, 0));
	w[4] = htole32(sma[0] | sma[1] << 8 | sma[2] << 16
		| (uint32_t)sma[3] << 24);
	w[5] = htole32(sma[4] | sma[5] << 8 | tma[0] << 16
		| (uint32_t)tma[1] << 24);
	w[6] = htole32(tma[2] | tma[3] << 8 | tma[4] << 16
		| (uint32_t)tma[5] << 24);
	w[8] = htole32(FIELD_PREP(ADDR_CAM_W8_PORT_INT, vif->port)
		| FIELD_PREP(ADDR_CAM_W8_TSF_SYNC, vif->port)
		| FIELD_PREP(ADDR_CAM_W8_MACID, vif->mac_id));
	uint32_t keyIds = 0;
	for (int i = 0; i < 7; i++)
		keyIds |= (uint32_t)(vif->sec_ent_keyid[i] & 0x3) << (i * 2);
	w[9] = htole32((vif->net_type == RTW89_NET_TYPE_INFRA
			? FIELD_PREP(ADDR_CAM_W9_AID12, vif->aid & 0xfff) : 0)
		| FIELD_PREP(ADDR_CAM_W9_SEC_ENT_MODE, RTW89_ADDR_CAM_SEC_NORMAL)
		| keyIds << __builtin_ctz(ADDR_CAM_W9_SEC_ENT0_KEYID));
	w[10] = htole32(FIELD_PREP(ADDR_CAM_W10_SEC_ENT_VALID, vif->sec_ent_valid)
		| (uint32_t)vif->sec_ent[0] << 8 | (uint32_t)vif->sec_ent[1] << 16
		| (uint32_t)vif->sec_ent[2] << 24);
	w[11] = htole32(vif->sec_ent[3] | vif->sec_ent[4] << 8
		| vif->sec_ent[5] << 16 | (uint32_t)vif->sec_ent[6] << 24);
	w[12] = htole32(FIELD_PREP(ADDR_CAM_W12_BSSID_IDX, 0)
		| FIELD_PREP(ADDR_CAM_W12_BSSID_OFFSET, 0)
		| FIELD_PREP(ADDR_CAM_W12_BSSID_LEN, BSSID_CAM_ENT_SIZE));
	w[13] = htole32(ADDR_CAM_W13_BSSID_VALID
		| FIELD_PREP(ADDR_CAM_W13_BSSID_MASK, RTW89_BSSID_MATCH_ALL)
		| (uint32_t)vif->bssid[0] << 16 | (uint32_t)vif->bssid[1] << 24);
	w[14] = htole32(vif->bssid[2] | vif->bssid[3] << 8 | vif->bssid[4] << 16
		| (uint32_t)vif->bssid[5] << 24);

	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_ADDR_CAM_UPDATE,
		H2C_FUNC_MAC_ADDR_CAM_UPD, false, true, w, sizeof(w));
}


//	#pragma mark - CMAC table (fw.c:3621-3690)


/*!	rtw89_fw_h2c_default_cmac_tbl() (fw.c:3645-3689) for the 8852B
	(H2C_FUNC_MAC_CCTLINFO_UD): TX power mode 0, both TX paths (path B
	mapped to 1, __rtw89_fw_h2c_set_tx_path()), antenna select 0, no
	management queue reports (tx_rpt_enabled is set for USB only),
	Doppler and TX power tolerance 0.
*/
static status_t
rtwx_fw_h2c_default_cmac_tbl(struct rtwx_softc* sc)
{
	uint32_t t[H2C_CMC_TBL_LEN / 4];

	rtwx_cmc_init(t, sc->sc_vif.mac_id);
	rtwx_cmc_set(t, 5, GENMASK(11, 9), 0);		// TXPWR_MODE
	rtwx_cmc_set(t, 6, GENMASK(19, 16), RF_AB);	// NTX_PATH_EN
	rtwx_cmc_set(t, 6, GENMASK(21, 20), 0);		// PATH_MAP_A
	rtwx_cmc_set(t, 6, GENMASK(23, 22), 1);		// PATH_MAP_B
	rtwx_cmc_set(t, 6, GENMASK(25, 24), 0);		// PATH_MAP_C
	rtwx_cmc_set(t, 6, GENMASK(27, 26), 0);		// PATH_MAP_D
	rtwx_cmc_set(t, 6, BIT(28), 0);				// ANTSEL_A
	rtwx_cmc_set(t, 6, BIT(29), 0);				// ANTSEL_B
	rtwx_cmc_set(t, 6, BIT(30), 0);				// ANTSEL_C
	rtwx_cmc_set(t, 6, BIT(31), 0);				// ANTSEL_D
	rtwx_cmc_set(t, 1, BIT(21), 0);				// MGQ_RPT_EN
	rtwx_cmc_set(t, 7, GENMASK(19, 18), 0);		// DOPPLER_CTRL
	rtwx_cmc_set(t, 7, GENMASK(27, 24), 0);		// TXPWR_TOLERENCE

	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_FR_EXCHG, H2C_FUNC_MAC_CCTLINFO_UD,
		false, true, t, sizeof(t));
}


//	#pragma mark - interface


/*!	rtw89_vif_type_mapping() (core.c:5664-5721) for a station: the net
	type is INFRA once associated, NO_LINK otherwise.
*/
void
rtwx_vif_type_mapping(struct rtwx_softc* sc, bool associated)
{
	sc->sc_vif.wifi_role = RTW89_WIFI_ROLE_STATION;
	sc->sc_vif.net_type = associated
		? RTW89_NET_TYPE_INFRA : RTW89_NET_TYPE_NO_LINK;
	sc->sc_vif.self_role = RTW89_SELF_ROLE_CLIENT;
}


/*!	What mac80211's add_interface makes rtw89 do for a station
	(rtw89_ops_add_interface() and __rtw89_ops_add_iface_link(),
	mac80211.c:107-240, with rtw89_mac_vif_init(), mac.c:5045-5085): MAC
	ID 0 on port 0, the port, the MAC ID tables, the MAC ID unpaused, the
	role created, the join info "disconnected", the address and BSSID CAM
	(no BSSID yet) and the default CMAC table. Needed before any frame is
	sent.
*/
status_t
rtwx_vif_init(struct rtwx_softc* sc)
{
	struct rtwx_vif* vif = &sc->sc_vif;

	memset(vif, 0, sizeof(*vif));
	rtwx_vif_type_mapping(sc, false);

	rtwx_port_update(sc);
	rtwx_mac_tbl_init(sc, vif->mac_id);

	status_t status = rtwx_fw_h2c_macid_pause(sc, vif->mac_id, false);
	if (status == B_OK)
		status = rtwx_fw_h2c_role_maintain(sc, RTW89_ROLE_CREATE);
	if (status == B_OK)
		status = rtwx_fw_h2c_join_info(sc, true);
	if (status == B_OK)
		status = rtwx_fw_h2c_cam(sc);
	if (status == B_OK)
		status = rtwx_fw_h2c_default_cmac_tbl(sc);

	RTWX_LOG("vif: MAC ID %u port %u, PORT_CFG_P0 0x%08x, BCN_SPACE 0x%08x",
		vif->mac_id, vif->port, rtwx_read32(sc, R_AX_PORT_CFG_P0),
		rtwx_read32(sc, R_AX_BCN_SPACE_CFG_P0));
	return sc->sc_gone ? B_DEV_NOT_READY : status;
}


//	#pragma mark - association (fw.c:3921-3985, 5273-5300, 5592-5680)


/*!	rtw89_fw_h2c_assoc_cmac_tbl() (fw.c:3921-3985) for a station without
	HE: RTS and data rate fallback off, the RTS retry lowest rate (CCK 1M
	on 2 GHz, OFDM 6M on 5 GHz), retry limits from the defaults, uplink
	(ULDL 1), port 0, no packet padding.
*/
static status_t
rtwx_fw_h2c_assoc_cmac_tbl(struct rtwx_softc* sc)
{
	uint32_t t[H2C_CMC_TBL_LEN / 4];
	uint16_t lowest = sc->sc_chan.band_type == RTW89_BAND_2G
		? RTW89_HW_RATE_CCK1 : RTW89_HW_RATE_OFDM6;

	rtwx_cmc_init(t, sc->sc_vif.mac_id);
	rtwx_cmc_set(t, 1, BIT(25), 1);				// DISRTSFB
	rtwx_cmc_set(t, 1, BIT(26), 1);				// DISDATAFB
	rtwx_cmc_set(t, 2, GENMASK(31, 28), lowest);	// RTS_RTY_LOWEST_RATE
	rtwx_cmc_set(t, 2, BIT(11), 0);				// RTS_TXCNT_LMT_SEL
	rtwx_cmc_set(t, 3, BIT(6), 0);				// DATA_TXCNT_LMT_SEL
	rtwx_cmc_set(t, 7, BIT(17), 1);				// ULDL
	rtwx_cmc_set(t, 5, GENMASK(2, 0), sc->sc_vif.port);	// MULTI_PORT_ID
	rtwx_cmc_set(t, 7, GENMASK(21, 20), 0);		// NOMINAL_PKT_PADDING
	rtwx_cmc_set(t, 7, GENMASK(23, 22), 0);		// NOMINAL_PKT_PADDING40
	rtwx_cmc_set(t, 7, GENMASK(31, 30), 0);		// NOMINAL_PKT_PADDING80
	rtwx_cmc_set(t, 8, GENMASK(29, 28), 0);		// NOMINAL_PKT_PADDING160
	rtwx_cmc_set(t, 6, BIT(13), 0);				// BSR_QUEUE_SIZE_FORMAT

	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_FR_EXCHG, H2C_FUNC_MAC_CCTLINFO_UD,
		false, true, t, sizeof(t));
}


/*!	rtw89_phy_ra_mask_rssi() (phy.c:158-188): the low rates a strong signal
	does not need; \a rssi in rtw89's raw units (2 per dB, +110 dBm).
*/
static uint64_t
rtwx_ra_mask_rssi(uint8_t rssi)
{
	uint8_t levels[RA_FLOOR_TABLE_SIZE] = { 30, 44, 48, 52, 56, 60, 100 };
	uint8_t level = 0;

	rssi >>= 1;
	for (int i = 0; i < RA_FLOOR_TABLE_SIZE; i++) {
		levels[i] += RA_FLOOR_UP_GAP;	// i >= ratr_state 0
		if (rssi < levels[i]) {
			level = i;
			break;
		}
	}
	switch (level) {
		case 0:
			return 0xffffffffffffffffULL;
		case 1:
			return 0xfffffffffffffff0ULL;
		case 2:
			return 0xffffffffffffefe0ULL;
		case 3:
			return 0xffffffffffffcfc0ULL;
		case 4:
			return 0xffffffffffff8f80ULL;
		default:
			return 0xffffffffffff0f00ULL;
	}
}


/* get_mcs_ra_mask() (phy.c:53-77): VHT MCS per stream from the MCS map */
static uint64_t
rtwx_vht_ra_mask(uint16_t map, uint8_t highest, uint8_t gap)
{
	uint64_t mask = 0;
	for (int i = 0, shift = 12; i < 4; i++, map >>= 2, shift += 12) {
		switch (map & 0x3) {
			case 2:
				mask |= ((2ULL << highest) - 1) << shift;
				break;
			case 1:
				mask |= ((2ULL << (highest - gap)) - 1) << shift;
				break;
			case 0:
				mask |= ((2ULL << (highest - gap * 2)) - 1) << shift;
				break;
		}
	}
	return mask;
}


/*!	rtw89_phy_ra_sta_update() and rtw89_phy_ra_assoc() (phy.c:322-470,
	731-770) for an AP that is legacy, HT or VHT, at 20, 40 or 80 MHz (no
	HE in OpenBSD's net80211, no configured rate mask), and rtw89_fw_h2c_ra()
	(fw.c:5592-5680) without CSI (the peer has no VHT or HE beamformer
	capability rtw89 would look for). Returns the H2C status; \a _mask
	gets the rate mask sent.
*/
status_t
rtwx_ra_assoc(struct rtwx_softc* sc, const struct rtwx_ra_input* in,
	uint64_t* _mask)
{
	uint64_t mask = 0;
	uint64_t high = RA_MASK_HT_1SS_RATES | RA_MASK_HT_2SS_RATES;
	uint8_t mode = 0;

	if (in->vht) {
		// MCS 9 except on 20 MHz, MCS 8 and MCS 7
		mode |= RTW89_RA_MODE_VHT;
		mask |= rtwx_vht_ra_mask(in->vht_rx_mcs_map,
			in->bw == RTW89_CHANNEL_WIDTH_20 ? 8 : 9, 1);
		high = RA_MASK_VHT_1SS_RATES | RA_MASK_VHT_2SS_RATES;
	} else if (in->ht) {
		mode |= RTW89_RA_MODE_HT;
		mask |= ((uint64_t)in->ht_rx_mask[3] << 48)
			| ((uint64_t)in->ht_rx_mask[2] << 36)
			| ((uint64_t)in->ht_rx_mask[1] << 24)
			| ((uint64_t)in->ht_rx_mask[0] << 12);
	}
	if (sc->sc_chan.band_type == RTW89_BAND_2G) {
		mask |= in->supp_rates;
		if ((in->supp_rates & 0xf) != 0)
			mode |= RTW89_RA_MODE_CCK;
		if ((in->supp_rates & 0xff0) != 0)
			mode |= RTW89_RA_MODE_OFDM;
	} else {
		mask |= (uint64_t)in->supp_rates << 4;
		mode |= RTW89_RA_MODE_OFDM;
	}

	uint64_t backup = mask;
	if (mode >= RTW89_RA_MODE_HT) {
		// hal.tx_nss is 2 on this 2T2R card
		if ((mode & RTW89_RA_MODE_OFDM) != 0)
			high |= RA_MASK_SUBOFDM_RATES;
		if ((mode & RTW89_RA_MODE_CCK) != 0)
			high |= RA_MASK_SUBCCK_RATES;
		mask &= high;
	} else if ((mode & RTW89_RA_MODE_OFDM) != 0)
		mask &= RA_MASK_OFDM_RATES | RA_MASK_SUBCCK_RATES;

	if (mode != RTW89_RA_MODE_CCK)
		mask &= rtwx_ra_mask_rssi(in->rssi);

	// rtw89_phy_ra_mask_recover() (phy.c:190-199)
	const uint64_t legacy = RA_MASK_CCK_RATES | RA_MASK_OFDM_RATES;
	if ((mask & ~legacy) == 0)
		mask |= backup & ~legacy;
	if (mask == 0)
		mask |= backup & legacy;

	uint8_t rssi = in->rssi >> 1;
	uint8_t level = rssi > 40 ? 1 : rssi > 20 ? 2 : rssi > 1 ? 3 : 0;
	uint8_t nss = in->rx_nss < 2 ? in->rx_nss : 2;

	sc->sc_ra_stbc = in->stbc;
	sc->sc_ra_ldpc = in->ldpc;

	uint32_t w[RTWX_RA_H2C_LEN / 4];
	w[0] = htole32(FIELD_PREP(RTW89_H2C_RA_W0_MODE, mode)
		| FIELD_PREP(RTW89_H2C_RA_W0_BW_CAP, in->bw)
		| FIELD_PREP(RTW89_H2C_RA_W0_MACID, sc->sc_vif.mac_id)
		| FIELD_PREP(RTW89_H2C_RA_W0_INIT_RATE_LV, level)
		| RTW89_H2C_RA_W0_UPD_ALL
		| (in->sgi ? RTW89_H2C_RA_W0_SGI : 0)
		| (in->ldpc ? RTW89_H2C_RA_W0_LDPC : 0)
		| (in->stbc ? RTW89_H2C_RA_W0_STBC : 0)
		| FIELD_PREP(RTW89_H2C_RA_W0_SS_NUM, nss > 0 ? nss - 1 : 0));
	w[1] = htole32((uint32_t)mask);
	w[2] = htole32(FIELD_PREP(RTW89_H2C_RA_W2_RAMASK_HI32,
		(uint32_t)(mask >> 32)));
	// rtw89_phy_ra_gi_ltf() only applies to HE and EHT stations
	w[3] = 0;

	*_mask = mask;
	return rtwx_fw_h2c_send(sc, H2C_CAT_OUTSRC, H2C_CL_OUTSRC_RA,
		H2C_FUNC_OUTSRC_RA_MACIDCFG, false, false, w, sizeof(w));
}


/*!	____rtw89_conf_tx_edca() (mac80211.c:394-432) with
	rtw89_fw_h2c_set_edca() (fw.c:5273-5300): one AC; \a ac is net80211's
	EDCA index, which is the firmware's (BE 0, BK 1, VI 2, VO 3,
	ac_to_fw_idx, mac80211.c:386-391). AIFS in us is AIFSN slots plus SIFS.
*/
status_t
rtwx_fw_h2c_set_edca(struct rtwx_softc* sc, uint8_t ac, uint8_t aifsn,
	uint8_t ecwMin, uint8_t ecwMax, uint16_t txop, bool shortSlot)
{
	uint8_t slot = shortSlot ? 9 : 20;
	uint8_t sifs = sc->sc_chan.band_type == RTW89_BAND_2G ? 10 : 16;
	uint32_t w[H2C_EDCA_LEN / 4];

	memset(w, 0, sizeof(w));
	w[0] = htole32(FIELD_PREP(GENMASK(1, 0), 0)		// SEL
		| FIELD_PREP(BIT(3), 0)						// BAND
		| FIELD_PREP(BIT(4), 0)						// WMM
		| FIELD_PREP(GENMASK(6, 5), ac));			// AC
	w[1] = htole32(FIELD_PREP(FW_EDCA_PARAM_TXOPLMT_MSK, txop)
		| FIELD_PREP(FW_EDCA_PARAM_CWMAX_MSK, ecwMax)
		| FIELD_PREP(FW_EDCA_PARAM_CWMIN_MSK, ecwMin)
		| FIELD_PREP(FW_EDCA_PARAM_AIFS_MSK, aifsn * slot + sifs));
	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_FW_OFLD, H2C_FUNC_USR_EDCA, false,
		true, w, sizeof(w));
}


/*!	A BSS is joined (mac80211 sets the BSSID before authentication): the
	BSSID into the BSSID CAM and the address CAM's TMA (rtw89_ops_
	link_info_changed() with BSS_CHANGED_BSSID, mac80211.c:768-773). The
	AX address CAM H2C has no update mode.
*/
status_t
rtwx_vif_set_bssid(struct rtwx_softc* sc, const uint8_t* bssid)
{
	memcpy(sc->sc_vif.bssid, bssid, sizeof(sc->sc_vif.bssid));
	return rtwx_fw_h2c_cam(sc);
}


/*!	The station associated: rtw89_core_sta_link_assoc() (core.c:5866-5967)
	for the AP, without beamforming, UL OFDMA, beacon tracking, the
	general packets (for power save) and the beacon filter, then
	__rtw89_ops_bss_link_assoc()'s port update with the BSS's beacon
	interval and DTIM period (mac80211.c:675-686).
*/
status_t
rtwx_vif_assoc(struct rtwx_softc* sc, uint16_t aid, uint16_t beaconInterval,
	uint8_t dtim)
{
	struct rtwx_vif* vif = &sc->sc_vif;

	rtwx_vif_type_mapping(sc, true);
	vif->aid = aid;
	vif->beacon_int = beaconInterval;
	vif->dtim = dtim;

	status_t status = rtwx_fw_h2c_assoc_cmac_tbl(sc);
	if (status == B_OK)
		status = rtwx_fw_h2c_join_info(sc, false);
	if (status == B_OK)
		status = rtwx_fw_h2c_cam(sc);
	if (status == B_OK)
		rtwx_port_update(sc);
	return sc->sc_gone ? B_DEV_NOT_READY : status;
}


/*!	The station left the BSS: rtw89_core_sta_link_disassoc() and
	rtw89_core_sta_link_disconnect() (core.c:5787-5840): net type back to
	NO_LINK, the CMAC table, the join info "disconnected" and the address
	CAM without AID. The port keeps its settings until the next
	association, as in rtw89.
*/
status_t
rtwx_vif_disconnect(struct rtwx_softc* sc)
{
	rtwx_vif_type_mapping(sc, false);
	sc->sc_vif.aid = 0;

	status_t status = rtwx_fw_h2c_assoc_cmac_tbl(sc);
	if (status == B_OK)
		status = rtwx_fw_h2c_join_info(sc, true);
	if (status == B_OK)
		status = rtwx_fw_h2c_cam(sc);
	return sc->sc_gone ? B_DEV_NOT_READY : status;
}


//	#pragma mark - block ack (fw.c:2606-2684, core.c:5588-5657)


/*!	rtw89_core_acquire_sta_ba_entry() (core.c:5588-5632): a free static BA
	CAM entry for \a tid, or, with both taken, the entry of a TID other
	than 0 and 5 for TID 0 or 5. Returns the entry, or -1: the hardware
	then keeps the agreement in a dynamic entry of its own.
*/
static int
rtwx_ba_acquire(struct rtwx_softc* sc, uint8_t tid)
{
	for (int i = 0; i < RTWX_BA_CAM_NUM; i++) {
		if (!sc->sc_ba_cam[i].valid) {
			sc->sc_ba_cam[i].valid = true;
			sc->sc_ba_cam[i].tid = tid;
			return i;
		}
	}
	if (tid != 0 && tid != 5)
		return -1;
	for (int i = 0; i < RTWX_BA_CAM_NUM; i++) {
		if (sc->sc_ba_cam[i].tid != 0 && sc->sc_ba_cam[i].tid != 5) {
			sc->sc_ba_cam[i].tid = tid;
			return i;
		}
	}
	return -1;
}


/* rtw89_core_release_sta_ba_entry() (core.c:5634-5657) */
static int
rtwx_ba_release(struct rtwx_softc* sc, uint8_t tid)
{
	for (int i = 0; i < RTWX_BA_CAM_NUM; i++) {
		if (sc->sc_ba_cam[i].valid && sc->sc_ba_cam[i].tid == tid) {
			sc->sc_ba_cam[i].valid = false;
			return i;
		}
	}
	return -1;
}


/*!	rtw89_fw_h2c_ba_cam() (fw.c:2606-2684), BA CAM v0, for the AP's RX
	Block Ack agreement on \a tid starting at \a ssn with a window of
	\a bufferSize: a static entry if one is free (else the hardware uses
	a dynamic one, "it still works", and nothing is sent). With \a valid
	false, the entry of \a tid is freed. Returns the entry, or -1 if no
	static entry is involved; a failed H2C is logged.
*/
int
rtwx_ba_cam(struct rtwx_softc* sc, bool valid, uint8_t tid, uint16_t ssn,
	uint16_t bufferSize)
{
	int entry = valid ? rtwx_ba_acquire(sc, tid) : rtwx_ba_release(sc, tid);
	if (entry < 0)
		return -1;

	uint32_t w[RTWX_BA_CAM_H2C_LEN / 4];
	w[0] = FIELD_PREP(RTW89_H2C_BA_CAM_W0_MACID, sc->sc_vif.mac_id)
		| FIELD_PREP(RTW89_H2C_BA_CAM_W0_ENTRY_IDX, entry);
	if (valid) {
		w[0] |= RTW89_H2C_BA_CAM_W0_VALID
			| FIELD_PREP(RTW89_H2C_BA_CAM_W0_TID, tid)
			| FIELD_PREP(RTW89_H2C_BA_CAM_W0_BMAP_SIZE, bufferSize > 64 ? 4 : 0)
			| RTW89_H2C_BA_CAM_W0_INIT_REQ
			| FIELD_PREP(RTW89_H2C_BA_CAM_W0_SSN, ssn);
	}
	w[0] = htole32(w[0]);
	w[1] = 0;

	status_t status = rtwx_vif_h2c_mac(sc, H2C_CL_BA_CAM, H2C_FUNC_MAC_BA_CAM,
		false, true, w, sizeof(w));
	if (status != B_OK)
		RTWX_NOTE("ba: BA CAM H2C for TID %u: %s", tid, strerror(status));
	return entry;
}


/*!	Forgets the static BA CAM entries; the firmware and hardware forget
	theirs when the chip is powered off or the station leaves.
*/
void
rtwx_ba_reset(struct rtwx_softc* sc)
{
	memset(sc->sc_ba_cam, 0, sizeof(sc->sc_ba_cam));
}


//	#pragma mark - security CAM (cam.c:12-130, 140-300, 399-570)


/*!	rtw89_cam_get_sec_key_cmd() and rtw89_cam_send_sec_key_cmd() (cam.c:
	12-100) for a 128-bit CCMP key in security CAM entry \a index.
*/
static status_t
rtwx_fw_h2c_sec_key(struct rtwx_softc* sc, uint8_t index, const uint8_t* key)
{
	uint32_t w[H2C_SEC_CAM_LEN / 4];

	memset(w, 0, sizeof(w));
	w[0] = htole32(FIELD_PREP(GENMASK(7, 0), index)
		| FIELD_PREP(GENMASK(15, 8), 0)						// offset
		| FIELD_PREP(GENMASK(23, 16), RTW89_SEC_CAM_LEN));
	w[1] = htole32(FIELD_PREP(GENMASK(3, 0), RTW89_SEC_KEY_TYPE_CCMP128));
	for (int i = 0; i < 4; i++)
		w[2 + i] = htole32(le32dec(key + i * 4));
	return rtwx_vif_h2c_mac(sc, H2C_CL_MAC_SEC_CAM, H2C_FUNC_MAC_SEC_UPD,
		true, false, w, sizeof(w));
}


/*!	rtw89_cam_sec_key_install() with rtw89_cam_get_avail_sec_cam(),
	rtw89_cam_get_addr_cam_key_idx() and __rtw89_cam_attach_sec_cam()
	(cam.c:102-290, 399-463) for a CCMP key of the station: a free
	security CAM entry gets the key, a free slot of the address CAM (0-1
	for a pairwise, 2-4 for a group key, RTW89_ADDR_CAM_SEC_NORMAL) points
	at it with its key ID, and the address CAM goes to the firmware.
	Returns the security CAM entry, or -1.
*/
int
rtwx_sec_key_install(struct rtwx_softc* sc, const uint8_t* key,
	uint8_t keyId, bool pairwise)
{
	struct rtwx_vif* vif = &sc->sc_vif;
	int index = -1;
	for (int i = 0; i < RTWX_SEC_CAM_NUM; i++) {
		if ((sc->sc_sec_cam_map & (1u << i)) == 0) {
			index = i;
			break;
		}
	}
	int slot = -1;
	for (int i = pairwise ? 0 : 2; i <= (pairwise ? 1 : 4); i++) {
		if ((vif->sec_ent_valid & (1u << i)) == 0) {
			slot = i;
			break;
		}
	}
	if (index < 0 || slot < 0)
		return -1;

	if (rtwx_fw_h2c_sec_key(sc, index, key) != B_OK)
		return -1;
	sc->sc_sec_cam_map |= 1u << index;

	vif->sec_ent_keyid[slot] = keyId;
	vif->sec_ent[slot] = index;
	vif->sec_ent_valid |= 1u << slot;
	if (rtwx_fw_h2c_cam(sc) != B_OK) {
		vif->sec_ent_valid &= ~(1u << slot);
		sc->sc_sec_cam_map &= ~(1u << index);
		return -1;
	}
	return index;
}


/*!	rtw89_cam_sec_key_del() with __rtw89_cam_detach_sec_cam() (cam.c:
	215-246, 537-566): the address CAM slots pointing at security CAM
	entry \a index are cleared, the address CAM goes to the firmware, and
	the entry is free again (rtw89 does not clear the key itself).
*/
void
rtwx_sec_key_remove(struct rtwx_softc* sc, int index)
{
	struct rtwx_vif* vif = &sc->sc_vif;

	if (index < 0 || index >= RTWX_SEC_CAM_NUM)
		return;
	for (int i = 0; i < 7; i++) {
		if ((vif->sec_ent_valid & (1u << i)) != 0 && vif->sec_ent[i] == index)
			vif->sec_ent_valid &= ~(1u << i);
	}
	rtwx_fw_h2c_cam(sc);
	sc->sc_sec_cam_map &= ~(1u << index);
}


/*!	Forgets every key on the chip side, for a station that left (the
	address CAM is written by the disconnect) or a chip that stopped.
*/
void
rtwx_sec_reset(struct rtwx_softc* sc)
{
	sc->sc_vif.sec_ent_valid = 0;
	sc->sc_sec_cam_map = 0;
}
