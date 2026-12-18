/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_SPINLOCK_H
#define _LINUX_SPINLOCK_H

#include <linux/types.h>
#include <linux/kernel.h>

typedef struct {
	volatile int32_t lock;
	unsigned long irq_flags;
} spinlock_t;

typedef struct {
	void *sem_or_lock; /* opaque pointer to Haiku recursive/benaphore mutex */
	int32_t initialized;
} struct_b43_mutex_t;

struct mutex {
	void *impl;
	volatile int32_t init_state;
};

#define __SPIN_LOCK_UNLOCKED(name) { .lock = 0, .irq_flags = 0 }
#define DEFINE_SPINLOCK(x) spinlock_t x = __SPIN_LOCK_UNLOCKED(x)
#define spin_lock_init(lockp) do { (lockp)->lock = 0; (lockp)->irq_flags = 0; } while (0)

#define DEFINE_MUTEX(x) struct mutex x = { .impl = NULL, .init_state = 0 }

void b43ac_spin_lock(spinlock_t *lock);
void b43ac_spin_unlock(spinlock_t *lock);
unsigned long b43ac_spin_lock_irqsave(spinlock_t *lock);
void b43ac_spin_unlock_irqrestore(spinlock_t *lock, unsigned long flags);
void b43ac_spin_lock_irq(spinlock_t *lock);
void b43ac_spin_unlock_irq(spinlock_t *lock);

#define spin_lock(l)                  b43ac_spin_lock(l)
#define spin_unlock(l)                b43ac_spin_unlock(l)
#define spin_lock_bh(l)               b43ac_spin_lock(l)
#define spin_unlock_bh(l)             b43ac_spin_unlock(l)
#define spin_lock_irq(l)              b43ac_spin_lock_irq(l)
#define spin_unlock_irq(l)            b43ac_spin_unlock_irq(l)
#define spin_lock_irqsave(l, flags)   do { (flags) = b43ac_spin_lock_irqsave(l); } while (0)
#define spin_unlock_irqrestore(l, flags) b43ac_spin_unlock_irqrestore(l, flags)

void b43ac_mutex_init(struct mutex *m);
void b43ac_mutex_destroy(struct mutex *m);
void b43ac_mutex_lock(struct mutex *m);
void b43ac_mutex_unlock(struct mutex *m);
int  b43ac_mutex_trylock(struct mutex *m);
bool b43ac_mutex_is_locked(struct mutex *m);

#define mutex_init(m)         b43ac_mutex_init(m)
#define mutex_destroy(m)      b43ac_mutex_destroy(m)
#define mutex_lock(m)         b43ac_mutex_lock(m)
#define mutex_lock_nested(m, s) b43ac_mutex_lock(m)
#define mutex_unlock(m)       b43ac_mutex_unlock(m)
#define mutex_trylock(m)      b43ac_mutex_trylock(m)
#define mutex_is_locked(m)    b43ac_mutex_is_locked(m)
#define lockdep_assert_held(m) do { (void)(m); } while (0)

/* Guard definitions for Linux 6.x guard() / scoped_guard() */
typedef struct mutex *__b43_guard_mutex_t;
static inline __b43_guard_mutex_t __b43_guard_mutex_enter(struct mutex *m)
{
	mutex_lock(m);
	return m;
}
static inline void __b43_guard_mutex_exit(__b43_guard_mutex_t *m)
{
	if (*m)
		mutex_unlock(*m);
}

typedef spinlock_t *__b43_guard_spinlock_t;
static inline __b43_guard_spinlock_t __b43_guard_spinlock_enter(spinlock_t *l)
{
	spin_lock(l);
	return l;
}
static inline void __b43_guard_spinlock_exit(__b43_guard_spinlock_t *l)
{
	if (*l)
		spin_unlock(*l);
}

typedef spinlock_t *__b43_guard_spinlock_irq_t;
static inline __b43_guard_spinlock_irq_t __b43_guard_spinlock_irq_enter(spinlock_t *l)
{
	spin_lock_irq(l);
	return l;
}
static inline void __b43_guard_spinlock_irq_exit(__b43_guard_spinlock_irq_t *l)
{
	if (*l)
		spin_unlock_irq(*l);
}

typedef struct {
	spinlock_t *lock;
	unsigned long flags;
} __b43_guard_spinlock_irqsave_t;

static inline __b43_guard_spinlock_irqsave_t __b43_guard_spinlock_irqsave_enter(spinlock_t *l)
{
	__b43_guard_spinlock_irqsave_t g;
	g.lock = l;
	g.flags = b43ac_spin_lock_irqsave(l);
	return g;
}
static inline void __b43_guard_spinlock_irqsave_exit(__b43_guard_spinlock_irqsave_t *g)
{
	if (g->lock)
		b43ac_spin_unlock_irqrestore(g->lock, g->flags);
}

#endif /* _LINUX_SPINLOCK_H */
