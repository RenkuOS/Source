/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B43_RADIO_2065_H_
#define B43_RADIO_2065_H_

#include <linux/types.h>

struct b43_wldev;

/*
 * The RC calibration engine, as the 2069's (radio_2069.h) at 0x11: its
 * fields are those wl's three passes write on the HP 2230
 */
#define R2065_RCCAL_CFG			0x011
#define  R2065_RCCAL_CFG_START		0x0001
#define  R2065_RCCAL_CFG_INIT		0x0002	/* reads back clear */
#define  R2065_RCCAL_CFG_MODE		0x0018
#define R2065_RCCAL_KICK		0x012
#define  R2065_RCCAL_KICK_GO		0x0001
#define  R2065_RCCAL_KICK_NLOOP		0xff00
#define R2065_RCCAL_SEED		0x013
#define R2065_RCCAL_STAT		0x014
#define  R2065_RCCAL_STAT_DONE		0x0010
#define R2065_RCCAL_CODE		0x017

/* The PLL's divider, in Q20 */
#define R2065_PLL_HI			0x09a
#define R2065_PLL_LO			0x09b

/* One pass of the RC-cal engine, and what wl reads at its end */
struct r2065_rccal_pass {
	u8 mode, nloop;
	bool code, stat;
};

extern const struct r2065_rccal_pass r2065_rccal_passes[3];

/*
 * What the 2065's tune writes besides its dividers: the HP 2230's capture
 * tunes every channel, and no formula of the frequency is evident for these
 */
struct r2065_chantab_e {
	u8 channel;
	u16 freq;
	u8 r028;	/* 0x028 */
	u8 r05a;	/* 0x05a bits 8-10 */
	u8 r061;	/* 0x061 bits 0 and 2 */
	u8 r06b[2];	/* 0x06b bits 0-2, before and after the VCO calibration */
	u8 r088[2];	/* 0x088 bits 0-5, likewise */
	u8 r087;	/* 0x087 bits 4-8, after the VCO calibration */
	u16 p960, p963;	/* PHY 0x960 and 0x963 */
	u16 p6f2;	/* PHY 0x6f2 bits 0-10 */
};

const struct r2065_chantab_e *
r2065_get_chantab_e(struct b43_wldev *dev, u16 freq);

void r2065_upload_inittabs(struct b43_wldev *dev);

#endif /* B43_RADIO_2065_H_ */
