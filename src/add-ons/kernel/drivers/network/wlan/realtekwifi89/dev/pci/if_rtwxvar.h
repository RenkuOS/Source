/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _IF_RTWXVAR_H_
#define _IF_RTWXVAR_H_


#include <net/if.h>
#include <net/if_media.h>
#include <netinet/in.h>
#include <netinet/if_ether.h>

#include <net80211/ieee80211_var.h>

#include "if_rtwx_reg.h"
#include "if_rtwx_hw.h"
#include "if_rtwx_phy.h"
#include "if_rtwx_rfk.h"


/*
 * Logging. Every line starts with "rtwx: ".
 *  - RTWX_NOTE: always; the attach banner, the init and stop results, the
 *    scan summaries, the stage lines and errors the glue reports.
 *  - RTWX_LOG: the bring-up detail of the earlier stages (tables,
 *    calibrations, MAC init); at rtwx_debug 1 only while the chip is being
 *    probed or started (rtwx_bringup), at 2 also on every channel switch.
 *  - RTWX_DPRINTF(level): per frame and per C2H detail, level 3.
 * The default level comes from RTWX_DEBUG_LEVEL at compile time.
 */
extern int rtwx_debug;

/*!	Switches read at attach from the driver settings file
	(~/config/settings/kernel/drivers/realtekwifi89, load_driver_settings()):
	one "name true|false" per line. Missing names keep the defaults, which
	are rtw89's behaviour.
*/
struct rtwx_settings {
	bool				rx_ampdu;		// accept the AP's RX Block Ack agreements
	bool				ba_cam_static;	// static BA CAM entries for them
	bool				cfo;			// the efuse crystal cap and DCFO set up
	bool				cfo_track;		// the crystal cap and DCFO tracked
	bool				bt_coex;		// BT gets airtime (PTA + firmware TDMA)
	uint32_t			bt_coex_wl_ms;	// TDMA Wi-Fi slot
	uint32_t			bt_coex_bt_ms;	// TDMA BT slot
};
extern struct rtwx_settings rtwx_settings;
extern bool rtwx_bringup;

#define RTWX_NOTE(format, args...)	printf("rtwx: " format "\n", ##args)
#define RTWX_LOG(format, args...) \
	do { \
		if (rtwx_debug >= 2 || (rtwx_debug >= 1 && rtwx_bringup)) \
			printf("rtwx: " format "\n", ##args); \
	} while (false)
#define RTWX_DPRINTF(level, format, args...) \
	do { \
		if (rtwx_debug >= (level)) \
			printf("rtwx: " format "\n", ##args); \
	} while (false)

/*
 * How much of BAR 2 is mapped: the MAC registers up to the end of the CMAC
 * block (R_AX_CMAC_REG_END), the BB registers and the direct RF windows
 * (RTW89_PHY_CR_BASE + 0xe000 and + 0xf000, rtw8852b.c:970), and the
 * indirect access window of the MAC tables (R_AX_INDIR_ACCESS_ENTRY,
 * 0x40000, mac.h:302). The BAR is 1 MiB on the RTL8852BE.
 */
#define RTWX_MMIO_WINDOW			0x80000

/* Sizes of the 8852B efuse maps (rtw8852b.c:1022-1030) */
#define RTWX_EFUSE_SEC_CTRL_SIZE	4
#define RTWX_EFUSE_PHYSICAL_SIZE	1216
#define RTWX_EFUSE_LOGICAL_SIZE		2048
#define RTWX_EFUSE_DAV_PHYSICAL_SIZE	96
#define RTWX_EFUSE_DAV_LOGICAL_SIZE	16
#define RTWX_EFUSE_PHYCAP_ADDR		0x580
#define RTWX_EFUSE_PHYCAP_SIZE		128


/*
 * DMA rings. The 8852B uses TX channels ACH0-3, CH8, CH9 and CH12 (the
 * firmware command channel) and RX channels RXQ and RPQ. rtw89 gives every
 * ring 256 descriptors (pci.c:3590-3830), and so does this.
 */
#define RTWX_TXCH_NUM				7
#define RTWX_TXCH_CH12				6		// index of the FWCMD channel
#define RTWX_RXCH_NUM				2
#define RTWX_RXCH_RXQ				0
#define RTWX_RXCH_RPQ				1
#define RTWX_RXBD_NUM				256
#define RTWX_RX_BUF_STRIDE			11520	// RTW89_PCI_RX_BUF_SIZE, rounded up
#define RTWX_H2C_DESC_SIZE			24		// struct rtw89_txwd_body
#define RTWX_H2C_SLOT_SIZE			2080	// descriptor + 8 + 2020, rounded up
#define RTWX_DMA_DESC_SIZE			8		// struct rtw89_pci_{tx,rx}_bd_32

#define RTWX_ONES_REGS_MAX			16

/*
 * TX slots: per ring (ACH0-3 and the management channel CH8), each slot a
 * WD page (RTWX_TX_WD_AREA bytes) and the frame behind it, copied there.
 * rtw89 keeps 512 WD pages per ring and maps the frame where it is
 * (pci.h:1124-1125); its rings still hold at most 255 frames, as one of
 * the 256 BDs stays free (pci.c:1222-1231). BE, which carries the data and
 * a download's TCP ACKs, gets those 255; the others (BK and VI: data with
 * those priorities, rare; VO: EAPOL and voice priority; management) 32.
 * Slot numbers fit a uint8_t (0-254).
 */
#define RTWX_TX_RING_NUM			5
#define RTWX_TX_RING_MGMT			4
#define RTWX_TX_SLOTS_MAX			255
#define RTWX_TX_SLOTS_BE			255
#define RTWX_TX_SLOTS_OTHER			32
#define RTWX_IFQ_MAXLEN				256		// OpenBSD's IFQ_MAXLEN
#define RTWX_TX_SLOT_SIZE			2048
#define RTWX_TX_WD_AREA				128
#define RTWX_TX_RATE_NONE			0xff

/*!	A frame the hardware encrypts: its key's security CAM entry and the
	CCMP header to put behind the 802.11 header.
*/
struct rtwx_tx_sec {
	uint8_t				cam_index;
	uint8_t				iv[8];
};

struct rtwx_tx_ring {
	uint32_t			wp;			// next BD to fill
	uint32_t			rp;			// next BD the hardware has not passed
	uint8_t				bd_slot[RTW89_PCI_TXBD_NUM_MAX];
	uint8_t				free[RTWX_TX_SLOTS_MAX];
	uint32_t			free_count;
	uint8_t				slot_state[RTWX_TX_SLOTS_MAX];
	uint32_t			queued;		// since attach
	uint32_t			released;
	uint32_t			retry_limit;
	uint32_t			lifetime;
	uint32_t			dropped;	// MAC ID drop and others
	uint32_t			watch_released;	// released at the last health check
	uint32_t			watch_ticks;	// checks with frames held, no release
	uint32_t			full;		// frames refused: no slot or no BD
};

struct rtwx_dma_mem {
	bus_dmamap_t		map;
	bus_dma_segment_t	segment;
	int					segments;
	void*				vaddr;
	bus_addr_t			paddr;
	bus_size_t			size;
};


/*!	An 802.11 frame waiting for the PPDU status that carries its signal
	strength; the fields are those rtw89_core_rx_ppdu_match() compares.
*/
struct rtwx_rx_pending {
	struct mbuf*		m;
	uint16_t			data_rate;
	uint8_t				bw;
	uint8_t				gi_ltf;
	uint8_t				channel;
	bool				hw_decrypted;
};

#define RTWX_RX_PENDING_MAX			16
#define RTWX_RSSI_UNKNOWN			(-100)	// dBm, a frame without a signal
#define RTWX_EAPOL_LOGGED			8		// EAPOL frames logged per association

/* the largest frame joined from several RX buffers: a 14-bit packet size */
#define RTWX_RX_JOIN_MAX			16383

#define RTWX_BA_CAM_NUM				2		// static BA CAM entries, rtw8852b.c:1017

/* security CAM entries used: a pairwise and up to three group keys need
   four; the 8852B has 128 (rtw8852b.c:1016) */
#define RTWX_SEC_CAM_NUM			8
#define RTWX_HW_KEYS				8		// net80211 keys in the hardware

#define RTWX_TRACK_PERIOD_MS		2000	// RTW89_TRACK_WORK_PERIOD, core.h
#define RTWX_TX_STUCK_TICKS			3		// health checks without a release
#define RTWX_STATS_TICKS			15		// counters logged every 30 s in RUN
#define RTWX_STALL_TICKS			5		// RX flow window of the stall check
#define RTWX_STALL_MIN_FRAMES		500		// frames per window worth watching
#define RTWX_RX_FLOWS				9		// TIDs 0-7, then non-QoS data
#define RTWX_RX_FLOW_NONQOS			8
#define RTWX_SEQ_HISTORY			8		// sequence numbers kept per flow
#define RTWX_SEQ_RETRY				0x8000	// in the history: the retry bit
#define RTWX_DROP_RUN				8		// drops in a row that are logged
#define RTWX_DROP_LOG_INTERVAL		10000000	// us between two such lines
#define RTWX_RESTART_SETTLED		300000000	// us up that reset the backoff

/*!	Counters since attach; the stop line and the scan summaries log them. */
#define RTWX_C2H_TYPES				8

struct rtwx_stats {
	uint32_t			interrupts;
	uint32_t			rxq_buffers;
	uint32_t			rpq_buffers;
	uint32_t			rpq_reports;
	uint32_t			frames;			// handed to net80211
	uint32_t			beacons;		// beacons and probe responses
	uint32_t			ppdu_status;
	uint32_t			ppdu_matched;	// frames that got their signal
	uint32_t			no_signal;		// frames without a matching status
	uint32_t			crc_errors;
	uint32_t			icv_errors;
	uint32_t			dropped;		// frames lost: bad descriptors, no mbuf
	uint32_t			ctl_short;		// ACK/CTS: too short for net80211
	uint32_t			split;			// frames joined from several buffers
	uint32_t			c2h;
	uint32_t			c2h_unhandled;
	uint32_t			rdu;			// RX descriptors unavailable
	uint32_t			halt_c2h;
	uint32_t			watchdog;
	uint32_t			tx_dropped;		// frames that could not be queued
	uint32_t			tx_bad_reports;	// release reports for no frame
	uint32_t			tx_oactive;		// times the send queue was stopped
	uint32_t			rx_tid[8];		// QoS data frames to us, per TID
	uint32_t			rx_nonqos;		// non-QoS data frames to us
	uint32_t			rx_hwdec;		// frames the hardware decrypted
	uint32_t			rx_bar;			// BlockAckReq frames
	uint32_t			rx_not_to_us;	// unicast frames for another address
	uint32_t			rx_nombuf;		// frames without an mbuf (in dropped)
	uint32_t			rxq_poll_cap;	// interrupts that left RXQ buffers
	// unhandled C2Hs by type (category << 14 | class << 8 | function), the
	// first RTWX_C2H_TYPES types seen; the rest in c2h_type_other
	uint16_t			c2h_type[RTWX_C2H_TYPES];
	uint32_t			c2h_type_count[RTWX_C2H_TYPES];
	uint32_t			c2h_types;
	uint32_t			c2h_type_other;
};


struct rtwx_softc {
	device_t			sc_dev;
	struct ieee80211com	sc_ic;
	area_id				sc_mmio_area;
	volatile uint8_t*	sc_mmio;
	bool				sc_gone;		// a register read 0xffffffff
	uint8_t				sc_cv;			// cut version, CHIP_CAV...
	uint8_t				sc_acv;			// cut version of the analog die
	struct rtwx_efuse	sc_efuse;

	// stage 1c, DMA
	bus_dma_tag_t		sc_dmat;		// 32-bit parent tag
	struct rtwx_dma_mem	sc_txbd;		// TX descriptor rings
	struct rtwx_dma_mem	sc_rxbd;		// RX descriptor rings
	struct rtwx_dma_mem	sc_rxbuf[RTWX_RXCH_NUM];	// RX buffers
	struct rtwx_dma_mem	sc_h2cbuf;		// one H2C buffer per CH12 descriptor
	struct rtwx_dma_mem	sc_txbuf;		// TX slots
	struct rtwx_tx_ring	sc_txq[RTWX_TX_RING_NUM];
	struct rtwx_vif		sc_vif;
	struct {
		bool			valid;
		uint8_t			tid;
	}					sc_ba_cam[RTWX_BA_CAM_NUM];
	uint8_t				sc_sec_cam_map;	// security CAM entries in use
	struct {
		struct ieee80211_key*	key;	// NULL: free
		int				index;		// its security CAM entry
	}					sc_hw_keys[RTWX_HW_KEYS];
	uint8_t				sc_tx_basic_index;	// lowest basic rate of the BSS
	uint8_t				sc_tx_supp_index;	// lowest rate the AP supports
	bool				sc_ra_stbc;
	bool				sc_ra_ldpc;
	uint32_t			sc_h2c_wp;		// CH12 host index
	uint32_t			sc_rx_rp[RTWX_RXCH_NUM];
	bool				sc_dma_running;	// DMA may run: no freeing
	uint32_t			sc_h2c_count;
	uint8_t				sc_h2c_counter;	// H2C register counter (fw.c:9229)
	uint8_t				sc_c2h_counter;
	uint8_t				sc_h2c_seq;		// H2C packet sequence (fw.c:1686)

	// registers seen reading all ones on a present device (logged once)
	uint32_t			sc_ones_regs[RTWX_ONES_REGS_MAX];
	uint32_t			sc_ones_count;

	// stage 2b, PHY
	struct rtwx_phy_table	sc_bb_table;
	struct rtwx_phy_table	sc_bb_gain_table;
	struct rtwx_phy_table	sc_rf_table[RTWX_RF_PATH_NUM];
	struct rtwx_phy_table	sc_nctl_table;
	struct rtwx_txpwr_conf	sc_txpwr[RTWX_FW_ELEMENT_ID_NUM];
	struct rtwx_bb_gain		sc_bb_gain;
	uint32_t			sc_rf_cfgch[RTWX_RF_PATH_NUM];	// last table value
	bool				sc_rf_cfgch_set[RTWX_RF_PATH_NUM];

	// stage 2c, RF calibration
	struct rtwx_chan		sc_chan;		// the channel the RF is on
	struct rtwx_dack_info	sc_dack;
	struct rtwx_iqk_info	sc_iqk;
	uint8_t				sc_dpk_gs;

	// stage 2d, channel and TX power
	struct rtwx_efuse_gain	sc_efuse_gain;
	struct rtwx_power_trim	sc_pwr_trim;
	uint8_t				sc_antenna_rx;	// 0 (both) or RF_B, from phycap
	uint8_t				sc_rx_nss;
	struct rtwx_txpwr_byrate	sc_byr[2];	// 2 GHz, 5 GHz
	bool				sc_byr_loaded;

	// stage 3, attach, interrupts, RX and net80211
	const struct firmware*	sc_fwfile;	// held until detach: the PHY
										// tables point into it
	struct rtwx_firmware	sc_fw;
	uint16_t			sc_command;		// PCI command register as found
	void*				sc_ih;
	bool				sc_msi;
	bool				sc_chip_up;		// powered on with the DMA set up
	volatile bool		sc_running;		// interrupts enabled
	bool				sc_started_once;
	uint32_t			sc_intrs[3];	// HIMR0, PCIE_HIMR00, PCIE_HIMR10
	uint8_t				sc_curr_ppdu_cnt;
	struct rtwx_rx_pending	sc_pending[RTWX_RX_PENDING_MAX];
	uint32_t			sc_pending_count;
	struct rtwx_stats	sc_stats;
	uint8_t*			sc_rx_join;		// RTWX_RX_JOIN_MAX bytes, from attach
	uint32_t			sc_rx_join_len;
	bool				sc_rx_joining;
	struct rtwx_rx_desc_info	sc_rx_join_desc;
	int					(*sc_newstate)(struct ieee80211com*,
							enum ieee80211_state, int);
	struct task			sc_newstate_task;
	enum ieee80211_state	sc_ns_state;
	int					sc_ns_arg;

	// stage 3b, scan
	struct timeout		sc_scan_to;		// dwell time on a scan channel
	bool				sc_scanning;

	// stage 4b, join
	bool				sc_joined;		// the BSSID is in the CAM
	bool				sc_associated;

	// stage 4c, WPA2
	bool				sc_port_valid;	// logged once per association
	uint32_t			sc_eapol_logged;

	// stage 5a, health and recovery
	struct timeout		sc_track_to;	// every RTWX_TRACK_PERIOD_MS
	struct task			sc_track_task;
	uint32_t			sc_track_ticks;
	bigtime_t			sc_last_beacon;	// from the BSS, while associated
	// TX diagnostics: how long the send queue stays stopped, the most BE
	// frames in flight, the firmware's last rate report (C2H RA STS_RPT)
	bigtime_t			sc_tx_stop_since;	// 0: not stopped
	bigtime_t			sc_tx_stop_total;
	bigtime_t			sc_tx_stop_max;
	uint32_t			sc_tx_be_max_in_flight;
	uint32_t			sc_ra_reports;
	uint8_t				sc_ra_mode;		// 0 legacy, 1 HT, 2 VHT, 3 HE
	uint8_t				sc_ra_rate;
	uint8_t				sc_ra_bw;
	uint8_t				sc_ra_giltf;
	// RX stall check: samples of the TID 0 and beacon counters, one per
	// health check, the last two windows
	uint32_t			sc_stall_rx[RTWX_RX_FLOWS][2 * RTWX_STALL_TICKS + 1];
	uint32_t			sc_stall_beacons[2 * RTWX_STALL_TICKS + 1];
	uint32_t			sc_stall_samples;
	uint32_t			sc_stall_reported;	// a bit per flow
	// the data frames to us per flow (TID, non-QoS): the last sequence
	// numbers, RTWX_SEQ_RETRY marking a retry
	struct rtwx_rx_flow {
		uint16_t		seq[RTWX_SEQ_HISTORY];
		uint32_t		seq_count;
		// the frames net80211 is about to drop (rtwx_rx_predict_drop())
		uint32_t		below;		// below the Block Ack window
		uint32_t		inside;		// a duplicate inside the window
		uint32_t		above;		// far above the window
		uint32_t		dup;		// a retry of the last sequence number
		uint32_t		run;		// drops in a row
		bigtime_t		logged;		// the last run line
		// the runs of drops: how many began with a hole in the window
		// (frames buffered behind a missing one), and their lengths: 1,
		// 2-7, 8-15, 16-31, 32-63, 64 and more
		uint32_t		runs;
		uint32_t		runs_hole;
		uint32_t		run_length[6];
		bool			run_hole;
	}					sc_rx_flow[RTWX_RX_FLOWS];
	struct task			sc_restart_task;
	struct timeout		sc_restart_to;	// the backoff before a restart
	uint32_t			sc_rx_filter;	// R_AX_RX_FLTR_OPT bits outside a scan
	// CFO tracking (struct rtw89_cfo_tracking_info, core.h): CFO in
	// 1/4 kHz (S(12,2) of the PHY status)
	struct {
		bool			enabled;
		uint8_t			def_cap;	// from the efuse
		uint8_t			cap;		// as read back (XI)
		uint8_t			cap_ub;
		uint8_t			cap_lb;
		bool			adjust;
		bool			lock;
		uint32_t		lock_count;
		int32_t			tail;		// samples of this period
		uint32_t		count;
		int32_t			last_avg;	// the last period's average
		uint32_t		last_count;
		int32_t			last_dcfo;	// the last DCFO compensation written
		uint32_t		adjustments;
		uint32_t		samples;	// since attach
	}					sc_cfo;
	uint32_t			sc_ampdu_refused;	// TIDs whose ADDBA was declined
	const char*			sc_restart_reason;	// a restart is pending
	uint32_t			sc_restart_attempt;	// restarts since the chip settled
	bigtime_t			sc_last_restart;
	bigtime_t			sc_scan_start;
	uint32_t			sc_scan_passes;
	uint32_t			sc_scan_hops;	// channels visited in this pass
	uint32_t			sc_scan_failed;	// channel switches that failed
	uint16_t			sc_scan_beacons[IEEE80211_CHAN_MAX + 1];
};


//	#pragma mark - register access


/* if_rtwx.c */
bool		rtwx_confirm_gone(struct rtwx_softc* sc, uint32_t reg);


/*!	A 32-bit read of all ones means the device may have dropped off the
	bus; rtwx_confirm_gone() decides, as some registers legitimately read
	all ones. The sequences check sc_gone after every step and stop.
*/
static inline uint32_t
rtwx_check_gone(struct rtwx_softc* sc, uint32_t reg, uint32_t value)
{
	if (value == 0xffffffff && !sc->sc_gone && rtwx_confirm_gone(sc, reg))
		sc->sc_gone = true;
	return value;
}


static inline uint32_t
rtwx_read32(struct rtwx_softc* sc, uint32_t reg)
{
	if (reg + 4 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return RTW89_R32_DEAD;
	}
	return rtwx_check_gone(sc, reg, *(volatile uint32_t*)(sc->sc_mmio + reg));
}


/*!	A 32-bit read without the device-gone check, for registers whose
	contents are data that may be all ones (C2H words, debug ports).
*/
static inline uint32_t
rtwx_read32_data(struct rtwx_softc* sc, uint32_t reg)
{
	if (reg + 4 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return RTW89_R32_DEAD;
	}
	return *(volatile uint32_t*)(sc->sc_mmio + reg);
}


static inline uint16_t
rtwx_read16(struct rtwx_softc* sc, uint32_t reg)
{
	if (reg + 2 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return 0xffff;
	}
	return *(volatile uint16_t*)(sc->sc_mmio + reg);
}


static inline uint8_t
rtwx_read8(struct rtwx_softc* sc, uint32_t reg)
{
	if (reg + 1 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return 0xff;
	}
	return sc->sc_mmio[reg];
}


static inline void
rtwx_write32(struct rtwx_softc* sc, uint32_t reg, uint32_t value)
{
	if (reg + 4 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return;
	}
	*(volatile uint32_t*)(sc->sc_mmio + reg) = value;
}


static inline void
rtwx_write16(struct rtwx_softc* sc, uint32_t reg, uint16_t value)
{
	if (reg + 2 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return;
	}
	*(volatile uint16_t*)(sc->sc_mmio + reg) = value;
}


static inline void
rtwx_write8(struct rtwx_softc* sc, uint32_t reg, uint8_t value)
{
	if (reg + 1 > RTWX_MMIO_WINDOW) {
		RTWX_LOG("bug: register 0x%04x is outside the mapped window", reg);
		return;
	}
	sc->sc_mmio[reg] = value;
}


/* if_rtwx_8852b.c */
uint32_t	rtwx_mac_read32(struct rtwx_softc* sc, uint32_t reg);
uint32_t	rtwx_read32_mask(struct rtwx_softc* sc, uint32_t reg,
				uint32_t mask);
void		rtwx_write32_set(struct rtwx_softc* sc, uint32_t reg,
				uint32_t bits);
void		rtwx_write32_clr(struct rtwx_softc* sc, uint32_t reg,
				uint32_t bits);
void		rtwx_write32_mask(struct rtwx_softc* sc, uint32_t reg,
				uint32_t mask, uint32_t data);
void		rtwx_write16_set(struct rtwx_softc* sc, uint32_t reg,
				uint16_t bits);
void		rtwx_write16_clr(struct rtwx_softc* sc, uint32_t reg,
				uint16_t bits);
void		rtwx_write8_set(struct rtwx_softc* sc, uint32_t reg, uint8_t bits);
void		rtwx_write8_clr(struct rtwx_softc* sc, uint32_t reg, uint8_t bits);
void		rtwx_write16_mask(struct rtwx_softc* sc, uint32_t reg,
				uint16_t mask, uint16_t data);
void		rtwx_write8_mask(struct rtwx_softc* sc, uint32_t reg,
				uint8_t mask, uint8_t data);
status_t	rtwx_poll32(struct rtwx_softc* sc, uint32_t reg, uint32_t mask,
				bool set, bigtime_t interval, bigtime_t timeout,
				uint32_t* _value);
status_t	rtwx_write_xtal_si(struct rtwx_softc* sc, uint8_t offset,
				uint8_t value, uint8_t mask);
status_t	rtwx_read_xtal_si(struct rtwx_softc* sc, uint8_t offset,
				uint8_t* _value);
status_t	rtwx_read_chip_ver(struct rtwx_softc* sc);
status_t	rtwx_mac_pwr_on(struct rtwx_softc* sc);
status_t	rtwx_mac_pwr_off(struct rtwx_softc* sc);
status_t	rtwx_8852b_mac_enable_bb_rf(struct rtwx_softc* sc);
status_t	rtwx_8852b_mac_disable_bb_rf(struct rtwx_softc* sc);

/* if_rtwx_dma.c */
status_t	rtwx_dma_init(struct rtwx_softc* sc);
void		rtwx_dma_fini(struct rtwx_softc* sc);
status_t	rtwx_dma_alloc(struct rtwx_softc* sc, struct rtwx_dma_mem* mem,
				bus_size_t size, bus_size_t alignment, const char* name);
void		rtwx_dma_free(struct rtwx_softc* sc, struct rtwx_dma_mem* mem);
void		rtwx_dma_sync(struct rtwx_softc* sc, struct rtwx_dma_mem* mem,
				int operation);

/* if_rtwx_pci.c */
status_t	rtwx_pci_alloc_rings(struct rtwx_softc* sc);
void		rtwx_pci_free_rings(struct rtwx_softc* sc);
void		rtwx_mac_ctrl_hci_dma_trx(struct rtwx_softc* sc, bool enable);
status_t	rtwx_pci_mac_pre_init(struct rtwx_softc* sc);
status_t	rtwx_pci_fwcmd_tx(struct rtwx_softc* sc, const void* data,
				uint32_t length, bool download);
status_t	rtwx_pci_wait_fwcmd_idle(struct rtwx_softc* sc);
void		rtwx_pci_power_wake(struct rtwx_softc* sc, bool up);
status_t	rtwx_pci_mac_post_init(struct rtwx_softc* sc);
status_t	rtwx_pci_deinit(struct rtwx_softc* sc);
uint32_t	rtwx_pci_tx_hw_index(struct rtwx_softc* sc, int ring);
void		rtwx_pci_log_rings(struct rtwx_softc* sc, const char* prefix);
bool		rtwx_pci_tx_bd_available(struct rtwx_softc* sc, int ring);
void		rtwx_pci_tx_submit(struct rtwx_softc* sc, int ring, uint32_t index,
				uint32_t wdAddress, uint32_t wdLength, uint32_t wp);
void		rtwx_pci_config_intr_mask(struct rtwx_softc* sc);
void		rtwx_pci_enable_intr(struct rtwx_softc* sc);
void		rtwx_pci_clear_intr(struct rtwx_softc* sc);
void		rtwx_pci_disable_intr(struct rtwx_softc* sc);
void		rtwx_pci_interrupt(struct rtwx_softc* sc);

/* if_rtwx_rx.c */
void		rtwx_rx_buffer(struct rtwx_softc* sc, const uint8_t* buffer);
void		rtwx_rx_release_report(struct rtwx_softc* sc,
				const uint8_t* buffer);
void		rtwx_rx_flush_pending(struct rtwx_softc* sc, bool deliver);

/* if_rtwx_vif.c */
void		rtwx_port_update(struct rtwx_softc* sc);
status_t	rtwx_fw_h2c_role_maintain(struct rtwx_softc* sc, uint8_t mode);
status_t	rtwx_fw_h2c_join_info(struct rtwx_softc* sc, bool disconnected);
status_t	rtwx_fw_h2c_cam(struct rtwx_softc* sc);
void		rtwx_vif_type_mapping(struct rtwx_softc* sc, bool associated);
status_t	rtwx_vif_init(struct rtwx_softc* sc);
status_t	rtwx_ra_assoc(struct rtwx_softc* sc, const struct rtwx_ra_input* in,
				uint64_t* _mask);
status_t	rtwx_fw_h2c_set_edca(struct rtwx_softc* sc, uint8_t ac, uint8_t aifsn,
				uint8_t ecwMin, uint8_t ecwMax, uint16_t txop, bool shortSlot);
status_t	rtwx_vif_set_bssid(struct rtwx_softc* sc, const uint8_t* bssid);
status_t	rtwx_vif_assoc(struct rtwx_softc* sc, uint16_t aid,
				uint16_t beaconInterval, uint8_t dtim);
status_t	rtwx_vif_disconnect(struct rtwx_softc* sc);

int			rtwx_ba_cam(struct rtwx_softc* sc, bool valid, uint8_t tid,
				uint16_t ssn, uint16_t bufferSize);
void		rtwx_ba_reset(struct rtwx_softc* sc);
int			rtwx_sec_key_install(struct rtwx_softc* sc, const uint8_t* key,
				uint8_t keyId, bool pairwise);
void		rtwx_sec_key_remove(struct rtwx_softc* sc, int index);
void		rtwx_sec_reset(struct rtwx_softc* sc);

/* if_rtwx_tx.c */
void		rtwx_tx_reset(struct rtwx_softc* sc);
uint32_t	rtwx_tx_slots_total(void);
bool		rtwx_tx_ring_available(struct rtwx_softc* sc, int ring);
void		rtwx_tx_release(struct rtwx_softc* sc, uint32_t rpp);
int			rtwx_tx_frame(struct rtwx_softc* sc, struct mbuf* m, bool eapol,
				const struct rtwx_tx_sec* sec);
void		rtwx_tx_stop(struct rtwx_softc* sc);
int			rtwx_tx_check_stuck(struct rtwx_softc* sc);
void		rtwx_tx_log_rings(struct rtwx_softc* sc, const char* prefix);

/* if_rtwx.c */
int			rtwx_intr_check(device_t dev);
void		rtwx_tx_resume(struct rtwx_softc* sc);
void		rtwx_restart_request(struct rtwx_softc* sc, const char* reason);
void		rtwx_rx_deliver(struct rtwx_softc* sc, struct mbuf* m, int rssi,
				uint8_t channel, bool hwDecrypted);

/* if_rtwx_mac.c */
status_t	rtwx_mac_dmac_pre_init(struct rtwx_softc* sc);
status_t	rtwx_mac_sys_init(struct rtwx_softc* sc);
status_t	rtwx_mac_dle_init_scc(struct rtwx_softc* sc);
status_t	rtwx_mac_hfc_init_scc(struct rtwx_softc* sc);
status_t	rtwx_mac_dmac_init(struct rtwx_softc* sc);
status_t	rtwx_mac_cmac_init(struct rtwx_softc* sc);
status_t	rtwx_mac_enable_imr(struct rtwx_softc* sc);
status_t	rtwx_mac_set_host_rpr(struct rtwx_softc* sc);
status_t	rtwx_mac_cfg_ppdu_status(struct rtwx_softc* sc);
void		rtwx_mac_update_rts_threshold(struct rtwx_softc* sc);
void		rtwx_mac_set_rx_fltr(struct rtwx_softc* sc, uint32_t rxFilter);
status_t	rtwx_mac_stop_sch_tx(struct rtwx_softc* sc, uint16_t* _txEnable);
status_t	rtwx_mac_resume_sch_tx(struct rtwx_softc* sc, uint16_t txEnable);
void		rtwx_mac_disable_cpu(struct rtwx_softc* sc);
status_t	rtwx_mac_enable_cpu(struct rtwx_softc* sc, uint8_t bootReason,
				bool download);
status_t	rtwx_fwdl_check_path_ready(struct rtwx_softc* sc, bool h2c);
status_t	rtwx_fw_check_rdy(struct rtwx_softc* sc);
void		rtwx_fw_dl_fail_dump(struct rtwx_softc* sc);

/* if_rtwx_fw.c */

status_t	rtwx_fw_recognize(struct rtwx_softc* sc, const uint8_t* data,
				size_t size, struct rtwx_firmware* firmware);
status_t	rtwx_fw_download(struct rtwx_softc* sc,
				const struct rtwx_firmware* firmware);
void		rtwx_fw_recognize_elements(struct rtwx_softc* sc,
				const uint8_t* data, size_t size);
status_t	rtwx_mac_setup_phycap(struct rtwx_softc* sc);
status_t	rtwx_fw_h2c_send(struct rtwx_softc* sc, uint8_t category,
				uint8_t class_, uint8_t function, bool recAck, bool doneAck,
				const void* payload, uint32_t length);
status_t	rtwx_fw_h2c_set_ofld_cfg(struct rtwx_softc* sc);
status_t	rtwx_fw_h2c_rf_reg(struct rtwx_softc* sc, uint8_t path,
				uint8_t page, const uint32_t* data, uint32_t count);
status_t	rtwx_fw_sch_tx_en(struct rtwx_softc* sc, uint16_t txEnable,
				uint16_t mask);

/* if_rtwx_phy.c */

/*!	What applying a table did, for the log (rtw89_phy_init_reg(),
	phy.c:1815-1883, and rtw89_phy_sel_headline(), phy.c:1733-1813).
*/
struct rtwx_table_stats {
	uint32_t	headlines;
	uint32_t	headline_index;
	uint32_t	headline_case;		// 1-4 as in rtw89_phy_sel_headline()
	uint32_t	target;
	uint32_t	branches;			// IF and ELIF lines
	uint32_t	checks_taken;		// CHECK lines that matched
	uint32_t	applied;			// entries handed to the config function
	uint32_t	skipped;			// entries in branches not taken
	uint32_t	delays;
	uint32_t	delay_us;
	uint32_t	errors;				// failed writes (RF), out of window (BB)
	uint32_t	first_addr;
	uint32_t	last_addr;
};

typedef void (*rtwx_phy_config_func)(struct rtwx_softc* sc, uint32_t addr,
	uint32_t data, uint8_t path, void* context,
	struct rtwx_table_stats* stats);

void		rtwx_chan_create(struct rtwx_chan* chan, uint8_t center,
				uint8_t primary, uint8_t band, uint8_t width);
uint32_t	rtwx_phy_read32(struct rtwx_softc* sc, uint32_t addr);
uint32_t	rtwx_phy_read32_mask(struct rtwx_softc* sc, uint32_t addr,
				uint32_t mask);
void		rtwx_phy_write32(struct rtwx_softc* sc, uint32_t addr,
				uint32_t data);
void		rtwx_phy_write32_mask(struct rtwx_softc* sc, uint32_t addr,
				uint32_t mask, uint32_t data);
void		rtwx_phy_write32_set(struct rtwx_softc* sc, uint32_t addr,
				uint32_t bits);
void		rtwx_phy_write32_clr(struct rtwx_softc* sc, uint32_t addr,
				uint32_t bits);
void		rtwx_cfo_init(struct rtwx_softc* sc);
void		rtwx_cfo_sample(struct rtwx_softc* sc, int16_t cfo);
void		rtwx_cfo_track(struct rtwx_softc* sc, bool linked);
void		rtwx_cfo_log(struct rtwx_softc* sc, const char* prefix);
status_t	rtwx_phy_init_reg(struct rtwx_softc* sc,
				const struct rtwx_phy_table* table, const char* name,
				rtwx_phy_config_func config, void* context,
				struct rtwx_table_stats* stats);
void		rtwx_phy_log_table(const char* name,
				const struct rtwx_table_stats* stats, bigtime_t start);
status_t	rtwx_phy_init_bb_reg(struct rtwx_softc* sc);
status_t	rtwx_phy_init_bb_gain(struct rtwx_softc* sc);
void		rtwx_phy_bb_reset(struct rtwx_softc* sc);
status_t	rtwx_phy_init_rf_nctl(struct rtwx_softc* sc);

/* if_rtwx_rf.c */
uint32_t	rtwx_rf_read(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
				uint32_t mask);
bool		rtwx_rf_write(struct rtwx_softc* sc, uint8_t path, uint32_t addr,
				uint32_t mask, uint32_t data);
status_t	rtwx_phy_init_rf_reg(struct rtwx_softc* sc, uint8_t path);
status_t	rtwx_rf_readback(struct rtwx_softc* sc);
status_t	rtwx_rf_read_thermal(struct rtwx_softc* sc);

/* if_rtwx_rfk.c */
void		rtwx_rfk_dpk_init(struct rtwx_softc* sc);
status_t	rtwx_rfk_rck(struct rtwx_softc* sc);
status_t	rtwx_rfk_dack(struct rtwx_softc* sc);
status_t	rtwx_rfk_rx_dck(struct rtwx_softc* sc);
status_t	rtwx_rfk_iqk(struct rtwx_softc* sc);

/* if_rtwx_chan.c */
status_t	rtwx_set_channel(struct rtwx_softc* sc, const struct rtwx_chan* chan,
				uint32_t* _lck);
void		rtwx_bb_sethw(struct rtwx_softc* sc);
void		rtwx_bb_cfg_txrx_path(struct rtwx_softc* sc);
void		rtwx_power_trim(struct rtwx_softc* sc);

/* if_rtwx_txpwr.c */
status_t	rtwx_set_txpwr(struct rtwx_softc* sc, const struct rtwx_chan* chan);
void		rtwx_set_txpwr_ctrl(struct rtwx_softc* sc);
void		rtwx_init_txpwr_unit(struct rtwx_softc* sc);

/* if_rtwx_coex.c */
status_t	rtwx_coex_init(struct rtwx_softc* sc);
void		rtwx_coex_wl_off(struct rtwx_softc* sc);

/* if_rtwx_efuse.c */
status_t	rtwx_efuse_read_fw_secure(struct rtwx_softc* sc);
status_t	rtwx_parse_efuse_map(struct rtwx_softc* sc);
status_t	rtwx_parse_phycap_map(struct rtwx_softc* sc);


/*!	Busy-waits for short delays and sleeps for long ones, like fsleep(). */
static inline void
rtwx_delay(bigtime_t microseconds)
{
	if (microseconds < 1000)
		spin(microseconds);
	else
		snooze(microseconds);
}


#endif	/* _IF_RTWXVAR_H_ */
