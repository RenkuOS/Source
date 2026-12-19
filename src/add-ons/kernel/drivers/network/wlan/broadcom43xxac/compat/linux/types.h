/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_TYPES_H
#define _LINUX_TYPES_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <sys/types.h>

typedef uint8_t  u8,  __u8;
typedef uint16_t u16, __u16;
typedef uint32_t u32, __u32;
typedef uint64_t u64, __u64;

typedef int8_t   s8,  __s8;
typedef int16_t  s16, __s16;
typedef int32_t  s32, __s32;
typedef int64_t  s64, __s64;

typedef uint16_t __le16, __be16;
typedef uint32_t __le32, __be32;
typedef uint64_t __le64, __be64;
typedef uint16_t __sum16;
typedef uint32_t __wsum;

typedef uint64_t dma_addr_t;
typedef uint64_t phys_addr_t;
typedef uint64_t resource_size_t;
typedef unsigned int gfp_t;
typedef uint32_t atomic_t;
typedef uint64_t atomic64_t;
typedef int64_t  ktime_t;

struct list_head {
	struct list_head *next, *prev;
};

struct hlist_head {
	struct hlist_node *first;
};

struct hlist_node {
	struct hlist_node *next, **pprev;
};

struct rcu_head {
	struct rcu_head *next;
	void (*func)(struct rcu_head *head);
};

/* Byte-order conversion (x86_64 little-endian) */
#define __LITTLE_ENDIAN 1234
#define __BYTE_ORDER __LITTLE_ENDIAN

static inline u16 __bswap16(u16 x) { return __builtin_bswap16(x); }
static inline u32 __bswap32(u32 x) { return __builtin_bswap32(x); }
static inline u64 __bswap64(u64 x) { return __builtin_bswap64(x); }

#define cpu_to_le16(x) ((__le16)(u16)(x))
#define le16_to_cpu(x) ((u16)(__le16)(x))
#define cpu_to_le32(x) ((__le32)(u32)(x))
#define le32_to_cpu(x) ((u32)(__le32)(x))
#define cpu_to_le64(x) ((__le64)(u64)(x))
#define le64_to_cpu(x) ((u64)(__le64)(x))

#define cpu_to_be16(x) ((__be16)__bswap16((u16)(x)))
#define be16_to_cpu(x) (__bswap16((u16)(__be16)(x)))
#define cpu_to_be32(x) ((__be32)__bswap32((u32)(x)))
#define be32_to_cpu(x) (__bswap32((u32)(__be32)(x)))
#define cpu_to_be64(x) ((__be64)__bswap64((u64)(x)))
#define be64_to_cpu(x) (__bswap64((u64)(__be64)(x)))

#define le16_to_cpup(p) le16_to_cpu(*(const __le16 *)(p))
#define le32_to_cpup(p) le32_to_cpu(*(const __le32 *)(p))
#define be16_to_cpup(p) be16_to_cpu(*(const __be16 *)(p))
#define be32_to_cpup(p) be32_to_cpu(*(const __be32 *)(p))

#define swab16(x) __bswap16(x)
#define swab32(x) __bswap32(x)
#define swab64(x) __bswap64(x)

#define htons(x) cpu_to_be16(x)
#define ntohs(x) be16_to_cpu(x)
#define htonl(x) cpu_to_be32(x)
#define ntohl(x) be32_to_cpu(x)

/* Constant-expression byte swaps for switch/initializers */
#define __constant_cpu_to_le16(x) ((__le16)(u16)(x))
#define __constant_cpu_to_be16(x) ((__be16)((((u16)(x) & 0x00ffU) << 8) | (((u16)(x) & 0xff00U) >> 8)))

/* Atomic helpers */
#define ATOMIC_INIT(i) (i)
static inline int atomic_read(const atomic_t *v) { return __atomic_load_n(v, __ATOMIC_SEQ_CST); }
static inline void atomic_set(atomic_t *v, int i) { __atomic_store_n(v, (u32)i, __ATOMIC_SEQ_CST); }
static inline void atomic_inc(atomic_t *v) { __atomic_add_fetch(v, 1, __ATOMIC_SEQ_CST); }
static inline void atomic_dec(atomic_t *v) { __atomic_sub_fetch(v, 1, __ATOMIC_SEQ_CST); }
static inline int atomic_inc_return(atomic_t *v) { return (int)__atomic_add_fetch(v, 1, __ATOMIC_SEQ_CST); }
static inline int atomic_dec_return(atomic_t *v) { return (int)__atomic_sub_fetch(v, 1, __ATOMIC_SEQ_CST); }
static inline bool atomic_dec_and_test(atomic_t *v) { return __atomic_sub_fetch(v, 1, __ATOMIC_SEQ_CST) == 0; }
static inline int atomic_add_return(int i, atomic_t *v) { return (int)__atomic_add_fetch(v, (u32)i, __ATOMIC_SEQ_CST); }
static inline int atomic_sub_return(int i, atomic_t *v) { return (int)__atomic_sub_fetch(v, (u32)i, __ATOMIC_SEQ_CST); }
static inline int atomic_xchg(atomic_t *v, int newv) { return (int)__atomic_exchange_n(v, (u32)newv, __ATOMIC_SEQ_CST); }

#define BITS_PER_LONG 64
#define BITS_PER_LONG_LONG 64
#define BITS_PER_BYTE 8
#define BITS_TO_LONGS(nr) (((nr) + BITS_PER_LONG - 1) / BITS_PER_LONG)
#define DECLARE_BITMAP(name, bits) unsigned long name[BITS_TO_LONGS(bits)]

static inline void set_bit(unsigned int nr, volatile unsigned long *addr)
{
	__atomic_fetch_or(&addr[nr / BITS_PER_LONG], 1UL << (nr % BITS_PER_LONG), __ATOMIC_SEQ_CST);
}
static inline void clear_bit(unsigned int nr, volatile unsigned long *addr)
{
	__atomic_fetch_and(&addr[nr / BITS_PER_LONG], ~(1UL << (nr % BITS_PER_LONG)), __ATOMIC_SEQ_CST);
}
static inline void __set_bit(unsigned int nr, volatile unsigned long *addr)
{
	addr[nr / BITS_PER_LONG] |= (1UL << (nr % BITS_PER_LONG));
}
static inline void __clear_bit(unsigned int nr, volatile unsigned long *addr)
{
	addr[nr / BITS_PER_LONG] &= ~(1UL << (nr % BITS_PER_LONG));
}
static inline bool test_bit(unsigned int nr, const volatile unsigned long *addr)
{
	return ((addr[nr / BITS_PER_LONG] >> (nr % BITS_PER_LONG)) & 1UL) != 0;
}
static inline bool test_and_set_bit(unsigned int nr, volatile unsigned long *addr)
{
	unsigned long mask = 1UL << (nr % BITS_PER_LONG);
	return (__atomic_fetch_or(&addr[nr / BITS_PER_LONG], mask, __ATOMIC_SEQ_CST) & mask) != 0;
}
static inline bool test_and_clear_bit(unsigned int nr, volatile unsigned long *addr)
{
	unsigned long mask = 1UL << (nr % BITS_PER_LONG);
	return (__atomic_fetch_and(&addr[nr / BITS_PER_LONG], ~mask, __ATOMIC_SEQ_CST) & mask) != 0;
}

static inline unsigned long __ffs(unsigned long word)
{
	return (unsigned long)__builtin_ctzl(word);
}
static inline unsigned long __ffs64(u64 word)
{
	return (unsigned long)__builtin_ctzll(word);
}
#define xchg(ptr, v) __atomic_exchange_n((ptr), (v), __ATOMIC_SEQ_CST)
static inline int fls(unsigned int x)
{
	return x ? (32 - __builtin_clz(x)) : 0;
}
static inline int fls64(u64 x)
{
	return x ? (64 - __builtin_clzll(x)) : 0;
}
static inline unsigned int hweight32(u32 w)
{
	return (unsigned int)__builtin_popcount(w);
}
static inline unsigned int hweight16(u16 w)
{
	return (unsigned int)__builtin_popcount(w);
}
static inline unsigned int hweight8(u8 w)
{
	return (unsigned int)__builtin_popcount(w);
}
static inline unsigned long hweight_long(unsigned long w)
{
	return (unsigned long)__builtin_popcountl(w);
}
static inline unsigned long find_first_bit(const unsigned long *addr, unsigned long size)
{
	unsigned long i;
	for (i = 0; i < size; i++) {
		if (test_bit(i, addr))
			return i;
	}
	return size;
}
static inline unsigned long find_next_bit(const unsigned long *addr, unsigned long size, unsigned long offset)
{
	unsigned long i;
	for (i = offset; i < size; i++) {
		if (test_bit(i, addr))
			return i;
	}
	return size;
}
static inline unsigned long find_first_zero_bit(const unsigned long *addr, unsigned long size)
{
	unsigned long i;
	for (i = 0; i < size; i++) {
		if (!test_bit(i, addr))
			return i;
	}
	return size;
}
#define for_each_set_bit(bit, addr, size) \
	for ((bit) = find_first_bit((addr), (size)); \
	     (bit) < (size); \
	     (bit) = find_next_bit((addr), (size), (bit) + 1))

static inline void bitmap_zero(unsigned long *dst, unsigned int nbits)
{
	memset(dst, 0, BITS_TO_LONGS(nbits) * sizeof(unsigned long));
}
static inline void bitmap_fill(unsigned long *dst, unsigned int nbits)
{
	memset(dst, 0xff, BITS_TO_LONGS(nbits) * sizeof(unsigned long));
}
static inline bool bitmap_empty(const unsigned long *src, unsigned int nbits)
{
	return find_first_bit(src, nbits) == nbits;
}

static inline unsigned int ilog2(unsigned long long n)
{
	return n ? (63 - __builtin_clzll(n)) : 0;
}

static inline unsigned long roundup_pow_of_two(unsigned long n)
{
	return n <= 1 ? 1 : (1UL << (fls64(n - 1)));
}

static inline bool is_power_of_2(unsigned long n)
{
	return (n != 0 && ((n & (n - 1)) == 0));
}

static inline s32 sign_extend32(u32 value, int index)
{
	u8 shift = 31 - index;
	return (s32)(value << shift) >> shift;
}

#endif /* _LINUX_TYPES_H */
