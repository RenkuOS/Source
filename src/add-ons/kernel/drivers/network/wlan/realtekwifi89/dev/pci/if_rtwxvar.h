/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _IF_RTWXVAR_H_
#define _IF_RTWXVAR_H_


#include "if_rtwx_reg.h"


#define RTWX_LOG(format, args...)	printf("rtwx: " format "\n", ##args)

/*
 * How much of BAR 2 is mapped: the MAC registers up to the end of the CMAC
 * block (R_AX_CMAC_REG_END). The BAR is 1 MiB on the RTL8852BE.
 */
#define RTWX_MMIO_WINDOW			0x10000

/* Sizes of the 8852B efuse maps (rtw8852b.c:1022-1030) */
#define RTWX_EFUSE_SEC_CTRL_SIZE	4
#define RTWX_EFUSE_PHYSICAL_SIZE	1216
#define RTWX_EFUSE_LOGICAL_SIZE		2048
#define RTWX_EFUSE_DAV_PHYSICAL_SIZE	96
#define RTWX_EFUSE_DAV_LOGICAL_SIZE	16
#define RTWX_EFUSE_PHYCAP_ADDR		0x580
#define RTWX_EFUSE_PHYCAP_SIZE		128


/*!	What the probe reads from the efuse; the fields rtw89 keeps in
	struct rtw89_efuse that later stages need.
*/
struct rtwx_efuse {
	bool				valid;			// autoload done
	bool				power_k_valid;
	uint8_t				addr[6];
	uint8_t				rfe_type;
	uint8_t				xtal_cap;
};

struct rtwx_softc {
	device_t			sc_dev;
	area_id				sc_mmio_area;
	volatile uint8_t*	sc_mmio;
	bool				sc_gone;		// a register read 0xffffffff
	uint8_t				sc_cv;			// cut version, CHIP_CAV...
	uint8_t				sc_acv;			// cut version of the analog die
	struct rtwx_efuse	sc_efuse;
};


//	#pragma mark - register access


/*!	Notes a 32-bit read of all ones: the device has dropped off the bus.
	The sequences check sc_gone after every step and stop.
*/
static inline uint32_t
rtwx_check_gone(struct rtwx_softc* sc, uint32_t reg, uint32_t value)
{
	if (value == 0xffffffff && !sc->sc_gone) {
		RTWX_LOG("register 0x%04x reads 0xffffffff: the device is gone",
			reg);
		sc->sc_gone = true;
	}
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
