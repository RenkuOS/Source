/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_RATELIMIT_H
#define _LINUX_RATELIMIT_H

#include <linux/kernel.h>
#include "b43ac_bridge.h"

#define RATELIMIT_MSG_ON_RELEASE BIT(0)

struct ratelimit_state {
	int interval;
	int burst;
	int printed;
	int missed;
	unsigned long begin;
	unsigned long flags;
};

static inline void ratelimit_state_init(struct ratelimit_state *rs, int interval, int burst)
{
	memset(rs, 0, sizeof(*rs));
	rs->interval = interval;
	rs->burst = burst;
}

static inline void ratelimit_set_flags(struct ratelimit_state *rs, unsigned long flags)
{
	rs->flags = flags;
}

static inline int __ratelimit(struct ratelimit_state *rs)
{
	if (!rs)
		return 1;
	return b43ac_ratelimit_check(jiffies, rs->interval, rs->burst,
		&rs->begin, &rs->printed, &rs->missed);
}

static inline int net_ratelimit(void) { return 1; }
static inline int printk_ratelimit(void) { return 1; }

#endif /* _LINUX_RATELIMIT_H */
