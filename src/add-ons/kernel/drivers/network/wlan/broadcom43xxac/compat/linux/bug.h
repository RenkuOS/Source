/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_BUG_H
#define _LINUX_BUG_H

#include <linux/types.h>

void b43ac_log(const char *level, const char *fmt, ...) __printf(2, 3);
void b43ac_panic(const char *fmt, ...) __printf(1, 2);

#define BUILD_BUG_ON(condition) ((void)sizeof(char[1 - 2 * !!(condition)]))
#define BUILD_BUG_ON_ZERO(e)    ((int)(sizeof(struct { int : (-!!(e)); })))
#define BUILD_BUG()             do { } while (0)

#define BUG() do { \
	b43ac_panic("BUG at %s:%d\n", __FILE__, __LINE__); \
} while (0)

#define BUG_ON(cond) do { \
	if (unlikely(cond)) BUG(); \
} while (0)

#define WARN_ON(cond) ({ \
	int __ret = !!(cond); \
	if (unlikely(__ret)) \
		b43ac_log("WARN", "WARN_ON(%s) at %s:%d\n", #cond, __FILE__, __LINE__); \
	__ret; \
})

#define WARN_ON_ONCE(cond) ({ \
	static bool __warned; \
	int __ret = !!(cond); \
	if (unlikely(__ret && !__warned)) { \
		__warned = true; \
		b43ac_log("WARN", "WARN_ON_ONCE(%s) at %s:%d\n", #cond, __FILE__, __LINE__); \
	} \
	__ret; \
})

#define WARN(cond, fmt, ...) ({ \
	int __ret = !!(cond); \
	if (unlikely(__ret)) \
		b43ac_log("WARN", fmt, ##__VA_ARGS__); \
	__ret; \
})

#define WARN_ONCE(cond, fmt, ...) ({ \
	static bool __warned; \
	int __ret = !!(cond); \
	if (unlikely(__ret && !__warned)) { \
		__warned = true; \
		b43ac_log("WARN", fmt, ##__VA_ARGS__); \
	} \
	__ret; \
})

#endif /* _LINUX_BUG_H */
