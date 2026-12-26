/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Decoding of HEIC images (reading only): the container is read by
 * HEIFReader, the HEVC pictures are decoded by the hevc.js decoder
 * (src/libs/hevc) and converted to B_RGBA32 here.
 */

#include "HEICDecoder.h"
#include "HEIFReader.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <utility>
#include <vector>

#include "decoding/decoder.h"


// the image is held up to three times while it is decoded and transformed,
// so the size from a file's header must not be trusted without limit
static const uint64 kMaxPixels = 64 * 1024 * 1024;
static const size_t kMaxItemSize = 256 * 1024 * 1024;

// what the tiles of a grid may take together beyond the size of the file:
// each has a copy of the parameter sets, and tiles can share their data
static const uint64 kMaxSharedData = 64 * 1024 * 1024;

static const uint32 kTypeHVC1 = HEIF_FOURCC('h', 'v', 'c', '1');
static const uint32 kTypeGrid = HEIF_FOURCC('g', 'r', 'i', 'd');


namespace {

typedef HEICImage Image;


// The colour description from a "colr" box of type nclx, if there is one;
// it takes precedence over the one in the HEVC stream.
struct ColorInfo {
	bool	present;
	int		matrix;
	bool	fullRange;
};


// One decoded HEVC picture; the decoder owns its samples.
struct DecodedPicture {
	hevc::Decoder			decoder;
	const hevc::Picture*	picture;

	// one thread: a still picture or a tile is small, and a grid decodes
	// many of them one after the other
	DecodedPicture() : decoder(1), picture(NULL) {}
};


uint32
read_be(const uint8* data, uint32 bytes)
{
	uint32 value = 0;
	for (uint32 i = 0; i < bytes; i++)
		value = value << 8 | data[i];
	return value;
}


// The size in the item's "ispe" property, or false if it has none.
bool
item_size(const HEIFReader& reader, const HEIFItem* item, uint32* _width,
	uint32* _height)
{
	const HEIFProperty* ispe = reader.FindProperty(item,
		HEIF_FOURCC('i', 's', 'p', 'e'));
	if (ispe == NULL || ispe->size < 12)
		return false;
	*_width = read_be(ispe->data + 4, 4);
	*_height = read_be(ispe->data + 8, 4);
	return true;
}


// An item can have two colr boxes, one of type nclx and an ICC profile, in
// any order.
ColorInfo
item_color(const HEIFReader& reader, const HEIFItem* item)
{
	ColorInfo info;
	info.present = false;
	info.matrix = 2;		// unspecified
	info.fullRange = false;
	const HEIFProperty* colr;
	for (uint32 i = 0; (colr = reader.PropertyAt(item, i)) != NULL; i++) {
		if (colr->type == HEIF_FOURCC('c', 'o', 'l', 'r') && colr->size >= 11
			&& read_be(colr->data, 4) == HEIF_FOURCC('n', 'c', 'l', 'x')) {
			info.present = true;
			info.matrix = read_be(colr->data + 8, 2);
			info.fullRange = (colr->data[10] & 0x80) != 0;
		}
	}
	return info;
}


// The largest coded size of a tile of the given size: the encoder fills it
// up to whole coding blocks, of at most 64 samples.
uint32
coded_size(uint32 size)
{
	return (size + 63) & ~(uint32)63;
}


// Appends a NAL unit with an Annex B start code.
void
append_nal(std::vector<uint8>& stream, const uint8* nal, size_t size)
{
	static const uint8 kStartCode[4] = { 0, 0, 0, 1 };
	stream.insert(stream.end(), kStartCode, kStartCode + 4);
	stream.insert(stream.end(), nal, nal + size);
}


// The item as an Annex B stream: the parameter sets of its hvcC record,
// then its NAL units, which the item holds with a length in front of each.
status_t
annex_b_stream(const uint8* hvcC, size_t hvcCSize, const uint8* data,
	size_t size, std::vector<uint8>& stream)
{
	if (hvcCSize < 23)
		return B_BAD_DATA;
	uint32 lengthSize = (hvcC[21] & 3) + 1;
	if (lengthSize == 3)
		return B_BAD_DATA;

	size_t position = 23;
	for (uint32 array = 0; array < hvcC[22]; array++) {
		if (hvcCSize - position < 3)
			return B_BAD_DATA;
		uint32 count = read_be(hvcC + position + 1, 2);
		position += 3;
		for (uint32 i = 0; i < count; i++) {
			if (hvcCSize - position < 2)
				return B_BAD_DATA;
			uint32 length = read_be(hvcC + position, 2);
			position += 2;
			if (hvcCSize - position < length)
				return B_BAD_DATA;
			append_nal(stream, hvcC + position, length);
			position += length;
		}
	}

	position = 0;
	while (position < size) {
		if (size - position < lengthSize)
			return B_BAD_DATA;
		uint32 length = read_be(data + position, lengthSize);
		position += lengthSize;
		if (length == 0 || size - position < length)
			return B_BAD_DATA;
		append_nal(stream, data + position, length);
		position += length;
	}
	return B_OK;
}


// Decodes one HEVC-coded item, whose coded picture is at most maxWidth x
// maxHeight (0: the limits of the HEVC levels). Its data is taken off
// "budget", the bytes that may still be decoded. The caller deletes the
// decoded picture.
status_t
decode_hevc(const HEIFReader& reader, const HEIFItem* item, uint32 maxWidth,
	uint32 maxHeight, uint64& budget, DecodedPicture** _decoded)
{
	const HEIFProperty* hvcC = reader.FindProperty(item,
		HEIF_FOURCC('h', 'v', 'c', 'C'));
	if (hvcC == NULL || hvcC->size >= budget)
		return B_BAD_DATA;
	budget -= hvcC->size;

	uint8* data;
	size_t size;
	status_t status = reader.ItemData(item, &data, &size,
		(size_t)std::min(budget, (uint64)kMaxItemSize));
	if (status != B_OK)
		return status;
	budget -= size;

	// the decoder reports broken streams and failed allocations with
	// exceptions, its constructor included
	DecodedPicture* decoded = NULL;
	try {
		decoded = new DecodedPicture;
		decoded->decoder.set_still_picture(maxWidth, maxHeight);
		std::vector<uint8> stream;
		status = annex_b_stream(hvcC->data, hvcC->size, data, size, stream);
		if (status == B_OK) {
			status = B_BAD_DATA;
			if (decoded->decoder.decode(stream.data(), stream.size())
					== hevc::DecodeStatus::OK) {
				std::vector<hevc::Picture*> pictures
					= decoded->decoder.output_pictures();
				if (!pictures.empty()) {
					decoded->picture = pictures[0];
					status = B_OK;
				}
			}
		}
	} catch (const std::bad_alloc&) {
		status = B_NO_MEMORY;
	} catch (...) {
		status = B_BAD_DATA;
	}
	delete[] data;
	if (status != B_OK) {
		delete decoded;
		return status;
	}
	*_decoded = decoded;
	return B_OK;
}


// Kr and Kb of the matrix_coefficients of ITU-T H.273; unspecified and
// unknown ones are taken as BT.601
void
matrix_weights(int matrix, double& kr, double& kb)
{
	switch (matrix) {
		case 1:
			kr = 0.2126;
			kb = 0.0722;
			break;
		case 4:
			kr = 0.30;
			kb = 0.11;
			break;
		case 7:
			kr = 0.212;
			kb = 0.087;
			break;
		case 9:
		case 10:
			kr = 0.2627;
			kb = 0.0593;
			break;
		default:
			kr = 0.299;
			kb = 0.114;
			break;
	}
}


inline uint8
clamp8(int64 value)
{
	return value < 0 ? 0 : value > 255 ? 255 : (uint8)value;
}


// The size of the conformance window of a decoded picture.
void
picture_size(const hevc::Picture& picture, uint32* _width, uint32* _height)
{
	int width = picture.pic_width_in_luma - picture.conf_win_left
		- picture.conf_win_right;
	int height = picture.pic_height_in_luma - picture.conf_win_top
		- picture.conf_win_bottom;
	*_width = width > 0 ? width : 0;
	*_height = height > 0 ? height : 0;
}


// Converts a decoded picture (its conformance window) and puts it into the
// image at (left, top), clipped to the image. T is the sample type.
template<typename T>
status_t
put_samples(const hevc::Picture& picture, const ColorInfo& color,
	Image& image, uint32 left, uint32 top)
{
	uint32 width;
	uint32 height;
	picture_size(picture, &width, &height);
	if (width == 0 || height == 0)
		return B_BAD_DATA;
	uint32 copyWidth = left < image.width ? image.width - left : 0;
	uint32 copyHeight = top < image.height ? image.height - top : 0;
	if (copyWidth > width)
		copyWidth = width;
	if (copyHeight > height)
		copyHeight = height;

	const T* luma = picture.plane<T>(0);
	int lumaStride = picture.stride[0];
	int lumaDepth = picture.bit_depth_luma;
	int x0 = picture.conf_win_left;
	int y0 = picture.conf_win_top;

	if (image.channels == 1) {
		// an alpha plane: the luma samples, scaled to 8 bits
		for (uint32 y = 0; y < copyHeight; y++) {
			const T* source = luma + (size_t)(y0 + y) * lumaStride + x0;
			uint8* target = image.bits + (size_t)(top + y) * image.width + left;
			for (uint32 x = 0; x < copyWidth; x++)
				target[x] = (uint8)(source[x] >> (lumaDepth - 8));
		}
		return B_OK;
	}

	int matrix = color.present ? color.matrix : picture.matrix_coeffs;
	bool fullRange = color.present ? color.fullRange
		: picture.video_full_range;
	bool mono = picture.chroma_format == hevc::ChromaFormat::MONOCHROME;
	bool full444 = picture.chroma_format == hevc::ChromaFormat::YUV444;
	// matrix_coefficients 0: the planes hold G, B and R, not Y, Cb and Cr
	if (matrix == 0 && !mono && !full444)
		return B_NOT_SUPPORTED;

	// R, G and B in 8 bits from 16.16 fixed point; the chroma samples are
	// summed with a weight of 8 by the upsampling below
	static const int kShift = 16;
	static const int64 kHalf = (int64)1 << (kShift - 1);
	int chromaDepth = picture.bit_depth_chroma;
	double yScale = fullRange ? 255.0 / ((1 << lumaDepth) - 1)
		: 255.0 / (219 << (lumaDepth - 8));
	double cScale = fullRange ? 255.0 / ((1 << chromaDepth) - 1)
		: 255.0 / (224 << (chromaDepth - 8));
	int64 yOffset = fullRange ? 0 : 16 << (lumaDepth - 8);
	int64 cOffset = (int64)8 << (chromaDepth - 1);
	int64 cy = (int64)(yScale * (1 << kShift) + 0.5);

	int64 crToR = 0;
	int64 cbToG = 0;
	int64 crToG = 0;
	int64 cbToB = 0;
	int64 identity = 0;
	if (matrix == 0) {
		// G, B and R are all scaled like luma
		identity = (int64)(yScale * (1 << kShift) / 8 + 0.5);
	} else {
		double kr;
		double kb;
		matrix_weights(matrix, kr, kb);
		double kg = 1 - kr - kb;
		double scale = cScale * (1 << kShift) / 8;
		crToR = (int64)(2 * (1 - kr) * scale + 0.5);
		cbToB = (int64)(2 * (1 - kb) * scale + 0.5);
		cbToG = (int64)(2 * kb * (1 - kb) / kg * scale + 0.5);
		crToG = (int64)(2 * kr * (1 - kr) / kg * scale + 0.5);
	}

	int subWidth = hevc::SubWidthC(picture.chroma_format);
	int subHeight = hevc::SubHeightC(picture.chroma_format);
	const T* cb = mono ? NULL : picture.plane<T>(1);
	const T* cr = mono ? NULL : picture.plane<T>(2);
	int cbStride = picture.stride[1];
	int crStride = picture.stride[2];
	int chromaWidth = mono ? 0 : picture.width[1];
	int chromaHeight = mono ? 0 : picture.height[1];

	for (uint32 y = 0; y < copyHeight; y++) {
		int lumaY = y0 + y;
		const T* lumaRow = luma + (size_t)lumaY * lumaStride + x0;
		uint8* target = image.bits + ((size_t)(top + y) * image.width + left)
			* 4;

		if (mono) {
			for (uint32 x = 0; x < copyWidth; x++) {
				uint8 grey = clamp8((cy * (lumaRow[x] - yOffset) + kHalf)
					>> kShift);
				target[x * 4] = target[x * 4 + 1] = target[x * 4 + 2] = grey;
				target[x * 4 + 3] = 255;
			}
			continue;
		}

		// vertical: chroma between two rows of luma in 4:2:0 (weights 3
		// and 1), on the row otherwise (weight 4)
		int row0;
		int row1;
		int weight0;
		if (subHeight == 2) {
			row0 = lumaY >> 1;
			row1 = (lumaY & 1) == 0 ? row0 - 1 : row0 + 1;
			if (row1 < 0)
				row1 = 0;
			if (row1 >= chromaHeight)
				row1 = chromaHeight - 1;
			weight0 = 3;
		} else {
			row0 = row1 = lumaY;
			weight0 = 4;
		}
		int weight1 = 4 - weight0;
		const T* cb0 = cb + (size_t)row0 * cbStride;
		const T* cb1 = cb + (size_t)row1 * cbStride;
		const T* cr0 = cr + (size_t)row0 * crStride;
		const T* cr1 = cr + (size_t)row1 * crStride;

		for (uint32 x = 0; x < copyWidth; x++) {
			// horizontal: chroma sited with the even luma columns, so odd
			// columns take the mean of two (weights summing to 2)
			int lumaX = x0 + x;
			int column0 = lumaX / subWidth;
			int column1 = column0;
			if (subWidth == 2 && (lumaX & 1) != 0
				&& column0 + 1 < chromaWidth) {
				column1 = column0 + 1;
			}
			int64 cbSum = weight0 * (cb0[column0] + cb0[column1])
				+ weight1 * (cb1[column0] + cb1[column1]);
			int64 crSum = weight0 * (cr0[column0] + cr0[column1])
				+ weight1 * (cr1[column0] + cr1[column1]);
			int64 cbValue = cbSum - cOffset;
			int64 crValue = crSum - cOffset;

			uint8 red;
			uint8 green;
			uint8 blue;
			if (matrix == 0) {
				int64 offset = fullRange ? 0 : (int64)8 * yOffset;
				green = clamp8((cy * (lumaRow[x] - yOffset) + kHalf) >> kShift);
				blue = clamp8((identity * (cbSum - offset) + kHalf) >> kShift);
				red = clamp8((identity * (crSum - offset) + kHalf) >> kShift);
			} else {
				int64 lumaValue = cy * (lumaRow[x] - yOffset) + kHalf;
				red = clamp8((lumaValue + crToR * crValue) >> kShift);
				green = clamp8((lumaValue - cbToG * cbValue - crToG * crValue)
					>> kShift);
				blue = clamp8((lumaValue + cbToB * cbValue) >> kShift);
			}
			target[x * 4] = blue;
			target[x * 4 + 1] = green;
			target[x * 4 + 2] = red;
			target[x * 4 + 3] = 255;
		}
	}
	return B_OK;
}


status_t
put_picture(const hevc::Picture& picture, const ColorInfo& color,
	Image& image, uint32 left, uint32 top)
{
	if (picture.bit_depth_luma < 8 || picture.bit_depth_luma > 16
		|| picture.bit_depth_chroma < 8 || picture.bit_depth_chroma > 16) {
		return B_NOT_SUPPORTED;
	}
	if (picture.eight_bit)
		return put_samples<uint8>(picture, color, image, left, top);
	return put_samples<uint16>(picture, color, image, left, top);
}


// The size of an image item: an HEVC picture or a grid of them.
status_t
image_size(const HEIFReader& reader, const HEIFItem* item, uint32* _width,
	uint32* _height)
{
	if (item->type == kTypeHVC1) {
		if (!item_size(reader, item, _width, _height))
			return B_BAD_DATA;
	} else if (item->type == kTypeGrid) {
		uint8* data;
		size_t size;
		status_t status = reader.ItemData(item, &data, &size, 64);
		if (status != B_OK)
			return status;
		uint32 fieldSize = size >= 2 && (data[1] & 1) != 0 ? 4 : 2;
		if (size < 4 + 2 * fieldSize) {
			delete[] data;
			return B_BAD_DATA;
		}
		// 6.6.2.3.2: only version 0 is defined
		if (data[0] != 0) {
			delete[] data;
			return B_NOT_SUPPORTED;
		}
		*_width = read_be(data + 4, fieldSize);
		*_height = read_be(data + 4 + fieldSize, fieldSize);
		delete[] data;
	} else
		return B_NO_TRANSLATOR;

	if (*_width == 0 || *_height == 0
		|| (uint64)*_width * *_height > kMaxPixels) {
		return B_BAD_DATA;
	}
	return B_OK;
}


// Decodes an image item (an HEVC picture or a grid of them) of a file of
// fileSize bytes into the image, which must have the item's size.
status_t
decode_image(const HEIFReader& reader, const HEIFItem* item, uint64 fileSize,
	Image& image)
{
	ColorInfo color = item_color(reader, item);
	uint64 budget = fileSize + kMaxSharedData;
	DecodedPicture* decoded;

	if (item->type == kTypeHVC1) {
		// one picture, so without a limit from ispe: Apple's encoder codes a
		// small image in a much larger picture
		status_t status = decode_hevc(reader, item, 0, 0, budget, &decoded);
		if (status != B_OK)
			return status;
		uint32 width;
		uint32 height;
		picture_size(*decoded->picture, &width, &height);
		if (width < image.width || height < image.height)
			status = B_BAD_DATA;
		else
			status = put_picture(*decoded->picture, color, image, 0, 0);
		delete decoded;
		return status;
	}

	// a grid: rows x columns tiles of the same size, in reading order,
	// cropped to the output size
	uint8* data;
	size_t size;
	status_t status = reader.ItemData(item, &data, &size, 64);
	if (status != B_OK)
		return status;
	uint32 rows = size >= 4 ? data[2] + 1 : 0;
	uint32 columns = size >= 4 ? data[3] + 1 : 0;
	delete[] data;

	const HEIFReference* reference = reader.FindReference(item->id,
		HEIF_FOURCC('d', 'i', 'm', 'g'));
	if (rows == 0 || reference == NULL
		|| reference->targetCount != rows * columns) {
		return B_BAD_DATA;
	}
	uint32 tileCount = reference->targetCount;
	const uint32* tiles = reader.Targets(*reference);

	const HEIFItem* first = reader.FindItem(tiles[0]);
	uint32 tileWidth;
	uint32 tileHeight;
	// 6.6.2.3: only the last column and row may reach past the image. With
	// the size decode_hevc() gives the decoder for a tile, and the limit on
	// the coded size of all tiles, a small image cannot make it decode more
	// than a large one does.
	if (first == NULL || !item_size(reader, first, &tileWidth, &tileHeight)
		|| tileWidth == 0 || tileHeight == 0
		|| (uint64)tileWidth * tileHeight > kMaxPixels
		|| (uint64)tileWidth * columns < image.width
		|| (uint64)tileHeight * rows < image.height
		|| (uint64)tileWidth * (columns - 1) >= image.width
		|| (uint64)tileHeight * (rows - 1) >= image.height
		|| (uint64)coded_size(tileWidth) * coded_size(tileHeight) * tileCount
			> 2 * kMaxPixels) {
		return B_BAD_DATA;
	}

	for (uint32 i = 0; i < tileCount; i++) {
		const HEIFItem* tile = reader.FindItem(tiles[i]);
		if (tile == NULL || tile->type != kTypeHVC1)
			return B_BAD_DATA;
		uint32 left = (i % columns) * tileWidth;
		uint32 top = (i / columns) * tileHeight;
		if (left >= image.width || top >= image.height)
			continue;

		status = decode_hevc(reader, tile, coded_size(tileWidth),
			coded_size(tileHeight), budget, &decoded);
		if (status != B_OK)
			return status;
		ColorInfo tileColor = color.present ? color : item_color(reader, tile);
		uint32 width;
		uint32 height;
		picture_size(*decoded->picture, &width, &height);
		if (width != tileWidth || height != tileHeight)
			status = B_BAD_DATA;
		else {
			status = put_picture(*decoded->picture, tileColor, image, left,
				top);
		}
		delete decoded;
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


// The auxiliary alpha item of an image item, if it has one.
const HEIFItem*
alpha_item(const HEIFReader& reader, const HEIFItem* item)
{
	for (uint32 i = 0; i < reader.CountReferences(); i++) {
		const HEIFReference& reference = reader.ReferenceAt(i);
		if (reference.type != HEIF_FOURCC('a', 'u', 'x', 'l'))
			continue;
		const uint32* targets = reader.Targets(reference);
		const uint32* end = targets + reference.targetCount;
		if (std::find(targets, end, item->id) == end)
			continue;
		const HEIFItem* candidate = reader.FindItem(reference.from);
		if (candidate == NULL)
			continue;
		const HEIFProperty* auxC = reader.FindProperty(candidate,
			HEIF_FOURCC('a', 'u', 'x', 'C'));
		if (auxC == NULL || auxC->size < 5)
			continue;
		const char* type = (const char*)auxC->data + 4;
		size_t length = strnlen(type, auxC->size - 4);
		if ((length == strlen("urn:mpeg:hevc:2015:auxid:1")
				&& memcmp(type, "urn:mpeg:hevc:2015:auxid:1", length) == 0)
			|| (length == strlen("urn:mpeg:mpegB:cicp:systems:auxiliary:alpha")
				&& memcmp(type, "urn:mpeg:mpegB:cicp:systems:auxiliary:alpha",
					length) == 0)) {
			return candidate;
		}
	}
	return NULL;
}


// clap: the clean aperture, given as fractions around the centre, as a
// rectangle of a width x height image; false when it does not fit, and the
// image is then left whole.
bool
clean_aperture(const HEIFProperty* clap, uint32 width, uint32 height,
	uint32* _left, uint32* _top, uint32* _width, uint32* _height)
{
	if (clap->size < 32)
		return false;
	const uint8* data = clap->data;
	double values[4];
	for (int i = 0; i < 4; i++) {
		int32 numerator = (int32)read_be(data + i * 8, 4);
		uint32 denominator = read_be(data + i * 8 + 4, 4);
		if (denominator == 0)
			return false;
		// width and height are unsigned, the offsets signed
		values[i] = (i < 2 ? (double)(uint32)numerator : (double)numerator)
			/ denominator;
	}
	double left = values[2] + (width - 1) / 2.0 - (values[0] - 1) / 2.0;
	double top = values[3] + (height - 1) / 2.0 - (values[1] - 1) / 2.0;
	double cropLeft = floor(left + 0.5);
	double cropTop = floor(top + 0.5);
	double cropWidth = floor(values[0] + 0.5);
	double cropHeight = floor(values[1] + 0.5);
	if (cropLeft < 0 || cropTop < 0 || cropWidth < 1 || cropHeight < 1
		|| cropLeft + cropWidth > width || cropTop + cropHeight > height) {
		return false;
	}
	*_left = (uint32)cropLeft;
	*_top = (uint32)cropTop;
	*_width = (uint32)cropWidth;
	*_height = (uint32)cropHeight;
	return true;
}


void
apply_clean_aperture(const HEIFProperty* clap, Image& image)
{
	uint32 left;
	uint32 top;
	uint32 width;
	uint32 height;
	if (!clean_aperture(clap, image.width, image.height, &left, &top, &width,
			&height)) {
		return;
	}
	// in place: no row moves to a later position
	for (uint32 y = 0; y < height; y++) {
		memmove(image.bits + (size_t)y * width * image.channels,
			image.bits + ((size_t)(top + y) * image.width + left)
				* image.channels,
			(size_t)width * image.channels);
	}
	image.width = width;
	image.height = height;
}


// irot: rotate anti-clockwise by 90 degrees times the angle.
status_t
apply_rotation(const HEIFProperty* irot, Image& image)
{
	if (irot->size < 1)
		return B_OK;
	uint32 angle = irot->data[0] & 3;
	if (angle == 0)
		return B_OK;

	Image rotated;
	bool swap = angle != 2;
	if (!rotated.Allocate(swap ? image.height : image.width,
			swap ? image.width : image.height, 4)) {
		return B_NO_MEMORY;
	}
	const uint32* source = (const uint32*)image.bits;
	uint32* target = (uint32*)rotated.bits;
	uint32 width = image.width;
	uint32 height = image.height;
	for (uint32 y = 0; y < height; y++) {
		for (uint32 x = 0; x < width; x++) {
			uint32 pixel = source[(size_t)y * width + x];
			size_t position;
			if (angle == 1)			// 90 degrees anti-clockwise
				position = (size_t)(width - 1 - x) * height + y;
			else if (angle == 2)	// 180 degrees
				position = (size_t)(height - 1 - y) * width + (width - 1 - x);
			else					// 270 degrees anti-clockwise
				position = (size_t)x * height + (height - 1 - y);
			target[position] = pixel;
		}
	}
	image.Swap(rotated);
	return B_OK;
}


// imir: axis 0 swaps top and bottom, axis 1 left and right, as libheif
// and the files it is checked against read it.
void
apply_mirror(const HEIFProperty* imir, Image& image)
{
	if (imir->size < 1)
		return;
	uint32* pixels = (uint32*)image.bits;
	if ((imir->data[0] & 1) != 0) {
		for (uint32 y = 0; y < image.height; y++) {
			uint32* row = pixels + (size_t)y * image.width;
			for (uint32 x = 0; x < image.width / 2; x++) {
				uint32 pixel = row[x];
				row[x] = row[image.width - 1 - x];
				row[image.width - 1 - x] = pixel;
			}
		}
	} else {
		for (uint32 y = 0; y < image.height / 2; y++) {
			uint32* top = pixels + (size_t)y * image.width;
			uint32* bottom = pixels + (size_t)(image.height - 1 - y)
				* image.width;
			for (uint32 x = 0; x < image.width; x++) {
				uint32 pixel = top[x];
				top[x] = bottom[x];
				bottom[x] = pixel;
			}
		}
	}
}


}	// namespace


status_t
heic_size(const uint8* data, size_t size, uint32* _width, uint32* _height)
{
	HEIFReader reader;
	status_t status = reader.Parse(data, size);
	if (status != B_OK)
		return status;

	const HEIFItem* primary = reader.FindItem(reader.PrimaryItemID());
	uint32 width;
	uint32 height;
	status = image_size(reader, primary, &width, &height);
	if (status != B_OK)
		return status;

	// the transformations of decode_heic, on the size alone
	const HEIFProperty* property;
	for (uint32 i = 0; (property = reader.PropertyAt(primary, i)) != NULL;
			i++) {
		uint32 left;
		uint32 top;
		if (property->type == HEIF_FOURCC('c', 'l', 'a', 'p')) {
			clean_aperture(property, width, height, &left, &top, &width,
				&height);
		} else if (property->type == HEIF_FOURCC('i', 'r', 'o', 't')
			&& property->size >= 1 && (property->data[0] & 1) != 0) {
			std::swap(width, height);
		}
	}
	*_width = width;
	*_height = height;
	return B_OK;
}


status_t
decode_heic(const uint8* data, size_t size, HEICImage& image)
{
	HEIFReader reader;
	status_t status = reader.Parse(data, size);
	if (status != B_OK)
		return status;

	const HEIFItem* primary = reader.FindItem(reader.PrimaryItemID());
	uint32 width;
	uint32 height;
	status = image_size(reader, primary, &width, &height);
	if (status != B_OK)
		return status;
	if (!image.Allocate(width, height, 4))
		return B_NO_MEMORY;
	status = decode_image(reader, primary, size, image);
	if (status != B_OK)
		return status;

	// an alpha plane of the same size, if there is one
	const HEIFItem* alpha = alpha_item(reader, primary);
	uint32 alphaWidth;
	uint32 alphaHeight;
	if (alpha != NULL)
		status = image_size(reader, alpha, &alphaWidth, &alphaHeight);
	if (status == B_NO_MEMORY)
		return status;
	if (alpha != NULL && status == B_OK && alphaWidth == width
		&& alphaHeight == height) {
		Image plane;
		if (!plane.Allocate(width, height, 1))
			return B_NO_MEMORY;
		status = decode_image(reader, alpha, size, plane);
		if (status == B_NO_MEMORY)
			return status;
		// without a usable alpha plane, the image is opaque
		if (status == B_OK) {
			for (size_t i = 0; i < (size_t)width * height; i++)
				image.bits[i * 4 + 3] = plane.bits[i];
		}
	}
	status = B_OK;

	// the transformations, in the order of the item's properties
	const HEIFProperty* property;
	for (uint32 i = 0; (property = reader.PropertyAt(primary, i)) != NULL;
			i++) {
		if (property->type == HEIF_FOURCC('c', 'l', 'a', 'p'))
			apply_clean_aperture(property, image);
		else if (property->type == HEIF_FOURCC('i', 'r', 'o', 't'))
			status = apply_rotation(property, image);
		else if (property->type == HEIF_FOURCC('i', 'm', 'i', 'r'))
			apply_mirror(property, image);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


