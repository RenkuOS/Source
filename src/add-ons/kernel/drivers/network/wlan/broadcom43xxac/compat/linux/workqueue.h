/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_WORKQUEUE_H
#define _LINUX_WORKQUEUE_H

#include <linux/types.h>
#include <linux/list.h>

struct work_struct;
typedef void (*work_func_t)(struct work_struct *work);

struct work_struct {
	work_func_t func;
	struct list_head entry;
	volatile int32_t pending;
	volatile int32_t running;
	volatile int32_t cancelling;
};

struct delayed_work {
	struct work_struct work;
	int64_t due_us;
	volatile int32_t scheduled;
	struct list_head timer_entry;
};

struct workqueue_struct {
	int unused;
};

static inline struct delayed_work *to_delayed_work(struct work_struct *work)
{
	return container_of(work, struct delayed_work, work);
}

#define INIT_WORK(_work, _func) do { \
	(_work)->func = (_func); \
	INIT_LIST_HEAD(&(_work)->entry); \
	(_work)->pending = 0; \
	(_work)->running = 0; \
	(_work)->cancelling = 0; \
} while (0)

#define INIT_DELAYED_WORK(_dwork, _func) do { \
	INIT_WORK(&(_dwork)->work, (_func)); \
	(_dwork)->due_us = 0; \
	(_dwork)->scheduled = 0; \
	INIT_LIST_HEAD(&(_dwork)->timer_entry); \
} while (0)

bool schedule_work(struct work_struct *work);
bool schedule_delayed_work(struct delayed_work *dwork, unsigned long delay_jiffies);
bool queue_work(struct workqueue_struct *wq, struct work_struct *work);
bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dwork,
		unsigned long delay_jiffies);
bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dwork,
		unsigned long delay_jiffies);
bool cancel_work_sync(struct work_struct *work);
bool cancel_delayed_work(struct delayed_work *dwork);
bool cancel_delayed_work_sync(struct delayed_work *dwork);
void flush_work(struct work_struct *work);
void flush_scheduled_work(void);

extern struct workqueue_struct *system_wq;
#define system_percpu_wq system_wq

#endif /* _LINUX_WORKQUEUE_H */
