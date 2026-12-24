/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Decoding of HEIC images: the container by HEIFReader, the HEVC pictures
 * by the hevc.js decoder (src/libs/hevc), then the conversion to B_RGBA32.
 */
#ifndef HEIC_DECODER_H
#define HEIC_DECODER_H

#include <SupportDefs.h>

#include <new>
#include <utility>


// An image held as rows of bytes: 4 per pixel (B, G, R, A, as B_RGBA32
// is in memory) or 1 per pixel (an alpha plane).
struct HEICImage {
	uint8*	bits;
	uint32	width;
	uint32	height;
	uint32	channels;

	HEICImage() : bits(NULL), width(0), height(0), channels(0) {}
	~HEICImage() { delete[] bits; }

	bool Allocate(uint32 newWidth, uint32 newHeight, uint32 newChannels)
	{
		delete[] bits;
		width = newWidth;
		height = newHeight;
		channels = newChannels;
		bits = new (std::nothrow) uint8[(size_t)width * height * channels];
		return bits != NULL;
	}

	void Swap(HEICImage& other)
	{
		std::swap(bits, other.bits);
		std::swap(width, other.width);
		std::swap(height, other.height);
		std::swap(channels, other.channels);
	}
};


// Decodes the primary image of a HEIC file, with its alpha plane and its
// transformations (clean aperture, rotation, mirroring), into 4 bytes per
// pixel in B_RGBA32 order. Images over 64 Mi pixels are refused.
status_t decode_heic(const uint8* data, size_t size, HEICImage& image);

// The size decode_heic gives the image, from the container alone.
status_t heic_size(const uint8* data, size_t size, uint32* width,
	uint32* height);


#endif	// HEIC_DECODER_H
