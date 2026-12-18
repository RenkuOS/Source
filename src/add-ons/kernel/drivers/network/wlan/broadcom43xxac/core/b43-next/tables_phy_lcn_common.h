/* SPDX-License-Identifier: GPL-2.0 */
#ifndef B43_TABLES_PHY_LCN_COMMON_H_
#define B43_TABLES_PHY_LCN_COMMON_H_

struct b43_wldev;

/* The table port of the LCN-PHY and the LCN40-PHY */
#define B43_LCNTAB_TYPEMASK		0xF0000000
#define B43_LCNTAB_8BIT			0x10000000
#define B43_LCNTAB_16BIT		0x20000000
#define B43_LCNTAB_32BIT		0x30000000
#define B43_LCNTAB8(table, offset)	(((table) << 10) | (offset) | B43_LCNTAB_8BIT)
#define B43_LCNTAB16(table, offset)	(((table) << 10) | (offset) | B43_LCNTAB_16BIT)
#define B43_LCNTAB32(table, offset)	(((table) << 10) | (offset) | B43_LCNTAB_32BIT)

#define B43_LCNTAB_TX_GAIN_SIZE		128

/* The static tables both load as they are */
extern const u16 b43_lcntab_0x00[108];
extern const u16 b43_lcntab_0x01[64];
extern const u16 b43_lcntab_0x17[154];
extern const u32 b43_lcntab_0x18[160];
extern const u16 b43_lcntab_sfo_cfg[14][2];
extern const u16 b43_lcntab_iqcal_loft_ladder[20];
extern const u16 b43_lcntab_iqcal_ir_ladder[20];
extern const u32 b43_lcntab_papd_samples[8];

u32 b43_lcntab_read(struct b43_wldev *dev, u32 offset);
void b43_lcntab_read_bulk(struct b43_wldev *dev, u32 offset,
			  unsigned int nr_elements, void *_data);
void b43_lcntab_read_log(struct b43_wldev *dev, u32 offset,
			 unsigned int nr_elements);
void b43_lcntab_write(struct b43_wldev *dev, u32 offset, u32 value);
void b43_lcntab_write_bulk(struct b43_wldev *dev, u32 offset,
			   unsigned int nr_elements, const void *_data);
void b43_lcntab_fill(struct b43_wldev *dev, u32 offset,
		     unsigned int nr_elements, u32 value);

#endif /* B43_TABLES_PHY_LCN_COMMON_H_ */
