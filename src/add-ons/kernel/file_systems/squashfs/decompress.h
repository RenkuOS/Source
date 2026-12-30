/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef DECOMPRESS_H
#define DECOMPRESS_H


#include <SupportDefs.h>


// Decodes one complete block into output and fails with B_BAD_DATA on any
// input that does not fit, so damaged data cannot overrun a buffer.
status_t lzo1x_decompress(const uint8* input, size_t inputLength,
	uint8* output, size_t capacity, size_t* _outputLength);


#endif	// DECOMPRESS_H
