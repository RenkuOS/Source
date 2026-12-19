/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B43_TABLES_PHY_LCN_H_
#define B43_TABLES_PHY_LCN_H_

#include "tables_phy_lcn_common.h"

void b43_phy_lcn_tables_init(struct b43_wldev *dev);
void b43_phy_lcn_tables_reload_tx_gain(struct b43_wldev *dev);
void b43_phy_lcn_tx_gain_entry0_rewrite(struct b43_wldev *dev);

#endif /* B43_TABLES_PHY_LCN_H_ */
