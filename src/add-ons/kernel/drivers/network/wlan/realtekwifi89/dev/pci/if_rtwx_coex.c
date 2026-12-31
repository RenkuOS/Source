/*
 * Copyright(c) 2019-2020  Realtek Corporation
 * Copyright(c) 2024  Realtek Corporation
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The Wi-Fi only coexistence set up of the RTL8852B: the PTA init and the
 * TRX masks of __rtw8852bx_btc_init_cfg(), then the RF control path and
 * the grants given to Wi-Fi as rtw89's coexistence does for
 * BTC_ANT_WONLY, without the coexistence state machine and without
 * coexistence H2Cs. Ported from Linux v7.3.9 (commit d88db0afbbce)
 * drivers/net/wireless/realtek/rtw89: mac.c, coex.c, rtw8852b.c and
 * rtw8852b_common.c. Those files are licensed GPL-2.0 OR BSD-3-Clause;
 * they are used here under BSD-3-Clause. The comments give the file and
 * line each function comes from.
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


/*!	rtw89_mac_write_lte() and rtw89_mac_read_lte() (mac.c): the LTE
	coexistence registers, behind an indirect access; rtw89 logs a busy
	interface and goes on, so do these.
*/
static status_t
rtwx_lte_wait(struct rtwx_softc* sc)
{
	for (bigtime_t waited = 0;; waited += 50) {
		if ((rtwx_read8(sc, R_AX_LTE_CTRL + 3) & BIT(5)) != 0)
			return B_OK;
		if (waited >= 50000 || sc->sc_gone) {
			RTWX_LOG("coex: lte not ready");
			return B_TIMED_OUT;
		}
		rtwx_delay(50);
	}
}


static status_t
rtwx_write_lte(struct rtwx_softc* sc, uint32_t offset, uint32_t value)
{
	status_t status = rtwx_lte_wait(sc);
	rtwx_write32(sc, R_AX_LTE_WDATA, value);
	rtwx_write32(sc, R_AX_LTE_CTRL, 0xC00F0000 | offset);
	return status;
}


static status_t
rtwx_read_lte(struct rtwx_softc* sc, uint32_t offset, uint32_t* _value)
{
	status_t status = rtwx_lte_wait(sc);
	rtwx_write32(sc, R_AX_LTE_CTRL, 0x800F0000 | offset);
	*_value = rtwx_read32_data(sc, R_AX_LTE_RDATA);
	return status;
}


/*!	rtw89_mac_coex_init() (mac.c) for the 8852B with the Realtek PTA mode
	and the inner direction (__rtw8852bx_btc_init_cfg()).
*/
static status_t
rtwx_mac_coex_init(struct rtwx_softc* sc)
{
	rtwx_write8_set(sc, R_AX_GPIO_MUXCFG, B_AX_ENBT);
	rtwx_write8_set(sc, R_AX_BTC_FUNC_EN, B_AX_PTA_WL_TX_EN);
	rtwx_write8_set(sc, R_AX_BT_COEX_CFG_2 + 1, B_AX_GNT_BT_POLARITY >> 8);
	rtwx_write8_set(sc, R_AX_CSR_MODE, B_AX_STATIS_BT_EN | B_AX_WL_ACT_MSK);
	rtwx_write8_set(sc, R_AX_CSR_MODE + 2, B_AX_BT_CNT_RST >> 16);
	rtwx_write8_clr(sc, R_AX_TRXPTCL_RESP_0 + 3, B_AX_RSP_CHK_BTCCA >> 24);

	uint16_t value16 = rtwx_read16(sc, R_AX_CCA_CFG_0);
	value16 = (value16 | B_AX_BTCCA_EN) & ~B_AX_BTCCA_BRK_TXOP_EN;
	rtwx_write16(sc, R_AX_CCA_CFG_0, value16);

	uint32_t value;
	status_t status = rtwx_read_lte(sc, R_AX_LTE_SW_CFG_2, &value);
	if (status != B_OK) {
		RTWX_LOG("coex: read R_AX_LTE_SW_CFG_2 fail");
		return status;
	}
	status = rtwx_write_lte(sc, R_AX_LTE_SW_CFG_2, value & B_AX_WL_RX_CTRL);
	if (status != B_OK) {
		RTWX_LOG("coex: write R_AX_LTE_SW_CFG_2 fail");
		return status;
	}

	// RTW89_MAC_AX_COEX_RTK_MODE
	uint8_t value8 = rtwx_read8(sc, R_AX_GPIO_MUXCFG);
	value8 = (value8 & ~B_AX_BTMODE_MASK)
		| FIELD_PREP(B_AX_BTMODE_MASK, MAC_AX_BT_MODE_0_3);
	rtwx_write8(sc, R_AX_GPIO_MUXCFG, value8);
	rtwx_write8(sc, R_AX_TDMA_MODE,
		rtwx_read8(sc, R_AX_TDMA_MODE) | B_AX_RTK_BT_ENABLE);
	value8 = rtwx_read8(sc, R_AX_BT_COEX_CFG_5);
	value8 = (value8 & ~B_AX_BT_RPT_SAMPLE_RATE_MASK)
		| FIELD_PREP(B_AX_BT_RPT_SAMPLE_RATE_MASK, MAC_AX_RTK_RATE);
	rtwx_write8(sc, R_AX_BT_COEX_CFG_5, value8);

	// RTW89_MAC_AX_COEX_INNER
	value8 = rtwx_read8(sc, R_AX_GPIO_MUXCFG + 1);
	value8 = (value8 & ~BIT(2)) | BIT(1);
	rtwx_write8(sc, R_AX_GPIO_MUXCFG + 1, value8);
	return sc->sc_gone ? B_DEV_NOT_READY : B_OK;
}


/* rtw8852bx_set_trx_mask() (rtw8852b_common.c:1787-1793) */
static void
rtwx_set_trx_mask(struct rtwx_softc* sc, uint8_t path, uint8_t group,
	uint32_t value)
{
	rtwx_rf_write(sc, path, RR_LUTWE, RFREG_MASK, 0x20000);
	rtwx_rf_write(sc, path, RR_LUTWA, RFREG_MASK, group);
	rtwx_rf_write(sc, path, RR_LUTWD0, RFREG_MASK, value);
	rtwx_rf_write(sc, path, RR_LUTWE, RFREG_MASK, 0x0);
}


/*!	The coexistence set up of the 8852B, Wi-Fi only (the default) or, with
	the bt_coex setting, with BT given airtime (rtwx_coex_init_bt()).
	The Wi-Fi only coexistence:
	 - __rtw8852bx_btc_init_cfg() (rtw8852b_common.c:1795-1840): PTA init,
	   Wi-Fi TX responses and beacons at high priority
	   (__rtw8852bx_btc_set_wl_pri()), the RF grant debug off, the TRX masks
	   of a shared antenna (RFE type 1: two antennas, rtw8852b_btc_set_rfe(),
	   rtw8852b.c), the PTA break table and the BT counters;
	 - rtw89_mac_cfg_ctrl_path(rtwdev, true) (mac.c:6637-6645): Wi-Fi owns
	   the RF control path;
	 - rtw89_mac_cfg_gnt() (mac.c:6490-6527) with the grants coex.c's
	   _set_gnt() sets for BTC_ANT_WONLY (coex.c:5658-5662): Wi-Fi granted,
	   BT not, both by software, on both bands. The WL_ACT setting of that
	   case is for the BT side and is not done.
	No scoreboard and no coexistence H2C: there is no BT driver.
*/
static status_t rtwx_coex_init_bt(struct rtwx_softc* sc, bool shared);


status_t
rtwx_coex_init(struct rtwx_softc* sc)
{
	status_t status = rtwx_mac_coex_init(sc);
	if (status != B_OK)
		return status;

	rtwx_write32_set(sc, R_BTC_BT_COEX_MSK_TABLE, B_BTC_PRI_MASK_TX_RESP_V1);
	rtwx_write32_set(sc, R_AX_WL_PRI_MSK, B_AX_PTA_WL_PRI_MASK_BCNQ);

	rtwx_rf_write(sc, RF_PATH_A, RR_WLSEL, RFREG_MASK, 0x0);
	rtwx_rf_write(sc, RF_PATH_B, RR_WLSEL, RFREG_MASK, 0x0);

	bool shared = sc->sc_efuse.rfe_type == 0 || sc->sc_efuse.rfe_type % 2 != 0;
	if (shared) {
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_SS_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_SS_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_TX_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_TX_GROUP, 0x55f);
	} else {
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_SS_GROUP, 0x5df);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_SS_GROUP, 0x5df);
		rtwx_set_trx_mask(sc, RF_PATH_A, BTC_BT_TX_GROUP, 0x5ff);
		rtwx_set_trx_mask(sc, RF_PATH_B, BTC_BT_TX_GROUP, 0x5ff);
	}

	rtwx_write32(sc, R_BTC_BREAK_TABLE, BTC_BREAK_PARAM);
	rtwx_write32_set(sc, R_AX_CSR_MODE, B_AX_BT_CNT_RST | B_AX_STATIS_BT_EN);

	// rtw89_mac_cfg_ctrl_path(rtwdev, true)
	rtwx_write8(sc, R_AX_SYS_SDIO_CTRL + 3,
		rtwx_read8(sc, R_AX_SYS_SDIO_CTRL + 3) | BIT(2));

	if (rtwx_settings.bt_coex)
		return rtwx_coex_init_bt(sc, shared);

	// rtw89_mac_cfg_gnt(): GNT_WL software high, GNT_BT software low
	uint32_t gnt = B_AX_GNT_BT_RFC_S0_SW_CTRL | B_AX_GNT_BT_BB_S0_SW_CTRL
		| B_AX_GNT_WL_RFC_S0_SW_VAL | B_AX_GNT_WL_BB_S0_SW_VAL
		| B_AX_GNT_WL_RFC_S0_SW_CTRL | B_AX_GNT_WL_BB_S0_SW_CTRL
		| B_AX_GNT_BT_RFC_S1_SW_CTRL | B_AX_GNT_BT_BB_S1_SW_CTRL
		| B_AX_GNT_WL_RFC_S1_SW_VAL | B_AX_GNT_WL_BB_S1_SW_VAL
		| B_AX_GNT_WL_RFC_S1_SW_CTRL | B_AX_GNT_WL_BB_S1_SW_CTRL;
	status = rtwx_write_lte(sc, R_AX_LTE_SW_CFG_1, gnt);

	uint32_t readback = 0;
	rtwx_read_lte(sc, R_AX_LTE_SW_CFG_1, &readback);
	RTWX_LOG("coex: Wi-Fi only, %s antenna; GPIO_MUXCFG 0x%08x, ctrl path "
		"%s, LTE_SW_CFG_1 0x%08x (wrote 0x%08x)",
		shared ? "shared" : "dedicated", rtwx_read32(sc, R_AX_GPIO_MUXCFG),
		(rtwx_read8(sc, R_AX_SYS_SDIO_CTRL + 3) & BIT(2)) != 0 ? "WL" : "BT",
		readback, gnt);
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	return status;
}


//	#pragma mark - BT coexistence (coex.c, fw.c)


/* the H2C classes and functions of the coexistence (fw.h:2340-2391) */
#define H2C_CAT_OUTSRC				0x2
#define BTFC_SET					0x10
#define SET_SLOT_TABLE				0x1
#define SET_CX_POLICY				0x3
#define SET_DRV_INFO				0x5
#define CXDRVINFO_INIT				0
#define CXDRVINFO_CTRL				6

/* coex.c:32-50, 413-417, 462, 495-496, 805-822; core.h:3030-3048, 3089 */
#define CXTDMA_FIX					0x1
#define CXPOLICY_TDMA				0x0
#define CXPOLICY_SLOT				0x1
#define BTF_SET_SLOT_TABLE_VER		1
#define CXST_W1						0x2
#define CXST_B1						0x5
#define CXST_MAX					0x12
#define SLOT_MIX					0x0
#define SLOT_ISO					0x1
#define BTC_WSCB_ACTIVE				BIT(0)
#define BTC_WSCB_ON					BIT(1)
#define BTC_WSCB_TDMA				BIT(9)
#define BTC_WSCB_BTLOG				BIT(14)

/* the format versions of firmware 0.29.29 (rtw89_btc_ver_defs, coex.c:
   289-295): fcxtdma 3, fcxslots 1, fcxinit 0, fcxctrl 1 */
#define RTWX_FCXTDMA				3
#define RTWX_FCXSLOTS				1


/* s_def[] (coex.c:81-100): duration (ms), coex table, slot type */
static const struct {
	uint16_t	dur;
	uint32_t	cxtbl;
	uint16_t	type;
} kSlotDefaults[CXST_MAX] = {
	{ 100, 0x55555555, SLOT_MIX },	// OFF
	{ 5,   0xea5a5a5a, SLOT_ISO },	// B2W
	{ 70,  0xea5a5a5a, SLOT_ISO },	// W1
	{ 15,  0xea5a5a5a, SLOT_ISO },	// W2
	{ 15,  0xea5a5a5a, SLOT_ISO },	// W2B
	{ 250, 0xe5555555, SLOT_MIX },	// B1
	{ 7,   0xea5a5a5a, SLOT_MIX },	// B2
	{ 5,   0xe5555555, SLOT_MIX },	// B3
	{ 50,  0xe5555555, SLOT_MIX },	// B4
	{ 20,  0xea5a5a5a, SLOT_ISO },	// LK
	{ 500, 0x55555555, SLOT_MIX },	// BLK
	{ 5,   0xea5a5a5a, SLOT_MIX },	// E2G
	{ 5,   0xffffffff, SLOT_ISO },	// E5G
	{ 5,   0xe5555555, SLOT_MIX },	// EBT
	{ 5,   0x55555555, SLOT_MIX },	// ENULL
	{ 250, 0xea5a5a5a, SLOT_MIX },	// WLK
	{ 50,  0xffffffff, SLOT_ISO },	// W1FDD
	{ 50,  0xffffdfff, SLOT_ISO },	// B1FDD
};


/*!	struct rtw89_btc_fbtc_slot (core.h:3339-3343) at \a p: duration,
	coex table, slot type, little endian, packed.
*/
static void
rtwx_btc_put_slot(uint8_t* p, uint16_t dur, uint32_t cxtbl, uint16_t type)
{
	le16enc(p, dur);
	le32enc(p + 2, cxtbl);
	le16enc(p + 6, type);
}


/*!	The slots of the policy rtw89_btc_set_policy_v1() (coex.c) builds for
	a fixed TDMA (BTC_CXP_FIX_TDxxyy, as _action_bt_idle() picks them for a
	shared antenna, coex.c:5780-5818): the Wi-Fi slot W1 isolated with
	cxtbl[8], the BT slot B1 mixed with cxtbl[2]; the others at s_def.
*/
static void
rtwx_btc_slot(int index, uint16_t* dur, uint32_t* cxtbl, uint16_t* type)
{
	*dur = kSlotDefaults[index].dur;
	*cxtbl = kSlotDefaults[index].cxtbl;
	*type = kSlotDefaults[index].type;
	if (index == CXST_W1) {
		*dur = rtwx_settings.bt_coex_wl_ms;
		*cxtbl = 0xea5a5a5a;
		*type = SLOT_ISO;
	} else if (index == CXST_B1) {
		*dur = rtwx_settings.bt_coex_bt_ms;
		*cxtbl = 0xe5555555;
		*type = SLOT_MIX;
	}
}


/* _send_fw_cmd() (coex.c:1013-1080) without the H2C macro (para_ver 0) */
static status_t
rtwx_btc_h2c(struct rtwx_softc* sc, uint8_t function, bool doneAck,
	const void* data, uint32_t length)
{
	return rtwx_fw_h2c_send(sc, H2C_CAT_OUTSRC, BTFC_SET, function, false,
		doneAck, data, length);
}


/*!	_write_scbd() and rtw89_mac_cfg_sb() (coex.c:7011-7060, mac.c): the
	scoreboard Wi-Fi shows the BT firmware, with the firmware's bits kept
	and the toggle bit set.
*/
static void
rtwx_btc_write_scoreboard(struct rtwx_softc* sc, uint32_t value)
{
	uint32_t fw = FIELD_GET(B_MAC_AX_SB_FW_MASK,
		rtwx_read32(sc, R_AX_SCOREBOARD));
	fw = (fw & ~B_MAC_AX_BTGS1_NOTIFY) | MAC_AX_NOTIFY_TP_MAJOR;
	rtwx_write32(sc, R_AX_SCOREBOARD, B_AX_TOGGLE
		| FIELD_PREP(B_MAC_AX_SB_DRV_MASK, value)
		| FIELD_PREP(B_MAC_AX_SB_FW_MASK, fw));
	snooze(1000);	// "avoid BT FW loss information"
}


/*!	BT on: what rtw89_btc_ntfy_init() (coex.c:8723-8778) and then
	_action_bt_idle() (coex.c:5780-5818) do for the 8852B while no BT link
	is known:
	 - _set_ant(BTC_ANT_W2G) (coex.c:5603-5713), which falls to the PTA
	   case: Wi-Fi and BT grants and WL_ACT by the hardware (the GNT
	   register at 0, rtw89_mac_cfg_gnt(), mac.c), Wi-Fi owning the PTA,
	   and the BT priority table with GNT_WL for TX and RX
	   (_set_bt_plut(), rtw89_mac_cfg_plt_ax(), mac.c);
	 - the scoreboard telling the BT firmware that Wi-Fi is active and on,
	   and that TDMA runs (coex.c:8752-8753, 4737);
	 - the firmware's coexistence: driver info INIT (rtw89_fw_h2c_cxdrv_init(),
	   fw.c:5804-5860, format 0) and CTRL (rtw89_fw_h2c_cxdrv_ctrl(), fw.c:
	   6851-6890), the slot table (rtw89_btc_fw_set_slots(), coex.c:
	   3050-3085, format 1) and the policy (_fw_set_policy(), coex.c:
	   3210-3255: the TDMA, format 3, and every slot).
	The policy is a fixed TDMA of bt_coex_wl_ms Wi-Fi and bt_coex_bt_ms BT
	(rtw89 picks 40/10 or 50/50 by the BT and Wi-Fi state it learns from
	the firmware's BT reports, which are not read here). No null-data
	power save around the BT slot (CXFLC_OFF), so the AP may send into it.
*/
static status_t
rtwx_coex_init_bt(struct rtwx_softc* sc, bool shared)
{
	status_t status = rtwx_write_lte(sc, R_AX_LTE_SW_CFG_1, 0);
	rtwx_write16(sc, R_AX_BT_PLT,
		B_AX_TX_PLT_GNT_WL | B_AX_RX_PLT_GNT_WL | B_AX_PLT_EN);
	rtwx_btc_write_scoreboard(sc,
		BTC_WSCB_ACTIVE | BTC_WSCB_ON | BTC_WSCB_BTLOG | BTC_WSCB_TDMA);

	// struct rtw89_h2c_cxinit (fw.h:2481-2495, 2590-2604)
	uint8_t init[14];
	memset(init, 0, sizeof(init));
	init[0] = CXDRVINFO_INIT;
	init[1] = sizeof(init) - 2;
	init[2] = shared ? 0 : 1;					// BTC_ANT_SHARED/DEDICATED
	init[3] = shared ? 2 : 3;					// antennas
	init[4] = 10;								// isolation
	init[5] = 0;								// single pos, diversity, BTG pos
	init[6] = sc->sc_efuse.rfe_type;
	init[7] = sc->sc_cv;
	init[8] = (shared ? 1 : 0) << 1;			// BT_POS: BTG / alone
	init[9] = 0;								// kt_ver_adie
	init[10] = 6;								// afh_guard_ch, rtw8852b.c:1036
	init[11] = BIT(1);							// WL_INITOK
	if (status == B_OK)
		status = rtwx_btc_h2c(sc, SET_DRV_INFO, false, init, sizeof(init));

	// H2C_LEN_CXDRVINFO_CTRL: manual, ignore BT, always freerun all off
	uint8_t ctrl[6];
	memset(ctrl, 0, sizeof(ctrl));
	ctrl[0] = CXDRVINFO_CTRL;
	ctrl[1] = sizeof(ctrl) - 2;
	if (status == B_OK)
		status = rtwx_btc_h2c(sc, SET_DRV_INFO, false, ctrl, sizeof(ctrl));

	// struct rtw89_btc_btf_set_slot_table
	uint8_t table[2 + CXST_MAX * 8];
	table[0] = BTF_SET_SLOT_TABLE_VER;
	table[1] = CXST_MAX;
	for (int i = 0; i < CXST_MAX; i++) {
		uint16_t dur, type;
		uint32_t cxtbl;
		rtwx_btc_slot(i, &dur, &cxtbl, &type);
		rtwx_btc_put_slot(table + 2 + i * 8, dur, cxtbl, type);
	}
	if (status == B_OK)
		status = rtwx_btc_h2c(sc, SET_SLOT_TABLE, true, table, sizeof(table));

	// the policy: a TDMA TLV (struct rtw89_btc_fbtc_tdma_v3), then a slot
	// TLV (struct btc_fbtc_1slot) for every slot, as at the first policy
	uint8_t policy[2 + 12 + CXST_MAX * (2 + 10)];
	uint32_t length = 0;
	policy[length++] = CXPOLICY_TDMA;
	policy[length++] = 12;
	policy[length++] = RTWX_FCXTDMA;			// fver
	policy[length++] = 0;
	policy[length++] = 0;
	policy[length++] = 0;
	policy[length++] = CXTDMA_FIX;				// type
	policy[length++] = 0;						// rxflctrl: CXFLC_OFF
	policy[length++] = 0;						// txflctrl: CXTPS_OFF
	policy[length++] = 0x11;					// bind: BT 1st, MAC 0
	policy[length++] = 0;						// leak_n
	policy[length++] = 0;						// ext_ctrl
	policy[length++] = 0;						// rxflctrl_role
	policy[length++] = 0;						// option_ctrl
	for (int i = 0; i < CXST_MAX; i++) {
		uint16_t dur, type;
		uint32_t cxtbl;
		rtwx_btc_slot(i, &dur, &cxtbl, &type);
		policy[length++] = CXPOLICY_SLOT;
		policy[length++] = 10;
		policy[length++] = RTWX_FCXSLOTS;
		policy[length++] = i;
		rtwx_btc_put_slot(policy + length, dur, cxtbl, type);
		length += 8;
	}
	if (status == B_OK)
		status = rtwx_btc_h2c(sc, SET_CX_POLICY, true, policy, length);

	uint32_t readback = 0;
	rtwx_read_lte(sc, R_AX_LTE_SW_CFG_1, &readback);
	RTWX_NOTE("coex: BT on, %s antenna: PTA arbitration (LTE_SW_CFG_1 "
		"0x%08x, BT_PLT 0x%04x, scoreboard 0x%08x), firmware TDMA %" B_PRIu32
		"/%" B_PRIu32 " ms (Wi-Fi/BT)%s%s", shared ? "shared" : "dedicated",
		readback, rtwx_read16(sc, R_AX_BT_PLT),
		rtwx_read32(sc, R_AX_SCOREBOARD), rtwx_settings.bt_coex_wl_ms,
		rtwx_settings.bt_coex_bt_ms, status == B_OK ? "" : ": H2C failed: ",
		status == B_OK ? "" : strerror(status));
	if (sc->sc_gone)
		return B_DEV_NOT_READY;
	return status;
}


/*!	Wi-Fi goes down with BT on: rtw89_btc_ntfy_poweroff() (coex.c:
	8671-8686) clears the scoreboard and _action_wl_off() sets
	_set_ant(BTC_ANT_WOFF) (coex.c:5660-5664): the grants by software,
	Wi-Fi low and BT high, and the PTA to BT, so BT keeps the antenna
	while Wi-Fi is off.
*/
void
rtwx_coex_wl_off(struct rtwx_softc* sc)
{
	if (!rtwx_settings.bt_coex)
		return;
	rtwx_btc_write_scoreboard(sc, 0);
	rtwx_write_lte(sc, R_AX_LTE_SW_CFG_1,
		B_AX_GNT_BT_RFC_S0_SW_VAL | B_AX_GNT_BT_BB_S0_SW_VAL
		| B_AX_GNT_BT_RFC_S0_SW_CTRL | B_AX_GNT_BT_BB_S0_SW_CTRL
		| B_AX_GNT_WL_RFC_S0_SW_CTRL | B_AX_GNT_WL_BB_S0_SW_CTRL
		| B_AX_GNT_BT_RFC_S1_SW_VAL | B_AX_GNT_BT_BB_S1_SW_VAL
		| B_AX_GNT_BT_RFC_S1_SW_CTRL | B_AX_GNT_BT_BB_S1_SW_CTRL
		| B_AX_GNT_WL_RFC_S1_SW_CTRL | B_AX_GNT_WL_BB_S1_SW_CTRL);
	// rtw89_mac_cfg_ctrl_path(rtwdev, false)
	rtwx_write8(sc, R_AX_SYS_SDIO_CTRL + 3,
		rtwx_read8(sc, R_AX_SYS_SDIO_CTRL + 3) & ~BIT(2));
	RTWX_NOTE("coex: Wi-Fi off, the antenna to BT");
}
