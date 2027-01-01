/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Internal shared context between linux_compat.c and mac80211_compat.c.
 */
#ifndef B43AC_INTERNAL_H_
#define B43AC_INTERNAL_H_

#include "b43ac_bridge.h"
#include <linux/pci.h>
#include <linux/interrupt.h>
#include <net/mac80211.h>

struct b43ac_hw_key_slot {
	bool valid;
	bool pairwise;
	union {
		struct ieee80211_key_conf conf;
		u8 raw[sizeof(struct ieee80211_key_conf) + 32];
	} u;
};

struct b43ac_pci_ctx {
	struct b43ac_pci_info info;
	struct pci_dev pdev;

	/* Registered threaded IRQ handler from b43-next */
	irq_handler_t irq_handler;
	irq_handler_t irq_thread_fn;
	void *irq_dev_id;
	int32_t irq_active;
	bool irq_stopping;

	/* Registered mac80211 hw & STA vif/sta state */
	struct ieee80211_hw *hw;
	bool hw_registered;
	bool started;

	struct ieee80211_vif *vif;
	struct ieee80211_sta *ap_sta;
	bool ap_sta_added;
	bool need_bss_restore;
	bool offchannel;
	bool chan_switching;
	unsigned int rx_filter;

	/* Hardware CCMP key slots (guarded by key_lock; copied per-skb on TX) */
	spinlock_t key_lock;
	struct b43ac_hw_key_slot ptk_slot;
	struct b43ac_hw_key_slot gtk_slots[4];

	/* Active TX A-MPDU TIDs bitmask */
	uint16_t ampdu_tx_mask;

	/* Atomic count of TX frames currently queued/in-flight in b43-next */
	int32_t tx_inflight;
	/* Atomic count of threads currently submitting a frame in b43ac_core_tx */
	int32_t tx_submitting;

	/* Deferred completion queue for ieee80211_free_txskb() (lock-inversion safe) */
	struct sk_buff_head tx_drop_queue;
	struct work_struct tx_drop_work;

	/* RX / beacon diagnostics (updated on RX path, read on bmiss) */
	uint64_t rx_total;
	uint64_t rx_bcn_all;
	uint64_t rx_bcn_bss;
	uint64_t rx_bcn_sib;
	uint64_t rx_bcn_fcs_drop;
	uint64_t rx_bcn_plcp_drop;
	uint64_t rx_other_err_drop;
	int64_t  last_bcn_us;
	int64_t  last_rx_us;
	int32_t  last_bcn_rssi;
	int32_t  last_rx_rssi;
};

void b43_get_rx_hw_diag(struct ieee80211_hw *hw, uint64_t *hw_rx_badfcs,
	uint64_t *drop_ftype, uint64_t *drop_dec, uint64_t *drop_amsdu,
	uint64_t *drop_underrun, uint64_t *drop_rate, uint8_t *hw_crs_low);

struct b43ac_pci_ctx *b43ac_find_pci_ctx_by_dev(struct device *dev);
struct b43ac_pci_ctx *b43ac_get_active_pci_ctx(void);
void b43ac_set_active_pci_ctx(struct b43ac_pci_ctx *ctx);

int  b43ac_wq_init(void);
void b43ac_wq_exit(void);
void b43ac_dma_pool_init(void);
void b43ac_dma_pool_exit(void);

extern struct pci_driver *g_b43ac_pci_driver;

#endif /* B43AC_INTERNAL_H_ */
