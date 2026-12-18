/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef B43_TABLES_PHY_LCN40_H_
#define B43_TABLES_PHY_LCN40_H_

struct b43_wldev;

/* The TX filters' coefficients, in the order of their registers */
extern const u16 b43_lcn40tab_tx_filter_cck[2][16];
extern const u16 b43_lcn40tab_tx_filter_ofdm[2][16];
extern const u16 b43_lcn40tab_tx_filter_40mhz[3][16];
extern const u16 b43_lcn40tab_tx_filter_iqcal[16];
extern const u16 b43_lcn40tab_tx_filter_papd[16];
extern const u32 b43_lcn40tab_papd_samples_40mhz[16];

void b43_phy_lcn40_tables_init(struct b43_wldev *dev);
void b43_lcn40tab_load_sw_ctl(struct b43_wldev *dev);
void b43_lcn40tab_write_0x4e2(struct b43_wldev *dev);
u16 b43_lcn40tab_txpwr_lock(struct b43_wldev *dev);
void b43_lcn40tab_txpwr_unlock(struct b43_wldev *dev, u16 save);

#endif /* B43_TABLES_PHY_LCN40_H_ */
