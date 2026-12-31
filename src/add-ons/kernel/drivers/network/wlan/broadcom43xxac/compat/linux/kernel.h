/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_KERNEL_H
#define _LINUX_KERNEL_H

#include <linux/types.h>
#include <linux/bits.h>
#include <linux/bug.h>
#include <linux/err.h>
#include <linux/math64.h>
#include <linux/string_choices.h>
#include <linux/spinlock.h>
#include <stdio.h>

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))

#define container_of(ptr, type, member) ({ \
	const typeof(((type *)0)->member) *__mptr = (ptr); \
	(type *)((char *)__mptr - offsetof(type, member)); \
})
#define container_of_const(ptr, type, member) container_of(ptr, type, member)

typedef struct { int event; } pm_message_t;
typedef int pci_power_t;

enum {
	DUMP_PREFIX_NONE = 0,
	DUMP_PREFIX_ADDRESS,
	DUMP_PREFIX_OFFSET,
};
static inline void print_hex_dump(const char *level, const char *prefix_str,
	int prefix_type, int rowsize, int groupsize, const void *buf, size_t len, bool ascii)
{
	(void)level; (void)prefix_str; (void)prefix_type; (void)rowsize;
	(void)groupsize; (void)buf; (void)len; (void)ascii;
}

#define min(x, y) ({ typeof(x) _x = (x); typeof(y) _y = (y); _x < _y ? _x : _y; })
#define max(x, y) ({ typeof(x) _x = (x); typeof(y) _y = (y); _x > _y ? _x : _y; })
#define min3(x, y, z) min(min(x, y), z)
#define max3(x, y, z) max(max(x, y), z)
#define min_t(type, x, y) ({ type _x = (x); type _y = (y); _x < _y ? _x : _y; })
#define max_t(type, x, y) ({ type _x = (x); type _y = (y); _x > _y ? _x : _y; })
#define clamp(val, lo, hi) min((typeof(val))max(val, lo), hi)
#define clamp_t(type, val, lo, hi) min_t(type, max_t(type, val, lo), hi)
#define clamp_val(val, lo, hi) clamp_t(typeof(val), val, lo, hi)
#define abs(x) ({ typeof(x) __x = (x); __x < 0 ? -__x : __x; })
#define swap(a, b) do { typeof(a) __tmp = (a); (a) = (b); (b) = __tmp; } while (0)

#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define DIV_ROUND_CLOSEST(x, divisor) ({ \
	typeof(x) __x = (x); \
	typeof(divisor) __d = (divisor); \
	(((typeof(x))-1) > 0 || ((typeof(divisor))-1) > 0 || (((__x) > 0) == ((__d) > 0))) ? \
		(((__x) + ((__d) / 2)) / (__d)) : \
		(((__x) - ((__d) / 2)) / (__d)); \
})
#define round_up(x, y)   ((((x) - 1) | ((typeof(x))(y) - 1)) + 1)
#define round_down(x, y) ((x) & ~((typeof(x))(y) - 1))
#define ALIGN(x, a)      (((x) + ((typeof(x))(a) - 1)) & ~((typeof(x))(a) - 1))
#define IS_ALIGNED(x, a) (((x) & ((typeof(x))(a) - 1)) == 0)
#define PTR_ALIGN(p, a)  ((typeof(p))ALIGN((unsigned long)(p), (a)))
#define roundup(x, y)    ((((x) + ((y) - 1)) / (y)) * (y))

#define lower_32_bits(n) ((u32)((n) & 0xffffffffUL))
#define upper_32_bits(n) ((u32)(((n) >> 16) >> 16))

#define PAGE_SHIFT 12
#define PAGE_SIZE  (1UL << PAGE_SHIFT)
#define PAGE_MASK  (~(PAGE_SIZE - 1))

#define USEC_PER_MSEC 1000L
#define MSEC_PER_SEC  1000L
#define USEC_PER_SEC  1000000L
#define NSEC_PER_USEC 1000L
#define NSEC_PER_MSEC 1000000L
#define NSEC_PER_SEC  1000000000L
#define HZ            1000

#define S8_MAX  ((s8)0x7f)
#define S8_MIN  ((s8)(-S8_MAX - 1))
#define U8_MAX  ((u8)0xff)
#define S16_MAX ((s16)0x7fff)
#define S16_MIN ((s16)(-S16_MAX - 1))
#define U16_MAX ((u16)0xffff)
#define S32_MAX ((s32)0x7fffffff)
#define S32_MIN ((s32)(-S32_MAX - 1))
#define U32_MAX ((u32)0xffffffffU)
#define S64_MAX ((s64)0x7fffffffffffffffLL)
#define U64_MAX ((u64)0xffffffffffffffffULL)

/* Printk levels */
#define KERN_EMERG   ""
#define KERN_ALERT   ""
#define KERN_CRIT    ""
#define KERN_ERR     ""
#define KERN_WARNING ""
#define KERN_NOTICE  ""
#define KERN_INFO    ""
#define KERN_DEBUG   ""
#define KERN_CONT    ""

int b43ac_printk(const char *fmt, ...) __printf(1, 2);
int b43ac_vprintk(const char *fmt, va_list args);

#ifndef pr_fmt
#define pr_fmt(fmt) fmt
#endif

#define printk(fmt, ...)        b43ac_printk(fmt, ##__VA_ARGS__)
#define pr_emerg(fmt, ...)      b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_alert(fmt, ...)      b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_crit(fmt, ...)       b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_err(fmt, ...)        b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn(fmt, ...)       b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warning(fmt, ...)    b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_notice(fmt, ...)     b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_info(fmt, ...)       b43ac_printk("b43ac: " pr_fmt(fmt), ##__VA_ARGS__)
#define pr_debug(fmt, ...)      do { } while (0)
#define pr_cont(fmt, ...)       b43ac_printk(fmt, ##__VA_ARGS__)

#define pr_err_once(fmt, ...)   do { static bool __o; if (!__o) { __o = true; pr_err(fmt, ##__VA_ARGS__); } } while (0)
#define pr_warn_once(fmt, ...)  do { static bool __o; if (!__o) { __o = true; pr_warn(fmt, ##__VA_ARGS__); } } while (0)
#define pr_info_once(fmt, ...)  do { static bool __o; if (!__o) { __o = true; pr_info(fmt, ##__VA_ARGS__); } } while (0)
#define pr_err_ratelimited(fmt, ...)  pr_err(fmt, ##__VA_ARGS__)
#define pr_warn_ratelimited(fmt, ...) pr_warn(fmt, ##__VA_ARGS__)
#define pr_info_ratelimited(fmt, ...) pr_info(fmt, ##__VA_ARGS__)

struct va_format {
	const char *fmt;
	va_list *va;
};

static inline int kstrtoint(const char *s, unsigned int base, int *res)
{
	long v = 0;
	int sign = 1;
	if (!s || !*s) return -EINVAL;
	if (*s == '-') { sign = -1; s++; }
	else if (*s == '+') s++;
	if (base == 0) base = 10;
	while (*s >= '0' && *s <= '9') { v = v * base + (*s - '0'); s++; }
	*res = (int)(v * sign);
	return 0;
}

static inline int scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int i;
	if (!size) return 0;
	va_start(ap, fmt);
	i = vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return (i >= (int)size) ? (int)(size - 1) : i;
}

static inline int sysfs_emit(char *buf, const char *fmt, ...)
{
	va_list ap;
	int i;
	va_start(ap, fmt);
	i = vsnprintf(buf, PAGE_SIZE, fmt, ap);
	va_end(ap);
	return i;
}

static inline ssize_t strscpy(char *dest, const char *src, size_t count)
{
	size_t len;
	if (!count) return -E2BIG;
	len = strlen(src);
	if (len >= count) {
		memcpy(dest, src, count - 1);
		dest[count - 1] = '\0';
		return -E2BIG;
	}
	memcpy(dest, src, len + 1);
	return (ssize_t)len;
}

static inline void sort(void *base, size_t num, size_t size,
	int (*cmp_func)(const void *, const void *),
	void (*swap_func)(void *, void *, int size))
{
	/* Simple insertion sort for small kernel arrays */
	u8 *arr = (u8 *)base;
	size_t i, j;
	u8 tmp[64];
	if (size > sizeof(tmp)) return;
	for (i = 1; i < num; i++) {
		memcpy(tmp, arr + i * size, size);
		j = i;
		while (j > 0 && cmp_func(arr + (j - 1) * size, tmp) > 0) {
			memcpy(arr + j * size, arr + (j - 1) * size, size);
			j--;
		}
		memcpy(arr + j * size, tmp, size);
	}
}

void get_random_bytes(void *buf, size_t nbytes);
u32 get_random_u32(void);
void b43ac_cond_resched(void);
#define cond_resched() b43ac_cond_resched()

static inline void might_sleep(void) {}
static inline void might_sleep_if(int cond) { (void)cond; }

/* RCU stubs (single-threaded / mutex-protected in our bridge) */
static inline void rcu_read_lock(void) {}
static inline void rcu_read_unlock(void) {}
static inline void synchronize_rcu(void) {}
#define rcu_dereference(p) (p)
#define rcu_dereference_protected(p, c) (p)
#define rcu_assign_pointer(p, v) do { (p) = (v); } while (0)
#define RCU_INIT_POINTER(p, v) do { (p) = (v); } while (0)

/* Jiffies */
unsigned long b43ac_jiffies(void);
#define jiffies b43ac_jiffies()
#define msecs_to_jiffies(m) ((unsigned long)(m))
#define secs_to_jiffies(s)  ((unsigned long)(s) * HZ)
#define usecs_to_jiffies(u) (((unsigned long)(u) + 999UL) / 1000UL)

static inline void local_bh_disable(void) {}
static inline void local_bh_enable(void) {}

static inline void *memchr_inv(const void *start, int c, size_t bytes)
{
	const u8 *p = (const u8 *)start;
	u8 val = (u8)c;
	size_t i;
	for (i = 0; i < bytes; i++) {
		if (p[i] != val)
			return (void *)(p + i);
	}
	return NULL;
}
#define jiffies_to_msecs(j) ((unsigned int)(j))
#define jiffies_to_usecs(j) ((unsigned int)((j) * 1000U))
#define time_after(a, b)      ((long)((b) - (a)) < 0)
#define time_before(a, b)     time_after(b, a)
#define time_after_eq(a, b)   ((long)((a) - (b)) >= 0)
#define time_before_eq(a, b)  time_after_eq(b, a)
#define time_is_before_jiffies(a) time_after(jiffies, a)
#define time_is_after_jiffies(a)  time_before(jiffies, a)
#define round_jiffies(j) (j)
#define round_jiffies_relative(j) (j)

static inline u8 get_order(unsigned long size)
{
	if (size <= PAGE_SIZE) return 0;
	return (u8)(fls64((size - 1) >> PAGE_SHIFT));
}

#define NUMA_NO_NODE (-1)

#define in_interrupt() 0
#define in_atomic()    0
#define irqs_disabled() 0

#endif /* _LINUX_KERNEL_H */
