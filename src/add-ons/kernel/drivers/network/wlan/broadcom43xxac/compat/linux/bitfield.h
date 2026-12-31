/* SPDX-License-Identifier: MIT */
#ifndef _LINUX_BITFIELD_H
#define _LINUX_BITFIELD_H

#include <linux/types.h>
#include <linux/bits.h>

#define __bf_shf(x) (__builtin_ffsll(x) - 1)

#define FIELD_MAX(_mask) \
	((typeof(_mask))((_mask) >> __bf_shf(_mask)))

#define FIELD_PREP(_mask, _val) \
	(((typeof(_mask))(_val) << __bf_shf(_mask)) & (_mask))

#define FIELD_GET(_mask, _reg) \
	((typeof(_mask))(((_reg) & (_mask)) >> __bf_shf(_mask)))

#define le16_encode_bits(v, field) cpu_to_le16(FIELD_PREP(field, v))
#define le32_encode_bits(v, field) cpu_to_le32(FIELD_PREP(field, v))
#define le16_get_bits(v, field)    FIELD_GET(field, le16_to_cpu(v))
#define le32_get_bits(v, field)    FIELD_GET(field, le32_to_cpu(v))

#define u32_encode_bits(v, field)  FIELD_PREP(field, v)
#define u32_get_bits(v, field)     FIELD_GET(field, v)
#define u16_encode_bits(v, field)  FIELD_PREP(field, v)
#define u16_get_bits(v, field)     FIELD_GET(field, v)
#define u8_encode_bits(v, field)   FIELD_PREP(field, v)
#define u8_get_bits(v, field)      FIELD_GET(field, v)

#endif /* _LINUX_BITFIELD_H */
