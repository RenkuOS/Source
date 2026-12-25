/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_UNALIGNED_H
#define _LINUX_UNALIGNED_H

#include <linux/types.h>
#include <string.h>

static inline u16 get_unaligned_le16(const void *p)
{
	u16 v;
	memcpy(&v, p, sizeof(v));
	return le16_to_cpu(v);
}

static inline u32 get_unaligned_le32(const void *p)
{
	u32 v;
	memcpy(&v, p, sizeof(v));
	return le32_to_cpu(v);
}

static inline u64 get_unaligned_le64(const void *p)
{
	u64 v;
	memcpy(&v, p, sizeof(v));
	return le64_to_cpu(v);
}

static inline u16 get_unaligned_be16(const void *p)
{
	u16 v;
	memcpy(&v, p, sizeof(v));
	return be16_to_cpu(v);
}

static inline u32 get_unaligned_be32(const void *p)
{
	u32 v;
	memcpy(&v, p, sizeof(v));
	return be32_to_cpu(v);
}

static inline u64 get_unaligned_be64(const void *p)
{
	u64 v;
	memcpy(&v, p, sizeof(v));
	return be64_to_cpu(v);
}

static inline void put_unaligned_le16(u16 val, void *p)
{
	__le16 v = cpu_to_le16(val);
	memcpy(p, &v, sizeof(v));
}

static inline void put_unaligned_le32(u32 val, void *p)
{
	__le32 v = cpu_to_le32(val);
	memcpy(p, &v, sizeof(v));
}

static inline void put_unaligned_le64(u64 val, void *p)
{
	__le64 v = cpu_to_le64(val);
	memcpy(p, &v, sizeof(v));
}

static inline void put_unaligned_be16(u16 val, void *p)
{
	__be16 v = cpu_to_be16(val);
	memcpy(p, &v, sizeof(v));
}

static inline void put_unaligned_be32(u32 val, void *p)
{
	__be32 v = cpu_to_be32(val);
	memcpy(p, &v, sizeof(v));
}

static inline void put_unaligned_be64(u64 val, void *p)
{
	__be64 v = cpu_to_be64(val);
	memcpy(p, &v, sizeof(v));
}

static inline u32 get_unaligned_le24(const void *p)
{
	const u8 *b = (const u8 *)p;
	return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16);
}

static inline void put_unaligned_le24(u32 val, void *p)
{
	u8 *b = (u8 *)p;
	b[0] = (u8)(val & 0xff);
	b[1] = (u8)((val >> 8) & 0xff);
	b[2] = (u8)((val >> 16) & 0xff);
}

#endif /* _LINUX_UNALIGNED_H */
