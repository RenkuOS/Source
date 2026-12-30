/* SPDX-License-Identifier: MIT */
/*
 * Library for gnu_hash_lookup_test. It is linked once with
 * --hash-style=gnu and once with --hash-style=sysv, so that the test can
 * check that runtime_loader resolves the same symbols through both tables.
 * Versions are assigned by gnu_hash_lookup_module.map.
 */


/* gh_fn_000 ... gh_fn_999, each returning its number: many buckets and
   chains of several entries. */
#define GH_FN(n)	int gh_fn_##n(void); int gh_fn_##n(void) { return 1##n - 1000; }
#define GH_FN10(p)	GH_FN(p##0) GH_FN(p##1) GH_FN(p##2) GH_FN(p##3) GH_FN(p##4) \
	GH_FN(p##5) GH_FN(p##6) GH_FN(p##7) GH_FN(p##8) GH_FN(p##9)
#define GH_FN100(p)	GH_FN10(p##0) GH_FN10(p##1) GH_FN10(p##2) GH_FN10(p##3) \
	GH_FN10(p##4) GH_FN10(p##5) GH_FN10(p##6) GH_FN10(p##7) GH_FN10(p##8) \
	GH_FN10(p##9)

GH_FN100(0) GH_FN100(1) GH_FN100(2) GH_FN100(3) GH_FN100(4)
GH_FN100(5) GH_FN100(6) GH_FN100(7) GH_FN100(8) GH_FN100(9)


/* weak definition */
int gh_weak(void) __attribute__((weak));
int gh_weak(void) { return 1; }

/* data object, must not be found as B_SYMBOL_TYPE_TEXT */
int gh_data = 42;

/* gh_ver@GH_1 (old, hidden) and gh_ver@@GH_2 (default) */
int gh_ver_1(void);
int gh_ver_2(void);
int gh_ver_1(void) { return 1; }
int gh_ver_2(void) { return 2; }
__asm__(".symver gh_ver_1, gh_ver@GH_1");
__asm__(".symver gh_ver_2, gh_ver@@GH_2");

/* only in version GH_1 */
int gh_only_v1(void);
int gh_only_v1(void) { return 11; }
