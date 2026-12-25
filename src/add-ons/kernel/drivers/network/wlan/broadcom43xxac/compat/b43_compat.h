/* SPDX-License-Identifier: MIT */
#ifndef B43_NEXT_COMPAT_H_
#define B43_NEXT_COMPAT_H_

/* Force-included before every b43ac_core C file. */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <limits.h>
#include <linux/errno.h>

#define LINUX_VERSION_CODE 0x061200
#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + (c))
#ifndef KBUILD_MODNAME
#define KBUILD_MODNAME "b43ac"
#endif

#ifndef ENOKEY
#define ENOKEY ENOENT
#endif

#define __stringify_1(x...) #x
#define __stringify(x...)   __stringify_1(x)
#define offsetofend(TYPE, MEMBER) (offsetof(TYPE, MEMBER) + sizeof(((TYPE *)0)->MEMBER))

#ifndef __packed
#define __packed __attribute__((__packed__))
#endif
#ifndef __aligned
#define __aligned(x) __attribute__((__aligned__(x)))
#endif
#ifndef __maybe_unused
#define __maybe_unused __attribute__((__unused__))
#endif
#ifndef __always_unused
#define __always_unused __attribute__((__unused__))
#endif
#ifndef __must_check
#define __must_check __attribute__((__warn_unused_result__))
#endif
#ifndef __printf
#define __printf(a, b) __attribute__((format(printf, a, b)))
#endif
#ifndef noinline
#define noinline __attribute__((__noinline__))
#endif
#ifndef __always_inline
#define __always_inline inline __attribute__((__always_inline__))
#endif
#ifndef __init
#define __init
#endif
#ifndef __exit
#define __exit
#endif
#ifndef __iomem
#define __iomem
#endif
#ifndef __rcu
#define __rcu
#endif
#ifndef __user
#define __user
#endif
#ifndef __force
#define __force
#endif
#ifndef __bitwise
#define __bitwise
#endif
#ifndef __percpu
#define __percpu
#endif
#ifndef __read_mostly
#define __read_mostly
#endif
#ifndef __ro_after_init
#define __ro_after_init
#endif
#ifndef fallthrough
#define fallthrough __attribute__((__fallthrough__))
#endif
#ifndef __cold
#define __cold
#endif
#ifndef __weak
#define __weak __attribute__((__weak__))
#endif
#ifndef __section
#define __section(s)
#endif
#ifndef __counted_by
#define __counted_by(x)
#endif
#ifndef __struct_group
#define __struct_group(TAG, NAME, ATTRS, MEMBERS...) \
	union { struct { MEMBERS } ATTRS; struct TAG { MEMBERS } ATTRS NAME; }
#endif
#ifndef struct_group
#define struct_group(NAME, MEMBERS...) __struct_group(/* no tag */, NAME, /* no attrs */, MEMBERS)
#endif
#ifndef DECLARE_FLEX_ARRAY
#define DECLARE_FLEX_ARRAY(TYPE, NAME) \
	struct { struct { } __empty_ ## NAME; TYPE NAME[]; }
#endif

#ifndef likely
#define likely(x)   __builtin_expect(!!(x), 1)
#endif
#ifndef unlikely
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif

#ifndef barrier
#define barrier() __asm__ __volatile__("" ::: "memory")
#endif
#ifndef mb
#define mb()  __sync_synchronize()
#endif
#ifndef rmb
#define rmb() __sync_synchronize()
#endif
#ifndef wmb
#define wmb() __sync_synchronize()
#endif
#ifndef smp_mb
#define smp_mb()  __sync_synchronize()
#endif
#ifndef smp_rmb
#define smp_rmb() __sync_synchronize()
#endif
#ifndef smp_wmb
#define smp_wmb() __sync_synchronize()
#endif
#ifndef dma_wmb
#define dma_wmb() __sync_synchronize()
#endif
#ifndef dma_rmb
#define dma_rmb() __sync_synchronize()
#endif

#ifndef READ_ONCE
#define READ_ONCE(x) (*(const volatile typeof(x) *)&(x))
#endif
#ifndef WRITE_ONCE
#define WRITE_ONCE(x, val) do { *(volatile typeof(x) *)&(x) = (val); } while (0)
#endif

/* IS_ENABLED / IS_REACHABLE */
#define __ARG_PLACEHOLDER_1 0,
#define __take_second_arg(__ignored, val, ...) val
#define __is_defined(x)         ___is_defined(x)
#define ___is_defined(val)      ____is_defined(__ARG_PLACEHOLDER_##val)
#define ____is_defined(arg1_or_junk) __take_second_arg(arg1_or_junk 1, 0)
#define IS_ENABLED(option)      __is_defined(option)
#define IS_BUILTIN(option)      __is_defined(option)
#define IS_REACHABLE(option)    __is_defined(option)

/* Standard Linux error codes missing or differing in Haiku */
#ifndef ENOTSUPP
#define ENOTSUPP EOPNOTSUPP
#endif
#ifndef EREMOTEIO
#define EREMOTEIO EIO
#endif
#ifndef EPROBE_DEFER
#define EPROBE_DEFER 517
#endif
#ifndef ERESTARTSYS
#define ERESTARTSYS EINTR
#endif
#ifndef EBADRQC
#define EBADRQC EINVAL
#endif

/* Ensure typed allocators match b43-next's compat.h */
#define struct_size(p, member, count) \
	(sizeof(*(p)) + (size_t)(count) * sizeof((p)->member[0]))
#define struct_size_t(type, member, count) \
	(sizeof(type) + (size_t)(count) * sizeof(((type *)0)->member[0]))
#define flex_array_size(p, member, count) \
	((size_t)(count) * sizeof((p)->member[0]))

#define __b43n_gfp(a, gfp, ...) gfp
#define b43n_gfp(...)           __b43n_gfp(, ##__VA_ARGS__, GFP_KERNEL)
#define kmalloc_obj(obj, ...)   kmalloc(sizeof(obj), b43n_gfp(__VA_ARGS__))
#define kzalloc_obj(obj, ...)   kzalloc(sizeof(obj), b43n_gfp(__VA_ARGS__))
#define kzalloc_objs(obj, n, ...) \
	kcalloc((n), sizeof(obj), b43n_gfp(__VA_ARGS__))
#define kzalloc_flex(obj, fam, n, ...) \
	kzalloc(struct_size_t(typeof(obj), fam, (n)), b43n_gfp(__VA_ARGS__))

/*
 * Linux 6.x cleanup.h guards: guard(cls)(args) and scoped_guard(cls, args)
 * Classes used in bcma-next & b43-next: mutex, spinlock, spinlock_irq, spinlock_irqsave.
 */
#define __B43_CONCAT2(a, b) a##b
#define __B43_CONCAT(a, b)  __B43_CONCAT2(a, b)
#define __B43_UNIQ(prefix)  __B43_CONCAT(prefix, __COUNTER__)

#define guard(_name) \
	__b43_guard_##_name##_t __attribute__((__cleanup__(__b43_guard_##_name##_exit))) \
		__B43_UNIQ(__guard_) = __b43_guard_##_name##_enter

#define scoped_guard(_name, args...) \
	for (__b43_guard_##_name##_t __attribute__((__cleanup__(__b43_guard_##_name##_exit))) \
			__B43_UNIQ(__sguard_) = __b43_guard_##_name##_enter(args), \
			*__B43_UNIQ(__sdone_) = NULL; \
		!__B43_UNIQ(__sdone_); \
		__B43_UNIQ(__sdone_) = (void *)1)

/* Note: scoped_guard above would expand __COUNTER__ twice if not wrapped; fix via helper! */
#undef scoped_guard
#define scoped_guard(_name, args...) \
	__b43_scoped_guard(_name, __B43_UNIQ(__sg_), __B43_UNIQ(__sgd_), args)

#undef __b43_scoped_guard
#define __b43_scoped_guard(_name, _var, _done, args...) \
	for (bool _done = true; _done; _done = false) \
		for (__b43_guard_##_name##_t __attribute__((__cleanup__(__b43_guard_##_name##_exit))) \
				_var = __b43_guard_##_name##_enter(args); \
			_done; _done = false)

/* Basic integer types available everywhere */
#include <linux/types.h>

#endif /* B43_NEXT_COMPAT_H_ */
