/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_INIT_H
#define _LINUX_INIT_H

#define module_init(fn) \
	int __b43ac_init_##fn(void); \
	int __b43ac_init_##fn(void) { return fn(); }

#define module_exit(fn) \
	void __b43ac_exit_##fn(void); \
	void __b43ac_exit_##fn(void) { fn(); }

#define fs_initcall(fn)      module_init(fn)
#define subsys_initcall(fn)  module_init(fn)

#endif /* _LINUX_INIT_H */
