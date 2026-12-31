/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_KTIME_H
#define _LINUX_KTIME_H

#include <linux/types.h>
#include <linux/kernel.h>

ktime_t b43ac_ktime_get(void);

static inline ktime_t ktime_get(void) { return b43ac_ktime_get(); }
static inline ktime_t ktime_get_boottime(void) { return b43ac_ktime_get(); }
static inline u64 ktime_get_ns(void) { return (u64)b43ac_ktime_get(); }
static inline u64 ktime_get_boottime_ns(void) { return (u64)b43ac_ktime_get(); }
static inline s64 ktime_to_us(ktime_t kt) { return kt / 1000; }
static inline s64 ktime_to_ms(ktime_t kt) { return kt / 1000000; }
static inline s64 ktime_us_delta(ktime_t later, ktime_t earlier) { return (later - earlier) / 1000; }
static inline s64 ktime_ms_delta(ktime_t later, ktime_t earlier) { return (later - earlier) / 1000000; }
static inline ktime_t ktime_add_us(ktime_t kt, u64 usec) { return kt + (s64)(usec * 1000ULL); }
static inline ktime_t ktime_add_ms(ktime_t kt, u64 msec) { return kt + (s64)(msec * 1000000ULL); }
static inline bool ktime_after(ktime_t cmp1, ktime_t cmp2) { return cmp1 > cmp2; }
static inline bool ktime_before(ktime_t cmp1, ktime_t cmp2) { return cmp1 < cmp2; }
static inline int ktime_compare(ktime_t cmp1, ktime_t cmp2) { return (cmp1 > cmp2) - (cmp1 < cmp2); }

#endif /* _LINUX_KTIME_H */
