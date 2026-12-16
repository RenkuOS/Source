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

/* H2C categories, classes and functions (fw.h:4691-4770) */
#define H2C_CAT_MAC						0x1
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
	MAC ID 0, port 0, the AID once associated) and BSSID CAM 0. The AX
	format (v0) has no update mode field.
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
	w[9] = htole32((vif->net_type == RTW89_NET_TYPE_INFRA
			? FIELD_PREP(ADDR_CAM_W9_AID12, vif->aid & 0xfff) : 0)
		| FIELD_PREP(ADDR_CAM_W9_SEC_ENT_MODE, RTW89_ADDR_CAM_SEC_NORMAL));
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
