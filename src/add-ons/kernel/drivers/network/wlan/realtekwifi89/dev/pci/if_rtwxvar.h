/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _IF_RTWXVAR_H_
#define _IF_RTWXVAR_H_


#include "if_rtwx_reg.h"
#include "if_rtwx_hw.h"
#include "if_rtwx_phy.h"
#include "if_rtwx_rfk.h"


#define RTWX_LOG(format, args...)	printf("rtwx: " format "\n", ##args)

/*
 * How much of BAR 2 is mapped: the MAC registers up to the end of the CMAC
 * block (R_AX_CMAC_REG_END), then the BB registers and the direct RF
 * windows (RTW89_PHY_CR_BASE + 0xe000 and + 0xf000, rtw8852b.c:970). The
 * BAR is 1 MiB on the RTL8852BE.
 */
#define RTWX_MMIO_WINDOW			0x20000

/* Sizes of the 8852B efuse maps (rtw8852b.c:1022-1030) */
#define RTWX_EFUSE_SEC_CTRL_SIZE	4
#define RTWX_EFUSE_PHYSICAL_SIZE	1216
#define RTWX_EFUSE_LOGICAL_SIZE		2048
#define RTWX_EFUSE_DAV_PHYSICAL_SIZE	96
#define RTWX_EFUSE_DAV_LOGICAL_SIZE	16
#define RTWX_EFUSE_PHYCAP_ADDR		0x580
#define RTWX_EFUSE_PHYCAP_SIZE		128


/*
 * DMA rings of stage 1c. The 8852B uses TX channels ACH0-3, CH8, CH9 and
 * CH12 (the firmware command channel) and RX channels RXQ and RPQ. rtw89
 * gives every ring 256 descriptors (pci.c:3590-3830); the TX rings keep
 * that, the RX rings are cut to 32, as only firmware messages arrive
 * before net80211 is attached.
 */
#define RTWX_TXCH_NUM				7
#define RTWX_TXCH_CH12				6		// index of the FWCMD channel
#define RTWX_RXCH_NUM				2
#define RTWX_RXBD_NUM				32
#define RTWX_RX_BUF_STRIDE			11520	// RTW89_PCI_RX_BUF_SIZE, rounded up
#define RTWX_H2C_DESC_SIZE			24		// struct rtw89_txwd_body
#define RTWX_H2C_SLOT_SIZE			2080	// descriptor + 8 + 2020, rounded up
#define RTWX_DMA_DESC_SIZE			8		// struct rtw89_pci_{tx,rx}_bd_32

#define RTWX_ONES_REGS_MAX			16

struct rtwx_dma_mem {
	bus_dmamap_t		map;
	bus_dma_segment_t	segment;
	int					segments;
	void*				vaddr;
	bus_addr_t			paddr;
	bus_size_t			size;
};


struct rtwx_softc {
	device_t			sc_dev;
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
	struct rtwx_dma_mem	sc_rxbuf;		// RX buffers
	struct rtwx_dma_mem	sc_h2cbuf;		// one H2C buffer per CH12 descriptor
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
	char				sc_failstep[24];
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
void		rtwx_pci_rx_peek(struct rtwx_softc* sc);
void		rtwx_pci_power_wake(struct rtwx_softc* sc, bool up);
status_t	rtwx_pci_mac_post_init(struct rtwx_softc* sc);
status_t	rtwx_pci_deinit(struct rtwx_softc* sc);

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
status_t	rtwx_coex_init_wl_only(struct rtwx_softc* sc);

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
