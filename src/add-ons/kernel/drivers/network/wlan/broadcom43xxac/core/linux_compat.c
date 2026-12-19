/* SPDX-License-Identifier: MIT */
/*
 * Copyright 2026, Haiku b43ac port.
 * Linux kernel compatibility runtime for bcma-next and b43-next on Haiku.
 */

#include "b43ac_internal.h"
#include "haiku_os_shim.h"

#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/completion.h>
#include <linux/workqueue.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/device.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/skbuff.h>
#include <linux/cordic.h>
#include <linux/firmware.h>

#include "b43-next/b43.h"
#include "b43-next/pio.h"
#include "b43-next/sysfs.h"
#include "b43-next/radar_ac.h"

/* =========================================================================
 * Logging (with %pV struct va_format and %pM MAC address support)
 * ========================================================================= */

static void format_linux_printk(char *out, size_t out_size, const char *fmt, va_list ap)
{
	size_t pos = 0;
	const char *p = fmt;

	while (*p && pos + 1 < out_size) {
		if (p[0] == '%' && p[1] == 'p' && p[2] == 'V') {
			struct va_format *vaf = va_arg(ap, struct va_format *);
			if (vaf && vaf->fmt && vaf->va) {
				va_list copy;
				va_copy(copy, *vaf->va);
				char sub[384];
				format_linux_printk(sub, sizeof(sub), vaf->fmt, copy);
				va_end(copy);
				size_t len = strlen(sub);
				if (len > out_size - 1 - pos)
					len = out_size - 1 - pos;
				memcpy(out + pos, sub, len);
				pos += len;
			}
			p += 3;
			continue;
		}
		if (p[0] == '%' && p[1] == '*' && p[2] == 'p' && p[3] == 'h') {
			int len = va_arg(ap, int);
			const u8 *buf = va_arg(ap, const u8 *);
			char sep = ' ';
			p += 4;
			if (*p == 'C') {
				sep = ':';
				p++;
			} else if (*p == 'D') {
				sep = '-';
				p++;
			} else if (*p == 'N') {
				sep = '\0';
				p++;
			}
			if (buf && len > 0) {
				if (len > 64)
					len = 64;
				for (int i = 0; i < len && pos + 1 < out_size; i++) {
					int n;
					if (i > 0 && sep != '\0')
						n = snprintf(out + pos, out_size - pos, "%c%02x", sep, buf[i]);
					else
						n = snprintf(out + pos, out_size - pos, "%02x", buf[i]);
					if (n > 0)
						pos += ((size_t)n < out_size - pos) ? (size_t)n : (out_size - 1 - pos);
				}
			} else {
				int n = snprintf(out + pos, out_size - pos, "(null)");
				if (n > 0)
					pos += ((size_t)n < out_size - pos) ? (size_t)n : (out_size - 1 - pos);
			}
			continue;
		}
		if (p[0] == '%' && p[1] == 'p' && p[2] == 'M') {
			const u8 *mac = va_arg(ap, const u8 *);
			int n;
			if (mac) {
				n = snprintf(out + pos, out_size - pos,
					"%02x:%02x:%02x:%02x:%02x:%02x",
					mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
			} else {
				n = snprintf(out + pos, out_size - pos, "(null)");
			}
			if (n > 0)
				pos += ((size_t)n < out_size - pos) ? (size_t)n : (out_size - 1 - pos);
			p += 3;
			continue;
		}
		if (p[0] == '%' && p[1] == '%') {
			out[pos++] = '%';
			p += 2;
			continue;
		}
		if (p[0] == '%') {
			/* Copy one standard printf format specifier and expand any '*' args */
			char spec[48];
			size_t si = 0;
			spec[si++] = *p++;
			while (*p && si < sizeof(spec) - 2 &&
			       strchr("diuoxXfFeEgGaAcspn", *p) == NULL) {
				if (*p == '*') {
					int star = va_arg(ap, int);
					int wn = snprintf(spec + si, sizeof(spec) - 1 - si, "%d", star);
					if (wn > 0 && si + (size_t)wn < sizeof(spec) - 1)
						si += (size_t)wn;
					p++;
				} else {
					spec[si++] = *p++;
				}
			}
			if (*p)
				spec[si++] = *p++;
			spec[si] = '\0';

			char conv = spec[si - 1];
			int is_long = (strstr(spec, "ll") != NULL) ? 2 :
			              (strchr(spec, 'l') != NULL || strchr(spec, 'z') != NULL) ? 1 : 0;
			int n = 0;
			switch (conv) {
			case 'd': case 'i':
				if (is_long == 2) n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, long long));
				else if (is_long == 1) n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, long));
				else n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, int));
				break;
			case 'u': case 'o': case 'x': case 'X':
				if (is_long == 2) n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, unsigned long long));
				else if (is_long == 1) n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, unsigned long));
				else n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, unsigned int));
				break;
			case 'c':
				n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, int));
				break;
			case 's': {
				const char *s = va_arg(ap, const char *);
				n = snprintf(out + pos, out_size - pos, spec, s ? s : "(null)");
				break;
			}
			case 'p':
				n = snprintf(out + pos, out_size - pos, spec, va_arg(ap, void *));
				break;
			default:
				break;
			}
			if (n > 0)
				pos += ((size_t)n < out_size - pos) ? (size_t)n : (out_size - 1 - pos);
			continue;
		}
		out[pos++] = *p++;
	}
	out[pos] = '\0';
}

int b43ac_vprintk(const char *fmt, va_list args)
{
	char buf[512];
	va_list copy;
	va_copy(copy, args);
	format_linux_printk(buf, sizeof(buf), fmt, copy);
	va_end(copy);
	haiku_dprintf("%s", buf);
	return (int)strlen(buf);
}

int b43ac_printk(const char *fmt, ...)
{
	va_list ap;
	int ret;
	va_start(ap, fmt);
	ret = b43ac_vprintk(fmt, ap);
	va_end(ap);
	return ret;
}

void b43ac_log(const char *level, const char *fmt, ...)
{
	va_list ap;
	char buf[512];
	va_start(ap, fmt);
	format_linux_printk(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	haiku_dprintf("b43ac[%s]: %s", level, buf);
}

void b43ac_panic(const char *fmt, ...)
{
	va_list ap;
	char buf[256];
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	haiku_panic(buf);
}

/* =========================================================================
 * Time, Delays, PRNG
 * ========================================================================= */

void b43ac_udelay(unsigned long usecs)
{
	haiku_spin_us(usecs);
}

void b43ac_msleep(unsigned int msecs)
{
	haiku_snooze_us((int64_t)msecs * 1000LL);
}

void b43ac_usleep_range(unsigned long min_us, unsigned long max_us)
{
	(void)max_us;
	if (min_us < 20)
		haiku_spin_us(min_us);
	else
		haiku_snooze_us((int64_t)min_us);
}

ktime_t b43ac_ktime_get(void)
{
	return (ktime_t)(haiku_system_time_us() * 1000LL);
}

unsigned long b43ac_jiffies(void)
{
	return (unsigned long)(haiku_system_time_us() / 1000LL);
}

void b43ac_cond_resched(void)
{
	haiku_snooze_us(0);
}

static u64 g_prng_state = 0x9e3779b97f4a7c15ULL;

u32 get_random_u32(void)
{
	u64 x = g_prng_state ^ (u64)haiku_system_time_us();
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	g_prng_state = x;
	return (u32)((x * 0x2545F4914F6CDD1DULL) >> 32);
}

void get_random_bytes(void *buf, size_t nbytes)
{
	u8 *p = (u8 *)buf;
	while (nbytes > 0) {
		u32 r = get_random_u32();
		size_t n = nbytes < 4 ? nbytes : 4;
		memcpy(p, &r, n);
		p += n;
		nbytes -= n;
	}
}

/* =========================================================================
 * Slab Memory Allocation & devres
 * ========================================================================= */

void *kmalloc(size_t size, gfp_t flags)
{
	bool atomic = (flags & GFP_ATOMIC) != 0;
	if (flags & __GFP_ZERO)
		return haiku_calloc_flags(1, size ? size : 1, atomic);
	return haiku_malloc_flags(size ? size : 1, atomic);
}

void *kzalloc(size_t size, gfp_t flags)
{
	return haiku_calloc_flags(1, size ? size : 1, (flags & GFP_ATOMIC) != 0);
}

void *kcalloc(size_t n, size_t size, gfp_t flags)
{
	return haiku_calloc_flags(n ? n : 1, size ? size : 1,
		(flags & GFP_ATOMIC) != 0);
}

void *kmalloc_array(size_t n, size_t size, gfp_t flags)
{
	if (size != 0 && n > ((size_t)-1) / size)
		return NULL;
	return kmalloc(n * size, flags);
}

void *krealloc(const void *p, size_t new_size, gfp_t flags)
{
	return haiku_realloc_flags((void *)p, new_size, (flags & GFP_ATOMIC) != 0);
}

void *kmemdup(const void *src, size_t len, gfp_t gfp)
{
	void *p = kmalloc(len, gfp);
	if (p)
		memcpy(p, src, len);
	return p;
}

void kfree(const void *p)
{
	if (p)
		haiku_free((void *)p);
}

void kvfree(const void *p)
{
	kfree(p);
}

struct devres_node {
	struct list_head entry;
	u8 data[] __aligned(16);
};

void *devm_kmalloc(struct device *dev, size_t size, gfp_t gfp)
{
	struct devres_node *node = kmalloc(sizeof(*node) + size, gfp);
	if (!node)
		return NULL;
	if (dev) {
		if (!dev->devres_head.next)
			INIT_LIST_HEAD(&dev->devres_head);
		list_add_tail(&node->entry, &dev->devres_head);
	}
	return node->data;
}

void *devm_kzalloc(struct device *dev, size_t size, gfp_t gfp)
{
	return devm_kmalloc(dev, size, gfp | __GFP_ZERO);
}

void b43ac_devres_release_all(struct device *dev)
{
	struct devres_node *node, *tmp;
	if (!dev || !dev->devres_head.next)
		return;
	list_for_each_entry_safe(node, tmp, &dev->devres_head, entry) {
		list_del(&node->entry);
		kfree(node);
	}
}

/* =========================================================================
 * Spinlocks, Mutexes, Completions
 * ========================================================================= */

static inline void b43ac_spin_lock_raw(spinlock_t *lock)
{
	while (__atomic_exchange_n(&lock->lock, 1, __ATOMIC_ACQUIRE) != 0) {
		while (__atomic_load_n(&lock->lock, __ATOMIC_RELAXED) != 0)
			__asm__ __volatile__("pause" ::: "memory");
	}
}

static inline void b43ac_spin_unlock_raw(spinlock_t *lock)
{
	__atomic_store_n(&lock->lock, 0, __ATOMIC_RELEASE);
}

void b43ac_spin_lock(spinlock_t *lock)
{
	unsigned long flags = haiku_disable_interrupts();
	b43ac_spin_lock_raw(lock);
	lock->irq_flags = flags;
}

void b43ac_spin_unlock(spinlock_t *lock)
{
	unsigned long flags = lock->irq_flags;
	b43ac_spin_unlock_raw(lock);
	haiku_restore_interrupts(flags);
}

unsigned long b43ac_spin_lock_irqsave(spinlock_t *lock)
{
	unsigned long flags = haiku_disable_interrupts();
	b43ac_spin_lock_raw(lock);
	return flags;
}

void b43ac_spin_unlock_irqrestore(spinlock_t *lock, unsigned long flags)
{
	b43ac_spin_unlock_raw(lock);
	haiku_restore_interrupts(flags);
}

void b43ac_spin_lock_irq(spinlock_t *lock)
{
	b43ac_spin_lock(lock);
}

void b43ac_spin_unlock_irq(spinlock_t *lock)
{
	b43ac_spin_unlock(lock);
}

struct b43ac_mutex_impl {
	int32_t sem;
	volatile int32_t locked;
};

static spinlock_t g_mutex_init_lock = __SPIN_LOCK_UNLOCKED(g_mutex_init_lock);

static struct b43ac_mutex_impl *ensure_mutex_impl(struct mutex *m)
{
	if (likely(__atomic_load_n(&m->init_state, __ATOMIC_ACQUIRE) == 2))
		return (struct b43ac_mutex_impl *)m->impl;

	/* Allocate outside spinlock: kzalloc and create_sem may acquire mutexes. */
	struct b43ac_mutex_impl *candidate = kzalloc(sizeof(*candidate), GFP_KERNEL);
	if (candidate == NULL) {
		haiku_dprintf("b43ac: ensure_mutex_impl(%p): kzalloc failed\n", m);
		return NULL;
	}
	candidate->sem = haiku_create_sem(1, "b43ac_mtx");
	if (candidate->sem < 0) {
		haiku_dprintf("b43ac: ensure_mutex_impl(%p): create_sem failed (%d)\n",
			m, (int)candidate->sem);
		kfree(candidate);
		return NULL;
	}
	candidate->locked = 0;

	unsigned long flags;
	bool won = false;
	spin_lock_irqsave(&g_mutex_init_lock, flags);
	if (m->init_state == 0) {
		m->impl = candidate;
		__atomic_store_n(&m->init_state, 2, __ATOMIC_RELEASE);
		won = true;
	}
	spin_unlock_irqrestore(&g_mutex_init_lock, flags);

	if (!won) {
		haiku_delete_sem(candidate->sem);
		kfree(candidate);
	}
	return (struct b43ac_mutex_impl *)m->impl;
}

void b43ac_mutex_init(struct mutex *m)
{
	m->impl = NULL;
	m->init_state = 0;
	ensure_mutex_impl(m);
}

void b43ac_mutex_destroy(struct mutex *m)
{
	if (m->init_state == 2 && m->impl) {
		struct b43ac_mutex_impl *impl = (struct b43ac_mutex_impl *)m->impl;
		haiku_delete_sem(impl->sem);
		kfree(impl);
		m->impl = NULL;
		m->init_state = 0;
	}
}

void b43ac_mutex_lock(struct mutex *m)
{
	struct b43ac_mutex_impl *impl = ensure_mutex_impl(m);
	if (impl == NULL) {
		haiku_dprintf("b43ac: CRITICAL: mutex_lock(%p) failed: no mutex impl!\n", m);
		return;
	}
	haiku_acquire_sem(impl->sem);
	__atomic_store_n(&impl->locked, 1, __ATOMIC_RELEASE);
}

void b43ac_mutex_unlock(struct mutex *m)
{
	struct b43ac_mutex_impl *impl = ensure_mutex_impl(m);
	if (impl == NULL) {
		haiku_dprintf("b43ac: CRITICAL: mutex_unlock(%p) failed: no mutex impl!\n", m);
		return;
	}
	__atomic_store_n(&impl->locked, 0, __ATOMIC_RELEASE);
	haiku_release_sem(impl->sem);
}

int b43ac_mutex_trylock(struct mutex *m)
{
	struct b43ac_mutex_impl *impl = ensure_mutex_impl(m);
	if (impl == NULL) {
		haiku_dprintf("b43ac: CRITICAL: mutex_trylock(%p) failed: no mutex impl!\n", m);
		return 0;
	}
	if (haiku_acquire_sem_nowait(impl->sem) == 0) {
		__atomic_store_n(&impl->locked, 1, __ATOMIC_RELEASE);
		return 1;
	}
	return 0;
}

bool b43ac_mutex_is_locked(struct mutex *m)
{
	if (m->init_state != 2 || !m->impl)
		return false;
	struct b43ac_mutex_impl *impl = (struct b43ac_mutex_impl *)m->impl;
	return __atomic_load_n(&impl->locked, __ATOMIC_ACQUIRE) != 0;
}

struct b43ac_comp_impl {
	int32_t sem;
};

static struct b43ac_comp_impl *ensure_comp(struct completion *x)
{
	struct b43ac_comp_impl *c =
		(struct b43ac_comp_impl *)__atomic_load_n(&x->sem, __ATOMIC_ACQUIRE);
	if (likely(c != NULL))
		return c;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (c == NULL)
		return NULL;
	c->sem = haiku_create_sem(0, "b43ac_comp");
	if (c->sem < 0) {
		kfree(c);
		return NULL;
	}

	void *expected = NULL;
	if (!__atomic_compare_exchange_n(&x->sem, &expected, c, false,
			__ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		haiku_delete_sem(c->sem);
		kfree(c);
		return (struct b43ac_comp_impl *)expected;
	}
	return c;
}

void init_completion(struct completion *x)
{
	x->done = 0;
	x->sem = NULL;
	ensure_comp(x);
}

void reinit_completion(struct completion *x)
{
	struct b43ac_comp_impl *c = ensure_comp(x);
	__atomic_store_n(&x->done, 0, __ATOMIC_RELEASE);
	if (c == NULL)
		return;
	while (haiku_acquire_sem_nowait(c->sem) == 0)
		;
}

void complete(struct completion *x)
{
	struct b43ac_comp_impl *c = ensure_comp(x);
	__atomic_store_n(&x->done, 1, __ATOMIC_RELEASE);
	if (c != NULL)
		haiku_release_sem_noresched(c->sem);
}

void complete_all(struct completion *x)
{
	struct b43ac_comp_impl *c = ensure_comp(x);
	__atomic_store_n(&x->done, 2, __ATOMIC_RELEASE);
	if (c != NULL)
		haiku_release_sem_noresched(c->sem);
}

void wait_for_completion(struct completion *x)
{
	struct b43ac_comp_impl *c = ensure_comp(x);
	if (c == NULL) {
		haiku_dprintf("b43ac: wait_for_completion(%p) failed: no completion sem\n", x);
		return;
	}
	bool waited = false;
	int32_t done;
	while ((done = __atomic_load_n(&x->done, __ATOMIC_ACQUIRE)) == 0) {
		if (haiku_acquire_sem(c->sem) != 0)
			break;
		waited = true;
	}
	if (waited && done == 2)
		haiku_release_sem_noresched(c->sem);
}

unsigned long wait_for_completion_timeout(struct completion *x, unsigned long timeout_jiffies)
{
	struct b43ac_comp_impl *c = ensure_comp(x);
	if (c == NULL) {
		haiku_dprintf("b43ac: wait_for_completion_timeout(%p) failed: no completion sem\n", x);
		return 0;
	}
	int64_t end_us = haiku_system_time_us() + (int64_t)timeout_jiffies * 1000LL;
	bool waited = false;
	int32_t done;
	while ((done = __atomic_load_n(&x->done, __ATOMIC_ACQUIRE)) == 0) {
		int64_t rem = end_us - haiku_system_time_us();
		if (rem <= 0)
			return 0;
		haiku_acquire_sem_timeout(c->sem, rem);
		waited = true;
	}
	if (waited && done == 2)
		haiku_release_sem_noresched(c->sem);
	int64_t rem = end_us - haiku_system_time_us();
	return rem > 0 ? (unsigned long)(rem / 1000LL) : 1;
}

/* =========================================================================
 * Workqueue Thread (immediate + delayed_work)
 * ========================================================================= */

static struct workqueue_struct g_system_wq_obj;
struct workqueue_struct *system_wq = &g_system_wq_obj;

static spinlock_t g_wq_lock = __SPIN_LOCK_UNLOCKED(g_wq_lock);
static LIST_HEAD(g_wq_pending);
static LIST_HEAD(g_wq_delayed);
static int32_t g_wq_sem = -1;
static int32_t g_wq_tid = -1;
static volatile int32_t g_wq_stop = 0;
static struct work_struct *volatile g_wq_current = NULL;

static int32_t b43ac_wq_thread(void *arg)
{
	(void)arg;
	while (!__atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE)) {
		struct work_struct *work = NULL;
		int64_t now = haiku_system_time_us();
		int64_t next_due = 0;
		unsigned long flags;

		spin_lock_irqsave(&g_wq_lock, flags);

		/* Move expired delayed works onto the immediate pending list */
		struct delayed_work *dw, *dtmp;
		list_for_each_entry_safe(dw, dtmp, &g_wq_delayed, timer_entry) {
			if (dw->due_us <= now) {
				list_del_init(&dw->timer_entry);
				dw->scheduled = 0;
				if (!dw->work.pending) {
					dw->work.pending = 1;
					list_add_tail(&dw->work.entry, &g_wq_pending);
				}
			} else if (next_due == 0 || dw->due_us < next_due) {
				next_due = dw->due_us;
			}
		}

		if (!list_empty(&g_wq_pending)) {
			work = list_first_entry(&g_wq_pending, struct work_struct, entry);
			list_del_init(&work->entry);
			work->pending = 0;
			work->running = 1;
			g_wq_current = work;
		}
		spin_unlock_irqrestore(&g_wq_lock, flags);

		if (work) {
			if (work->func)
				work->func(work);
			spin_lock_irqsave(&g_wq_lock, flags);
			work->running = 0;
			g_wq_current = NULL;
			spin_unlock_irqrestore(&g_wq_lock, flags);
			continue;
		}

		if (next_due > 0) {
			int64_t wait_us = next_due - haiku_system_time_us();
			if (wait_us > 0)
				haiku_acquire_sem_timeout(g_wq_sem, wait_us);
		} else {
			haiku_acquire_sem_timeout(g_wq_sem, 100000LL);
		}
	}
	return 0;
}

int b43ac_wq_init(void)
{
	if (g_wq_tid >= 0)
		return 0;
	g_wq_stop = 0;
	g_wq_sem = haiku_create_sem(0, "b43ac_wq");
	if (g_wq_sem < 0)
		return -ENOMEM;
	g_wq_tid = haiku_spawn_thread(b43ac_wq_thread, "b43ac_wq", NULL);
	if (g_wq_tid < 0) {
		haiku_delete_sem(g_wq_sem);
		g_wq_sem = -1;
		return -ENOMEM;
	}
	return 0;
}

void b43ac_wq_exit(void)
{
	if (g_wq_tid < 0)
		return;
	__atomic_store_n(&g_wq_stop, 1, __ATOMIC_RELEASE);
	haiku_release_sem(g_wq_sem);
	haiku_wait_thread(g_wq_tid);
	g_wq_tid = -1;
	haiku_delete_sem(g_wq_sem);
	g_wq_sem = -1;
}

bool queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
	unsigned long flags;
	bool queued = false;
	(void)wq;

	spin_lock_irqsave(&g_wq_lock, flags);
	if (!work->pending && work->cancelling == 0) {
		work->pending = 1;
		list_add_tail(&work->entry, &g_wq_pending);
		queued = true;
	}
	spin_unlock_irqrestore(&g_wq_lock, flags);

	if (queued && g_wq_sem >= 0)
		haiku_release_sem_noresched(g_wq_sem);
	return queued;
}

bool schedule_work(struct work_struct *work)
{
	return queue_work(system_wq, work);
}

bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dwork,
	unsigned long delay_jiffies)
{
	unsigned long flags;
	(void)wq;

	if (delay_jiffies == 0)
		return queue_work(wq, &dwork->work);

	spin_lock_irqsave(&g_wq_lock, flags);
	if (dwork->scheduled || dwork->work.pending || dwork->work.cancelling != 0) {
		spin_unlock_irqrestore(&g_wq_lock, flags);
		return false;
	}
	dwork->due_us = haiku_system_time_us() + (int64_t)delay_jiffies * 1000LL;
	dwork->scheduled = 1;
	list_add_tail(&dwork->timer_entry, &g_wq_delayed);
	spin_unlock_irqrestore(&g_wq_lock, flags);

	if (g_wq_sem >= 0)
		haiku_release_sem_noresched(g_wq_sem);
	return true;
}

bool schedule_delayed_work(struct delayed_work *dwork, unsigned long delay_jiffies)
{
	return queue_delayed_work(system_wq, dwork, delay_jiffies);
}

bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dwork,
	unsigned long delay_jiffies)
{
	cancel_delayed_work(dwork);
	return queue_delayed_work(wq, dwork, delay_jiffies);
}

bool cancel_work_sync(struct work_struct *work)
{
	unsigned long flags;
	bool was_pending = false;

	spin_lock_irqsave(&g_wq_lock, flags);
	work->cancelling++;
	if (work->pending) {
		list_del_init(&work->entry);
		work->pending = 0;
		was_pending = true;
	}
	spin_unlock_irqrestore(&g_wq_lock, flags);

	while (__atomic_load_n(&work->running, __ATOMIC_ACQUIRE))
		haiku_snooze_us(1000);

	spin_lock_irqsave(&g_wq_lock, flags);
	work->cancelling--;
	spin_unlock_irqrestore(&g_wq_lock, flags);
	return was_pending;
}

bool cancel_delayed_work(struct delayed_work *dwork)
{
	unsigned long flags;
	bool cancelled = false;

	spin_lock_irqsave(&g_wq_lock, flags);
	if (dwork->scheduled) {
		list_del_init(&dwork->timer_entry);
		dwork->scheduled = 0;
		cancelled = true;
	}
	if (dwork->work.pending) {
		list_del_init(&dwork->work.entry);
		dwork->work.pending = 0;
		cancelled = true;
	}
	spin_unlock_irqrestore(&g_wq_lock, flags);
	return cancelled;
}

bool cancel_delayed_work_sync(struct delayed_work *dwork)
{
	unsigned long flags;
	bool cancelled = false;

	spin_lock_irqsave(&g_wq_lock, flags);
	dwork->work.cancelling++;
	if (dwork->scheduled) {
		list_del_init(&dwork->timer_entry);
		dwork->scheduled = 0;
		cancelled = true;
	}
	if (dwork->work.pending) {
		list_del_init(&dwork->work.entry);
		dwork->work.pending = 0;
		cancelled = true;
	}
	spin_unlock_irqrestore(&g_wq_lock, flags);

	while (__atomic_load_n(&dwork->work.running, __ATOMIC_ACQUIRE))
		haiku_snooze_us(1000);

	spin_lock_irqsave(&g_wq_lock, flags);
	dwork->work.cancelling--;
	spin_unlock_irqrestore(&g_wq_lock, flags);
	return cancelled;
}

void flush_work(struct work_struct *work)
{
	while (__atomic_load_n(&work->pending, __ATOMIC_ACQUIRE) ||
	       __atomic_load_n(&work->running, __ATOMIC_ACQUIRE)) {
		haiku_snooze_us(1000);
	}
}

void flush_scheduled_work(void)
{
	for (;;) {
		unsigned long flags;
		bool busy;
		spin_lock_irqsave(&g_wq_lock, flags);
		busy = !list_empty(&g_wq_pending) || (g_wq_current != NULL);
		spin_unlock_irqrestore(&g_wq_lock, flags);
		if (!busy)
			break;
		haiku_snooze_us(1000);
	}
}

/* =========================================================================
 * Pre-allocated Physically Contiguous DMA/SKB Buffer Pool
 * Avoids per-packet create_area()/delete_area() and get_memory_map() locks.
 * ========================================================================= */

#define B43AC_RXPOOL_CHUNKS        48
#define B43AC_RXPOOL_SLOTS_PER_CHK 10
#define B43AC_RXPOOL_SLOT_SIZE     12288   /* 3 x 4KB pages, fits 8KB AC-PHY RX + pad */
#define B43AC_RXPOOL_TOTAL_SLOTS   (B43AC_RXPOOL_CHUNKS * B43AC_RXPOOL_SLOTS_PER_CHK)

#define B43AC_TXPOOL_CHUNKS        32
#define B43AC_TXPOOL_SLOTS_PER_CHK 16
#define B43AC_TXPOOL_SLOT_SIZE     2048    /* Fits 1536B MPDU + headroom, never crosses 4KB */
#define B43AC_TXPOOL_TOTAL_SLOTS   (B43AC_TXPOOL_CHUNKS * B43AC_TXPOOL_SLOTS_PER_CHK)
#define B43AC_TXPOOL_SLOT_BASE     B43AC_RXPOOL_TOTAL_SLOTS

struct b43ac_pool_chunk {
	int32_t area;
	u8 *virt;
	u64 phys;
};

struct b43ac_dma_pool {
	spinlock_t lock;
	struct b43ac_pool_chunk *chunks;
	int16_t *free_stack;
	int max_chunks;
	int slots_per_chunk;
	size_t slot_size;
	size_t chunk_size;
	int total_slots;
	int slot_base;
	int num_chunks;
	int free_top;
	bool inited;
};

static struct b43ac_pool_chunk g_rx_chunks[B43AC_RXPOOL_CHUNKS];
static int16_t g_rx_free_stack[B43AC_RXPOOL_TOTAL_SLOTS];
static struct b43ac_dma_pool g_rx_pool = {
	.lock = __SPIN_LOCK_UNLOCKED(g_rx_pool.lock),
	.chunks = g_rx_chunks,
	.free_stack = g_rx_free_stack,
	.max_chunks = B43AC_RXPOOL_CHUNKS,
	.slots_per_chunk = B43AC_RXPOOL_SLOTS_PER_CHK,
	.slot_size = B43AC_RXPOOL_SLOT_SIZE,
	.chunk_size = B43AC_RXPOOL_SLOTS_PER_CHK * B43AC_RXPOOL_SLOT_SIZE,
	.total_slots = B43AC_RXPOOL_TOTAL_SLOTS,
	.slot_base = 0,
};

static struct b43ac_pool_chunk g_tx_chunks[B43AC_TXPOOL_CHUNKS];
static int16_t g_tx_free_stack[B43AC_TXPOOL_TOTAL_SLOTS];
static struct b43ac_dma_pool g_tx_pool = {
	.lock = __SPIN_LOCK_UNLOCKED(g_tx_pool.lock),
	.chunks = g_tx_chunks,
	.free_stack = g_tx_free_stack,
	.max_chunks = B43AC_TXPOOL_CHUNKS,
	.slots_per_chunk = B43AC_TXPOOL_SLOTS_PER_CHK,
	.slot_size = B43AC_TXPOOL_SLOT_SIZE,
	.chunk_size = B43AC_TXPOOL_SLOTS_PER_CHK * B43AC_TXPOOL_SLOT_SIZE,
	.total_slots = B43AC_TXPOOL_TOTAL_SLOTS,
	.slot_base = B43AC_TXPOOL_SLOT_BASE,
};

static void b43ac_pool_init_one(struct b43ac_dma_pool *pool, const char *name)
{
	int c, s;
	if (pool->inited)
		return;

	pool->free_top = 0;
	pool->num_chunks = 0;
	for (c = 0; c < pool->max_chunks; c++) {
		void *virt = NULL;
		uint64_t phys = 0;
		/* Try 32-bit contiguous first so every DMA mask (32/64-bit) works zero-bounce */
		int32_t area = haiku_create_dma_area(name, pool->chunk_size,
			true, &virt, &phys);
		if (area < 0)
			area = haiku_create_dma_area(name, pool->chunk_size,
				false, &virt, &phys);
		if (area < 0)
			break;
		pool->chunks[c].area = area;
		pool->chunks[c].virt = (u8 *)virt;
		pool->chunks[c].phys = phys;
		for (s = 0; s < pool->slots_per_chunk; s++)
			pool->free_stack[pool->free_top++] =
				(int16_t)(c * pool->slots_per_chunk + s);
		pool->num_chunks++;
	}
	pool->inited = true;
}

static void b43ac_pool_exit_one(struct b43ac_dma_pool *pool)
{
	unsigned long flags;
	int c, nchunks;
	int32_t areas[B43AC_RXPOOL_CHUNKS];

	spin_lock_irqsave(&pool->lock, flags);
	if (!pool->inited) {
		spin_unlock_irqrestore(&pool->lock, flags);
		return;
	}
	pool->inited = false;
	nchunks = pool->num_chunks;
	pool->num_chunks = 0;
	pool->free_top = 0;
	for (c = 0; c < nchunks && c < B43AC_RXPOOL_CHUNKS; c++) {
		areas[c] = pool->chunks[c].area;
		pool->chunks[c].area = -1;
		pool->chunks[c].virt = NULL;
		pool->chunks[c].phys = 0;
	}
	spin_unlock_irqrestore(&pool->lock, flags);

	for (c = 0; c < nchunks && c < B43AC_RXPOOL_CHUNKS; c++)
		haiku_delete_dma_area(areas[c]);
}

void b43ac_dma_pool_init(void)
{
	b43ac_pool_init_one(&g_rx_pool, "b43ac_rxpool");
	b43ac_pool_init_one(&g_tx_pool, "b43ac_txpool");
	pr_info("DMA/SKB pools ready: RX=%d (%zu KB), TX=%d (%zu KB)\n",
		g_rx_pool.free_top,
		((size_t)g_rx_pool.num_chunks * g_rx_pool.chunk_size) / 1024,
		g_tx_pool.free_top,
		((size_t)g_tx_pool.num_chunks * g_tx_pool.chunk_size) / 1024);
}

void b43ac_dma_pool_exit(void)
{
	b43ac_pool_exit_one(&g_tx_pool);
	b43ac_pool_exit_one(&g_rx_pool);
}

static int16_t b43ac_pool_alloc_one(struct b43ac_dma_pool *pool, u8 **out_virt, u64 *out_phys)
{
	unsigned long flags;
	int16_t local = -1;
	if (!pool->inited)
		return -1;
	spin_lock_irqsave(&pool->lock, flags);
	if (pool->free_top > 0)
		local = pool->free_stack[--pool->free_top];
	spin_unlock_irqrestore(&pool->lock, flags);

	if (local >= 0) {
		int c = local / pool->slots_per_chunk;
		int s = local % pool->slots_per_chunk;
		size_t off = (size_t)s * pool->slot_size;
		if (out_virt) *out_virt = pool->chunks[c].virt + off;
		if (out_phys) *out_phys = pool->chunks[c].phys + off;
		return (int16_t)(pool->slot_base + local);
	}
	return -1;
}

static int16_t b43ac_pool_alloc_slot(size_t size, u8 **out_virt, u64 *out_phys,
	size_t *out_slot_size)
{
	int16_t slot = -1;
	if (size <= g_tx_pool.slot_size) {
		slot = b43ac_pool_alloc_one(&g_tx_pool, out_virt, out_phys);
		if (slot >= 0) {
			if (out_slot_size) *out_slot_size = g_tx_pool.slot_size;
			return slot;
		}
	}
	if (size <= g_rx_pool.slot_size) {
		slot = b43ac_pool_alloc_one(&g_rx_pool, out_virt, out_phys);
		if (slot >= 0) {
			if (out_slot_size) *out_slot_size = g_rx_pool.slot_size;
			return slot;
		}
	}
	return -1;
}

static void b43ac_pool_free_slot(int16_t slot)
{
	struct b43ac_dma_pool *pool;
	unsigned long flags;
	int16_t local;

	if (slot < 0)
		return;
	if (slot >= B43AC_TXPOOL_SLOT_BASE) {
		pool = &g_tx_pool;
		local = (int16_t)(slot - B43AC_TXPOOL_SLOT_BASE);
	} else {
		pool = &g_rx_pool;
		local = slot;
	}
	if (!pool->inited || local < 0 || local >= pool->total_slots)
		return;

	spin_lock_irqsave(&pool->lock, flags);
	if (pool->free_top < pool->total_slots)
		pool->free_stack[pool->free_top++] = local;
	spin_unlock_irqrestore(&pool->lock, flags);
}

static bool b43ac_pool_virt_to_phys_one(const struct b43ac_dma_pool *pool,
	const void *ptr, size_t size, u64 *out_phys)
{
	int c;
	const u8 *p = (const u8 *)ptr;
	if (!pool->inited || size > pool->chunk_size)
		return false;
	for (c = 0; c < pool->num_chunks; c++) {
		u8 *base = pool->chunks[c].virt;
		if (base && p >= base &&
		    (size_t)(p - base) <= pool->chunk_size - size) {
			*out_phys = pool->chunks[c].phys + (u64)(p - base);
			return true;
		}
	}
	return false;
}

static bool b43ac_pool_virt_to_phys(const void *ptr, size_t size, u64 *out_phys)
{
	if (b43ac_pool_virt_to_phys_one(&g_tx_pool, ptr, size, out_phys))
		return true;
	return b43ac_pool_virt_to_phys_one(&g_rx_pool, ptr, size, out_phys);
}

/* =========================================================================
 * DMA (Coherent Areas + Single Mapping with Fast Pool & Bounce Buffers)
 * ========================================================================= */

struct dma_area_rec {
	void *virt;
	dma_addr_t phys;
	int32_t area;
	size_t size;
	struct list_head entry;
};

struct dma_bounce_rec {
	void *orig_virt;
	void *bounce_virt;
	dma_addr_t bounce_phys;
	int32_t area;
	int16_t pool_slot;
	size_t size;
	enum dma_data_direction dir;
	struct list_head entry;
};

static spinlock_t g_dma_lock = __SPIN_LOCK_UNLOCKED(g_dma_lock);
static LIST_HEAD(g_dma_areas);
static LIST_HEAD(g_dma_bounces);

int dma_set_mask(struct device *dev, u64 mask)
{
	if (dev) {
		dev->dma_mask_val = mask;
		dev->dma_mask = &dev->dma_mask_val;
	}
	return 0;
}

int dma_set_coherent_mask(struct device *dev, u64 mask)
{
	if (dev)
		dev->coherent_dma_mask = mask;
	return 0;
}

int dma_set_mask_and_coherent(struct device *dev, u64 mask)
{
	dma_set_mask(dev, mask);
	dma_set_coherent_mask(dev, mask);
	return 0;
}

void *dma_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t gfp)
{
	(void)gfp;
	u64 mask = (dev && dev->coherent_dma_mask) ? dev->coherent_dma_mask : DMA_BIT_MASK(32);
	bool force_32bit = (mask <= 0xffffffffULL);

	void *virt = NULL;
	uint64_t phys = 0;
	int32_t area = haiku_create_dma_area("b43ac_dma", size, force_32bit, &virt, &phys);
	if (area < 0)
		return NULL;

	if ((phys + size - 1) > mask) {
		haiku_delete_dma_area(area);
		return NULL;
	}

	struct dma_area_rec *rec = kzalloc(sizeof(*rec), GFP_ATOMIC);
	if (!rec) {
		haiku_delete_dma_area(area);
		return NULL;
	}
	rec->virt = virt;
	rec->phys = phys;
	rec->area = area;
	rec->size = size;

	unsigned long flags;
	spin_lock_irqsave(&g_dma_lock, flags);
	list_add(&rec->entry, &g_dma_areas);
	spin_unlock_irqrestore(&g_dma_lock, flags);

	*dma_handle = phys;
	return virt;
}

void dma_free_coherent(struct device *dev, size_t size, void *cpu_addr, dma_addr_t dma_handle)
{
	(void)dev; (void)size; (void)dma_handle;
	if (!cpu_addr)
		return;

	struct dma_area_rec *rec = NULL, *it;
	unsigned long flags;
	spin_lock_irqsave(&g_dma_lock, flags);
	list_for_each_entry(it, &g_dma_areas, entry) {
		if (it->virt == cpu_addr) {
			list_del(&it->entry);
			rec = it;
			break;
		}
	}
	spin_unlock_irqrestore(&g_dma_lock, flags);

	if (rec) {
		haiku_delete_dma_area(rec->area);
		kfree(rec);
	}
}

dma_addr_t dma_map_single(struct device *dev, void *ptr, size_t size, enum dma_data_direction dir)
{
	u64 mask = (dev && dev->dma_mask_val) ? dev->dma_mask_val : DMA_BIT_MASK(32);
	uint64_t phys = 0;

	/* O(1) fast path for SKB buffers allocated from our contiguous DMA pool */
	if (b43ac_pool_virt_to_phys(ptr, size, &phys) && (phys + size - 1) <= mask) {
		mb();
		return (dma_addr_t)phys;
	}

	if (haiku_virt_to_phys_contig(ptr, size, &phys) && (phys + size - 1) <= mask) {
		mb();
		return (dma_addr_t)phys;
	}

	/* Crossed a non-contiguous page boundary or exceeded DMA mask: bounce! */
	void *bvirt = NULL;
	uint64_t bphys = 0;
	int32_t area = -1;
	int16_t pool_slot = -1;

	if (size <= B43AC_RXPOOL_SLOT_SIZE) {
		u8 *pv = NULL;
		u64 pp = 0;
		pool_slot = b43ac_pool_alloc_slot(size, &pv, &pp, NULL);
		if (pool_slot >= 0 && (pp + size - 1) <= mask) {
			bvirt = pv;
			bphys = pp;
		} else if (pool_slot >= 0) {
			b43ac_pool_free_slot(pool_slot);
			pool_slot = -1;
		}
	}

	if (pool_slot < 0) {
		if (!haiku_interrupts_enabled())
			return DMA_MAPPING_ERROR;
		bool force_32bit = (mask <= 0xffffffffULL);
		area = haiku_create_dma_area("b43ac_bounce", size, force_32bit, &bvirt, &bphys);
		if (area < 0)
			return DMA_MAPPING_ERROR;
		if ((bphys + size - 1) > mask) {
			haiku_delete_dma_area(area);
			return DMA_MAPPING_ERROR;
		}
	}

	if (dir == DMA_TO_DEVICE || dir == DMA_BIDIRECTIONAL)
		memcpy(bvirt, ptr, size);

	struct dma_bounce_rec *rec = kzalloc(sizeof(*rec), GFP_ATOMIC);
	if (!rec) {
		if (pool_slot >= 0)
			b43ac_pool_free_slot(pool_slot);
		else
			haiku_delete_dma_area(area);
		return DMA_MAPPING_ERROR;
	}
	rec->orig_virt = ptr;
	rec->bounce_virt = bvirt;
	rec->bounce_phys = bphys;
	rec->area = area;
	rec->pool_slot = pool_slot;
	rec->size = size;
	rec->dir = dir;

	unsigned long flags;
	spin_lock_irqsave(&g_dma_lock, flags);
	list_add(&rec->entry, &g_dma_bounces);
	spin_unlock_irqrestore(&g_dma_lock, flags);

	mb();
	return (dma_addr_t)bphys;
}

void dma_sync_single_for_cpu(struct device *dev, dma_addr_t addr, size_t size,
	enum dma_data_direction dir)
{
	(void)dev;
	mb();
	if (dir == DMA_TO_DEVICE)
		return;

	unsigned long flags;
	struct dma_bounce_rec *it;
	spin_lock_irqsave(&g_dma_lock, flags);
	list_for_each_entry(it, &g_dma_bounces, entry) {
		if (it->bounce_phys == addr) {
			size_t cp = size < it->size ? size : it->size;
			memcpy(it->orig_virt, it->bounce_virt, cp);
			break;
		}
	}
	spin_unlock_irqrestore(&g_dma_lock, flags);
}

void dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size,
	enum dma_data_direction dir)
{
	(void)dev;
	if (dir != DMA_FROM_DEVICE) {
		unsigned long flags;
		struct dma_bounce_rec *it;
		spin_lock_irqsave(&g_dma_lock, flags);
		list_for_each_entry(it, &g_dma_bounces, entry) {
			if (it->bounce_phys == addr) {
				size_t cp = size < it->size ? size : it->size;
				memcpy(it->bounce_virt, it->orig_virt, cp);
				break;
			}
		}
		spin_unlock_irqrestore(&g_dma_lock, flags);
	}
	mb();
}

void dma_unmap_single_attrs(struct device *dev, dma_addr_t addr, size_t size,
	enum dma_data_direction dir, unsigned long attrs)
{
	(void)dev; (void)size;
	struct dma_bounce_rec *rec = NULL, *it;
	unsigned long flags;

	spin_lock_irqsave(&g_dma_lock, flags);
	list_for_each_entry(it, &g_dma_bounces, entry) {
		if (it->bounce_phys == addr) {
			list_del(&it->entry);
			rec = it;
			break;
		}
	}
	spin_unlock_irqrestore(&g_dma_lock, flags);

	if (rec) {
		if (!(attrs & DMA_ATTR_SKIP_CPU_SYNC) &&
		    (dir == DMA_FROM_DEVICE || dir == DMA_BIDIRECTIONAL)) {
			memcpy(rec->orig_virt, rec->bounce_virt, rec->size);
		}
		if (rec->pool_slot >= 0)
			b43ac_pool_free_slot(rec->pool_slot);
		else
			haiku_delete_dma_area(rec->area);
		kfree(rec);
	}
}

void dma_unmap_single(struct device *dev, dma_addr_t addr, size_t size, enum dma_data_direction dir)
{
	dma_unmap_single_attrs(dev, addr, size, dir, 0);
}

/* =========================================================================
 * SKB Implementation
 * ========================================================================= */

struct sk_buff *alloc_skb(unsigned int size, gfp_t priority)
{
	struct sk_buff *skb = kzalloc(sizeof(*skb), priority);
	if (!skb)
		return NULL;

	unsigned int alloc_len = ALIGN(size + NET_SKB_PAD + 64, 64);
	u8 *buf = NULL;
	int16_t slot = -1;

	if (alloc_len <= B43AC_RXPOOL_SLOT_SIZE) {
		size_t slot_sz = 0;
		slot = b43ac_pool_alloc_slot(alloc_len, &buf, NULL, &slot_sz);
		if (slot >= 0)
			alloc_len = (unsigned int)slot_sz;
	}
	if (slot < 0) {
		buf = kmalloc(alloc_len, priority);
		if (!buf) {
			kfree(skb);
			return NULL;
		}
	}

	skb->head = buf;
	skb->data = buf;
	skb->tail = buf;
	skb->end = buf + alloc_len;
	skb->len = 0;
	skb->data_len = 0;
	skb->truesize = alloc_len + sizeof(*skb);
	skb->pool_slot = slot;
	return skb;
}

struct sk_buff *__dev_alloc_skb(unsigned int length, gfp_t gfp_mask)
{
	struct sk_buff *skb = alloc_skb(length + NET_SKB_PAD, gfp_mask);
	if (skb)
		skb_reserve(skb, NET_SKB_PAD);
	return skb;
}

struct sk_buff *dev_alloc_skb(unsigned int length)
{
	return __dev_alloc_skb(length, GFP_ATOMIC);
}

struct sk_buff *skb_copy(const struct sk_buff *skb, gfp_t gfp_mask)
{
	struct sk_buff *n = alloc_skb(skb->len + skb_headroom(skb), gfp_mask);
	if (!n)
		return NULL;
	skb_reserve(n, skb_headroom(skb));
	skb_put_data(n, skb->data, skb->len);
	memcpy(n->cb, skb->cb, sizeof(n->cb));
	n->queue_mapping = skb->queue_mapping;
	n->priority = skb->priority;
	/* haiku_cookie is single-owner TX state; never alias it across copies */
	n->haiku_cookie = NULL;
	return n;
}

struct sk_buff *skb_clone(struct sk_buff *skb, gfp_t gfp_mask)
{
	return skb_copy(skb, gfp_mask);
}

int skb_copy_bits(const struct sk_buff *skb, int offset, void *to, int len)
{
	if (offset < 0 || offset + len > (int)skb->len)
		return -EFAULT;
	memcpy(to, skb->data + offset, len);
	return 0;
}

int pskb_expand_head(struct sk_buff *skb, int nhead, int ntail, gfp_t gfp_mask)
{
	unsigned int old_head = skb_headroom(skb);
	unsigned int old_tail = skb_tailroom(skb);
	unsigned int new_head = old_head + (nhead > 0 ? (unsigned int)nhead : 0);
	unsigned int new_tail = old_tail + (ntail > 0 ? (unsigned int)ntail : 0);
	unsigned int new_size = ALIGN(new_head + skb->len + new_tail + 64, 64);

	u8 *buf = kmalloc(new_size, gfp_mask);
	if (!buf)
		return -ENOMEM;

	memcpy(buf + new_head, skb->data, skb->len);
	if (skb->pool_slot >= 0) {
		b43ac_pool_free_slot(skb->pool_slot);
		skb->pool_slot = -1;
	} else {
		kfree(skb->head);
	}
	skb->head = buf;
	skb->data = buf + new_head;
	skb->tail = skb->data + skb->len;
	skb->end = buf + new_size;
	skb->truesize = new_size + sizeof(*skb);
	return 0;
}

void kfree_skb(struct sk_buff *skb)
{
	if (!skb)
		return;
	if (skb->pool_slot >= 0)
		b43ac_pool_free_slot(skb->pool_slot);
	else
		kfree(skb->head);
	kfree(skb);
}

void consume_skb(struct sk_buff *skb) { kfree_skb(skb); }
void dev_kfree_skb(struct sk_buff *skb) { kfree_skb(skb); }
void dev_kfree_skb_any(struct sk_buff *skb) { kfree_skb(skb); }
void dev_kfree_skb_irq(struct sk_buff *skb) { kfree_skb(skb); }

/* =========================================================================
 * CORDIC (Exact Linux lib/math/cordic.c algorithm)
 * ========================================================================= */

static const s32 arctan_table[] = {
	2949120, 1740967, 919879, 466945, 234379, 117304,
	58666,   29335,   14668,  7334,   3667,   1833,
	917,     458,     229,    115,    57,     29,
};

struct cordic_iq cordic_calc_iq(s32 theta)
{
	struct cordic_iq coord;
	s32 angle, valtmp;
	unsigned int iter;
	int signx = 1;
	int signtheta;

	coord.i = CORDIC_ANGLE_GEN;
	coord.q = 0;
	angle = 0;

	signtheta = (theta < 0) ? -1 : 1;
	theta = ((theta + CORDIC_FIXED(180) * signtheta) % CORDIC_FIXED(360)) -
		CORDIC_FIXED(180) * signtheta;

	if (CORDIC_FLOAT(theta) > 90) {
		theta -= CORDIC_FIXED(180);
		signx = -1;
	} else if (CORDIC_FLOAT(theta) < -90) {
		theta += CORDIC_FIXED(180);
		signx = -1;
	}

	for (iter = 0; iter < CORDIC_NUM_ITER; iter++) {
		if (theta > angle) {
			valtmp = coord.i - (coord.q >> iter);
			coord.q += (coord.i >> iter);
			angle += arctan_table[iter];
		} else {
			valtmp = coord.i + (coord.q >> iter);
			coord.q -= (coord.i >> iter);
			angle -= arctan_table[iter];
		}
		coord.i = valtmp;
	}

	coord.i *= signx;
	coord.q *= signx;
	return coord;
}

/* =========================================================================
 * Linux Device / Bus / Driver Model (wires bcma-next -> b43-next)
 * ========================================================================= */

static struct bus_type *g_registered_bus = NULL;
static LIST_HEAD(g_bus_devices);
static LIST_HEAD(g_bus_drivers);

int dev_set_name(struct device *dev, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(dev->init_name, sizeof(dev->init_name), fmt, ap);
	va_end(ap);
	return 0;
}

int bus_register(const struct bus_type *bus)
{
	g_registered_bus = (struct bus_type *)bus;
	INIT_LIST_HEAD(&g_bus_devices);
	INIT_LIST_HEAD(&g_bus_drivers);
	return 0;
}

void bus_unregister(const struct bus_type *bus)
{
	(void)bus;
	g_registered_bus = NULL;
}

static void try_bind_device(struct device *dev)
{
	if (!dev->bus || dev->driver)
		return;
	struct device_driver *drv;
	list_for_each_entry(drv, &g_bus_drivers, bus_node) {
		if (drv->bus != dev->bus)
			continue;
		if (dev->bus->match && !dev->bus->match(dev, drv))
			continue;
		dev->driver = drv;
		if (dev->bus->probe) {
			int err = dev->bus->probe(dev);
			if (err) {
				dev->driver = NULL;
				continue;
			}
		}
		break;
	}
}

int driver_register(struct device_driver *drv)
{
	INIT_LIST_HEAD(&drv->bus_node);
	list_add_tail(&drv->bus_node, &g_bus_drivers);

	struct device *dev;
	list_for_each_entry(dev, &g_bus_devices, bus_node) {
		if (dev->bus == drv->bus && !dev->driver)
			try_bind_device(dev);
	}
	return 0;
}

void driver_unregister(struct device_driver *drv)
{
	struct device *dev;
	list_for_each_entry(dev, &g_bus_devices, bus_node) {
		if (dev->driver == drv) {
			if (dev->bus && dev->bus->remove)
				dev->bus->remove(dev);
			dev->driver = NULL;
		}
	}
	list_del_init(&drv->bus_node);
}

void device_initialize(struct device *dev)
{
	INIT_LIST_HEAD(&dev->bus_node);
	INIT_LIST_HEAD(&dev->devres_head);
	dev->refcount = 1;
	if (!dev->dma_mask) {
		dev->dma_mask_val = DMA_BIT_MASK(32);
		dev->dma_mask = &dev->dma_mask_val;
	}
	if (!dev->coherent_dma_mask)
		dev->coherent_dma_mask = DMA_BIT_MASK(32);
}

int device_add(struct device *dev)
{
	if (!dev->bus_node.next)
		INIT_LIST_HEAD(&dev->bus_node);
	if (!dev->devres_head.next)
		INIT_LIST_HEAD(&dev->devres_head);
	if (dev->parent && !dev->haiku_ctx)
		dev->haiku_ctx = dev->parent->haiku_ctx;
	list_add_tail(&dev->bus_node, &g_bus_devices);
	try_bind_device(dev);
	return 0;
}

void device_del(struct device *dev)
{
	if (dev->driver && dev->bus && dev->bus->remove)
		dev->bus->remove(dev);
	dev->driver = NULL;
	if (dev->bus_node.next && dev->bus_node.prev)
		list_del_init(&dev->bus_node);
	b43ac_devres_release_all(dev);
}

int device_register(struct device *dev)
{
	device_initialize(dev);
	return device_add(dev);
}

void device_unregister(struct device *dev)
{
	device_del(dev);
	put_device(dev);
}

struct device *get_device(struct device *dev)
{
	if (dev)
		dev->refcount++;
	return dev;
}

void put_device(struct device *dev)
{
	if (!dev)
		return;
	if (--dev->refcount <= 0 && dev->release)
		dev->release(dev);
}

bool device_is_registered(struct device *dev)
{
	return dev && dev->bus_node.next && dev->bus_node.next != &dev->bus_node;
}

/* =========================================================================
 * PCI Driver / Config / MMIO / IRQ / Firmware
 * ========================================================================= */

struct pci_driver *g_b43ac_pci_driver = NULL;
static struct b43ac_pci_ctx *g_active_pci_ctx = NULL;

struct b43ac_pci_ctx *b43ac_get_active_pci_ctx(void)
{
	return g_active_pci_ctx;
}

struct b43ac_pci_ctx *b43ac_find_pci_ctx_by_dev(struct device *dev)
{
	while (dev) {
		if (dev->haiku_ctx)
			return (struct b43ac_pci_ctx *)dev->haiku_ctx;
		dev = dev->parent;
	}
	return g_active_pci_ctx;
}

void b43ac_set_active_pci_ctx(struct b43ac_pci_ctx *ctx)
{
	g_active_pci_ctx = ctx;
}

int pci_register_driver(struct pci_driver *drv)
{
	g_b43ac_pci_driver = drv;
	return 0;
}

void pci_unregister_driver(struct pci_driver *drv)
{
	if (g_b43ac_pci_driver == drv)
		g_b43ac_pci_driver = NULL;
}

int pcim_enable_device(struct pci_dev *pdev)
{
	(void)pdev;
	return 0;
}

void pci_set_master(struct pci_dev *pdev)
{
	u16 cmd = 0;
	pci_read_config_word(pdev, PCI_COMMAND, &cmd);
	if (!(cmd & PCI_COMMAND_MASTER))
		pci_write_config_word(pdev, PCI_COMMAND, cmd | PCI_COMMAND_MASTER);
}

int pci_alloc_irq_vectors(struct pci_dev *dev, unsigned int min_vecs,
	unsigned int max_vecs, unsigned int flags)
{
	(void)dev; (void)min_vecs; (void)max_vecs; (void)flags;
	return 1;
}

void __iomem *pcim_iomap_region(struct pci_dev *pdev, int bar, const char *name)
{
	(void)bar; (void)name;
	if (!pdev->mmio_base)
		return ERR_PTR(-ENOMEM);
	return pdev->mmio_base;
}

void __iomem *ioremap(phys_addr_t offset, size_t size)
{
	(void)offset; (void)size;
	return NULL;
}

void iounmap(volatile void __iomem *addr)
{
	(void)addr;
}

int pci_read_config_byte(const struct pci_dev *dev, int where, u8 *val)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)dev->haiku_pci_ctx;
	*val = (u8)ctx->info.pci_read_config(ctx->info.fbsd_dev, where, 1);
	return 0;
}

int pci_read_config_word(const struct pci_dev *dev, int where, u16 *val)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)dev->haiku_pci_ctx;
	*val = (u16)ctx->info.pci_read_config(ctx->info.fbsd_dev, where, 2);
	return 0;
}

int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *val)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)dev->haiku_pci_ctx;
	*val = ctx->info.pci_read_config(ctx->info.fbsd_dev, where, 4);
	return 0;
}

int pci_write_config_byte(const struct pci_dev *dev, int where, u8 val)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)dev->haiku_pci_ctx;
	ctx->info.pci_write_config(ctx->info.fbsd_dev, where, 1, val);
	return 0;
}

int pci_write_config_word(const struct pci_dev *dev, int where, u16 val)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)dev->haiku_pci_ctx;
	ctx->info.pci_write_config(ctx->info.fbsd_dev, where, 2, val);
	return 0;
}

int pci_write_config_dword(const struct pci_dev *dev, int where, u32 val)
{
	struct b43ac_pci_ctx *ctx = (struct b43ac_pci_ctx *)dev->haiku_pci_ctx;
	ctx->info.pci_write_config(ctx->info.fbsd_dev, where, 4, val);
	return 0;
}

int pci_find_capability(struct pci_dev *dev, int cap)
{
	u16 status = 0;
	u8 pos = 0;
	int ttl = 48;

	pci_read_config_word(dev, 0x06, &status);
	if (!(status & 0x0010))
		return 0;

	pci_read_config_byte(dev, 0x34, &pos);
	pos &= ~3;
	while (pos && ttl--) {
		u8 id = 0, next = 0;
		pci_read_config_byte(dev, pos, &id);
		if (id == 0xff)
			break;
		if (id == (u8)cap)
			return pos;
		pci_read_config_byte(dev, pos + 1, &next);
		pos = next & ~3;
	}
	return 0;
}

int pcie_capability_read_word(struct pci_dev *dev, int pos, u16 *val)
{
	if (!dev->pcie_cap) {
		*val = 0;
		return -EINVAL;
	}
	return pci_read_config_word(dev, dev->pcie_cap + pos, val);
}

int pcie_capability_write_word(struct pci_dev *dev, int pos, u16 val)
{
	if (!dev->pcie_cap)
		return -EINVAL;
	return pci_write_config_word(dev, dev->pcie_cap + pos, val);
}

int pcie_capability_set_word(struct pci_dev *dev, int pos, u16 set)
{
	u16 val = 0;
	int err = pcie_capability_read_word(dev, pos, &val);
	if (err)
		return err;
	return pcie_capability_write_word(dev, pos, val | set);
}

int pcie_capability_clear_word(struct pci_dev *dev, int pos, u16 clear)
{
	u16 val = 0;
	int err = pcie_capability_read_word(dev, pos, &val);
	if (err)
		return err;
	return pcie_capability_write_word(dev, pos, val & ~clear);
}

int pcie_capability_clear_and_set_word(struct pci_dev *dev, int pos, u16 clear, u16 set)
{
	u16 val = 0;
	int err = pcie_capability_read_word(dev, pos, &val);
	if (err)
		return err;
	return pcie_capability_write_word(dev, pos, (val & ~clear) | set);
}

int pcie_set_readrq(struct pci_dev *dev, int rq)
{
	if (rq < 128 || rq > 4096 || !is_power_of_2((unsigned long)rq))
		return -EINVAL;
	u16 v = (u16)((ilog2((unsigned long long)rq) - 7) << 12);
	return pcie_capability_clear_and_set_word(dev, PCI_EXP_DEVCTL,
		PCI_EXP_DEVCTL_READRQ, v);
}

/* IRQ registration */
int request_threaded_irq(unsigned int irq, irq_handler_t handler,
	irq_handler_t thread_fn, unsigned long irqflags,
	const char *devname, void *dev_id)
{
	(void)irq; (void)irqflags; (void)devname;
	struct b43ac_pci_ctx *ctx = b43ac_get_active_pci_ctx();
	if (!ctx)
		return -ENODEV;
	__atomic_store_n(&ctx->irq_stopping, false, __ATOMIC_RELEASE);
	__atomic_store_n(&ctx->irq_dev_id, dev_id, __ATOMIC_RELEASE);
	__atomic_store_n(&ctx->irq_thread_fn, thread_fn, __ATOMIC_RELEASE);
	__atomic_store_n(&ctx->irq_handler, handler, __ATOMIC_SEQ_CST);
	return 0;
}

int request_irq(unsigned int irq, irq_handler_t handler,
	unsigned long flags, const char *name, void *dev)
{
	return request_threaded_irq(irq, handler, NULL, flags, name, dev);
}

void free_irq(unsigned int irq, void *dev_id)
{
	(void)irq; (void)dev_id;
	struct b43ac_pci_ctx *ctx = b43ac_get_active_pci_ctx();
	if (!ctx)
		return;
	__atomic_store_n(&ctx->irq_stopping, true, __ATOMIC_SEQ_CST);
	__atomic_store_n(&ctx->irq_handler, NULL, __ATOMIC_SEQ_CST);
	__atomic_store_n(&ctx->irq_thread_fn, NULL, __ATOMIC_SEQ_CST);
	synchronize_irq(irq);
	__atomic_store_n(&ctx->irq_dev_id, NULL, __ATOMIC_RELEASE);
}

void synchronize_irq(unsigned int irq)
{
	struct b43ac_pci_ctx *ctx = b43ac_get_active_pci_ctx();
	if (!ctx)
		return;
	int64_t next_log = haiku_system_time_us() + 500000;
	while (__atomic_load_n(&ctx->irq_active, __ATOMIC_ACQUIRE) > 0) {
		if (haiku_system_time_us() >= next_log) {
			haiku_dprintf("b43ac: synchronize_irq(%u) still waiting "
				"(irq_active=%d)\n", irq,
				(int)__atomic_load_n(&ctx->irq_active, __ATOMIC_RELAXED));
			next_log = haiku_system_time_us() + 500000;
		}
		haiku_snooze_us(200);
	}
}

/* Firmware loading */
int request_firmware(const struct firmware **fw_out, const char *name, struct device *device)
{
	struct b43ac_pci_ctx *ctx = b43ac_find_pci_ctx_by_dev(device);
	if (!ctx || !ctx->info.load_firmware)
		return -ENOENT;

	const uint8_t *data = NULL;
	size_t size = 0;
	void *handle = NULL;
	int err = ctx->info.load_firmware(name, &data, &size, &handle);
	if (err != 0 || !data || size == 0)
		return -ENOENT;

	struct firmware *fw = kzalloc(sizeof(*fw), GFP_KERNEL);
	if (!fw) {
		ctx->info.release_firmware(handle);
		return -ENOMEM;
	}
	fw->data = data;
	fw->size = size;
	fw->priv = handle;
	*fw_out = fw;
	return 0;
}

int request_firmware_nowait(struct module *module, bool uevent, const char *name,
	struct device *device, gfp_t gfp, void *context,
	void (*cont)(const struct firmware *fw, void *context))
{
	(void)module; (void)uevent; (void)gfp;
	const struct firmware *fw = NULL;
	int err = request_firmware(&fw, name, device);
	if (cont)
		cont(err == 0 ? fw : NULL, context);
	return 0;
}

void release_firmware(const struct firmware *fw)
{
	if (!fw)
		return;
	struct b43ac_pci_ctx *ctx = b43ac_get_active_pci_ctx();
	if (ctx && ctx->info.release_firmware && fw->priv)
		ctx->info.release_firmware(fw->priv);
	kfree(fw);
}

/* =========================================================================
 * Stubs for omitted optional b43-next files (sysfs, pio, radar_ac)
 * ========================================================================= */

int b43_sysfs_register(struct b43_wldev *dev) { (void)dev; return 0; }
void b43_sysfs_unregister(struct b43_wldev *dev) { (void)dev; }

int b43_pio_init(struct b43_wldev *dev) { (void)dev; return -EOPNOTSUPP; }
void b43_pio_free(struct b43_wldev *dev) { (void)dev; }
int b43_pio_tx(struct b43_wldev *dev, struct sk_buff *skb) { (void)dev; (void)skb; return -EOPNOTSUPP; }
void b43_pio_handle_txstatus(struct b43_wldev *dev, const struct b43_txstatus *status) { (void)dev; (void)status; }
void b43_pio_rx(struct b43_pio_rxqueue *q) { (void)q; }
void b43_pio_tx_suspend(struct b43_wldev *dev) { (void)dev; }
void b43_pio_tx_resume(struct b43_wldev *dev) { (void)dev; }
bool b43_pio_tx_empty(struct b43_wldev *dev) { (void)dev; return true; }

void b43_radar_reset(struct b43_radar *r) { if (r) memset(r, 0, sizeof(*r)); }
bool b43_radar_entry(struct b43_radar *r, unsigned int fifo, const u16 w[4]) { (void)r; (void)fifo; (void)w; return false; }
const struct b43_radar_type *b43_radar_match(struct b43_radar *r) { (void)r; return NULL; }
const char *b43_radar_type_name(const struct b43_radar_type *t) { (void)t; return "none"; }
