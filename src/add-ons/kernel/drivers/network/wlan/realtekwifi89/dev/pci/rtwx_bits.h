/*
 * Copyright 2026, Dru Satori, dru@druware.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef _RTWX_BITS_H_
#define _RTWX_BITS_H_


/*!	The bit helpers of Linux that the register definitions taken from rtw89
	are written with, so that they keep the shape they have there. Masks
	are 32 bits wide.
*/

#ifndef BIT
#define BIT(n)				(1U << (n))
#endif
#define GENMASK(high, low)	((~0U >> (31 - (high))) & (~0U << (low)))
#define FIELD_GET(mask, value) \
	(((value) & (mask)) >> __builtin_ctz(mask))
#define FIELD_PREP(mask, value) \
	(((uint32_t)(value) << __builtin_ctz(mask)) & (mask))


#endif	/* _RTWX_BITS_H_ */
