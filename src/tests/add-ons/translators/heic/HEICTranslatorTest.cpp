/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Tests of the HEIC translator's reader and decoder, without the
 * Translation Kit: real files decode to the picture they were made from,
 * transformations included, the size the header gives is the decoded size,
 * and damaged files and files made to take long are refused.
 */


#include "HEICDecoder.h"
#include "HEIFReader.h"

#include <OS.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "samples.h"


static int sFailures = 0;
static int sTests = 0;

#define CHECK(cond) \
	do { \
		sTests++; \
		if (!(cond)) { \
			printf("  FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


// The gradient the samples were made from, R, G and B at (x, y).
static void
gradient_pixel(int x, int y, int rgb[3])
{
	rgb[0] = x * 255 / 63;
	rgb[1] = y * 255 / 47;
	rgb[2] = (x + y) * 255 / 110;
}


// Decodes a sample and compares it with the gradient it was made from, as
// the transformation maps it, within the loss of the coding and the
// conversion to RGB. The size from the header must be the decoded size.
static void
test_decode(const char* name, const uint8* file, size_t size, uint32 width,
	uint32 height, bool rotated)
{
	printf("%s\n", name);
	HEICImage image;
	CHECK(decode_heic(file, size, image) == B_OK);
	CHECK(image.width == width && image.height == height);
	if (image.width != width || image.height != height)
		return;

	int worst = 0;
	int64 sum = 0;
	for (uint32 row = 0; row < height; row++) {
		for (uint32 column = 0; column < width; column++) {
			// the rotated sample is the 40x30 window at (15, 7), turned:
			// output (column, row) comes from window (39 - row, column)
			int rgb[3];
			if (rotated)
				gradient_pixel(15 + 39 - row, 7 + column, rgb);
			else
				gradient_pixel(column, row, rgb);
			// B_RGBA32 is B, G, R, A in memory
			const uint8* pixel = image.bits + ((size_t)row * width + column) * 4;
			const int got[4] = { pixel[2], pixel[1], pixel[0], pixel[3] };
			const int want[4] = { rgb[0], rgb[1], rgb[2], 255 };
			for (int c = 0; c < 4; c++) {
				int difference = abs(got[c] - want[c]);
				worst = std::max(worst, difference);
				sum += difference;
			}
		}
	}
	double mean = (double)sum / ((size_t)width * height * 4);
	printf("  difference from the source: largest %d, mean %.2f\n", worst,
		mean);
	CHECK(worst <= 16 && mean <= 2);

	uint32 headerWidth;
	uint32 headerHeight;
	CHECK(heic_size(file, size, &headerWidth, &headerHeight) == B_OK);
	CHECK(headerWidth == width && headerHeight == height);
}


// Every file cut short is refused, and nothing reads past its end (the copy
// is exactly as long as the cut).
static void
test_truncated(const uint8* file, size_t size)
{
	printf("truncated files\n");
	int decoded = 0;
	for (size_t length = 0; length < size; length++) {
		std::vector<uint8> copy(file, file + length);
		HEICImage image;
		if (decode_heic(copy.data(), copy.size(), image) == B_OK)
			decoded++;
	}
	printf("  %d of %zu decoded\n", decoded, size);
	CHECK(decoded == 0);
}


// The size from the header needs no decoding, so it is far faster than the
// picture.
static void
test_header_only(const uint8* file, size_t size)
{
	printf("header only\n");
	bigtime_t start = system_time();
	uint32 width;
	uint32 height;
	for (int i = 0; i < 100; i++)
		heic_size(file, size, &width, &height);
	bigtime_t sizeTime = system_time() - start;
	start = system_time();
	for (int i = 0; i < 100; i++) {
		HEICImage image;
		decode_heic(file, size, image);
	}
	bigtime_t decodeTime = system_time() - start;
	printf("  100 sizes in %lld us, 100 decodes in %lld us\n",
		(long long)sizeTime, (long long)decodeTime);
	CHECK(sizeTime * 10 < decodeTime);
}


// #pragma mark - files made here


typedef std::vector<uint8> Bytes;


static void
put(Bytes& bytes, uint32 value, int size)
{
	while (size-- > 0)
		bytes.push_back((uint8)(value >> (size * 8)));
}


static void
put(Bytes& bytes, const Bytes& other)
{
	bytes.insert(bytes.end(), other.begin(), other.end());
}


// A box; a full box has version and flags, all 0, in front of its payload.
static Bytes
box(const char* type, const Bytes& payload, bool full = false)
{
	Bytes bytes;
	put(bytes, 8 + (full ? 4 : 0) + payload.size(), 4);
	bytes.insert(bytes.end(), type, type + 4);
	if (full)
		put(bytes, 0, 4);
	put(bytes, payload);
	return bytes;
}


// A HEIF file with a grid (item 1) of columns x columns tiles, all of them
// item 2, which holds "tile". The properties are those of item 2; item 1 has
// none. More items and references can be added.
static Bytes
grid_file(uint32 columns, uint32 tileSize, const Bytes& tile,
	const std::vector<Bytes>& properties, uint32 moreItems = 0,
	uint32 moreReferences = 0)
{
	Bytes grid;
	put(grid, 0, 2);
	put(grid, columns - 1, 1);
	put(grid, columns - 1, 1);
	put(grid, columns * tileSize, 2);
	put(grid, columns * tileSize, 2);

	Bytes hdlr;
	put(hdlr, 0, 4);
	hdlr.insert(hdlr.end(), { 'p', 'i', 'c', 't' });
	put(hdlr, 0, 4);
	Bytes pitm;
	put(pitm, 1, 2);

	Bytes iinf;
	put(iinf, 2 + moreItems, 2);
	for (uint32 id = 1; id <= 2 + moreItems; id++) {
		Bytes infe = { 2, 0, 0, 0 };
		put(infe, id, 2);
		put(infe, 0, 2);
		const char* type = id == 1 ? "grid" : "hvc1";
		infe.insert(infe.end(), type, type + 4);
		put(iinf, box("infe", infe));
	}

	// iloc version 1, everything in idat
	Bytes iloc = { 1, 0, 0, 0, 0x44, 0 };
	put(iloc, 2 + moreItems, 2);
	for (uint32 id = 1; id <= 2 + moreItems; id++) {
		put(iloc, id, 2);
		put(iloc, 1, 2);
		put(iloc, 0, 2);
		put(iloc, 1, 2);
		put(iloc, id == 1 ? 0 : grid.size(), 4);
		put(iloc, id == 1 ? grid.size() : tile.size(), 4);
	}

	Bytes iref;
	for (uint32 i = 0; i < moreReferences; i++) {
		// each says that item 3 describes itself
		Bytes cdsc;
		put(cdsc, 3, 2);
		put(cdsc, 1, 2);
		put(cdsc, 3, 2);
		put(iref, box("cdsc", cdsc));
	}
	Bytes dimg;
	put(dimg, 1, 2);
	put(dimg, columns * columns, 2);
	for (uint32 i = 0; i < columns * columns; i++)
		put(dimg, 2, 2);
	put(iref, box("dimg", dimg));

	Bytes ipco;
	Bytes ipma;
	put(ipma, 1, 4);
	put(ipma, 2, 2);
	put(ipma, properties.size(), 1);
	for (size_t i = 0; i < properties.size(); i++) {
		put(ipco, properties[i]);
		put(ipma, i + 1, 1);
	}
	Bytes iprp = box("ipco", ipco);
	put(iprp, box("ipma", ipma, true));

	Bytes idat = grid;
	put(idat, tile);

	Bytes meta = box("hdlr", hdlr, true);
	put(meta, box("pitm", pitm, true));
	put(meta, box("iinf", iinf, true));
	put(meta, box("iloc", iloc));
	put(meta, box("iref", iref, true));
	put(meta, box("iprp", iprp));
	put(meta, box("idat", idat));
	return box("meta", meta, true);
}


static Bytes
ispe_box(uint32 width, uint32 height)
{
	Bytes ispe;
	put(ispe, width, 4);
	put(ispe, height, 4);
	return box("ispe", ispe, true);
}


// A property box of the gradient sample's picture.
static Bytes
gradient_property(const char* name, uint32 type)
{
	HEIFReader reader;
	Bytes payload;
	if (reader.Parse(kGradient, sizeof(kGradient)) == B_OK) {
		const HEIFProperty* property = reader.FindProperty(
			reader.FindItem(reader.PrimaryItemID()), type);
		if (property != NULL)
			payload.assign(property->data, property->data + property->size);
	}
	CHECK(!payload.empty());
	return box(name, payload);
}


// Its coded picture, of 64 x 64 samples (a clean aperture makes it 64 x 48).
static Bytes
gradient_data()
{
	HEIFReader reader;
	Bytes bytes;
	uint8* data;
	size_t size;
	if (reader.Parse(kGradient, sizeof(kGradient)) == B_OK
		&& reader.ItemData(reader.FindItem(reader.PrimaryItemID()), &data,
			&size, sizeof(kGradient)) == B_OK) {
		bytes.assign(data, data + size);
		delete[] data;
	}
	CHECK(!bytes.empty());
	return bytes;
}


// The size of a tile is known from its SPS before it is decoded: tiles that
// show 64 x 64 samples of a picture of 2048 x 2048 are refused.
static void
test_large_tiles()
{
	printf("tiles larger than they say\n");
	Bytes hvcC(23);
	hvcC[21] = 3;		// lengths of 4 bytes; the parameter sets are in band
	Bytes tile(kCroppedTile, kCroppedTile + sizeof(kCroppedTile));
	Bytes file = grid_file(2, 64, tile,
		{ box("hvcC", hvcC), ispe_box(64, 64) });
	HEICImage image;
	CHECK(decode_heic(file.data(), file.size(), image) == B_BAD_DATA);
}


// Only version 0 of a grid is defined; the size of another is not read.
static void
test_grid_version()
{
	printf("grid version\n");
	Bytes hvcC = gradient_property("hvcC", HEIF_FOURCC('h', 'v', 'c', 'C'));
	Bytes file = grid_file(1, 64, gradient_data(),
		{ hvcC, ispe_box(64, 64) });
	uint32 width;
	uint32 height;
	HEICImage image;
	CHECK(heic_size(file.data(), file.size(), &width, &height) == B_OK);
	CHECK(decode_heic(file.data(), file.size(), image) == B_OK);

	// the grid is the first item in idat
	static const uint8 kIdat[4] = { 'i', 'd', 'a', 't' };
	Bytes::iterator idat = std::search(file.begin(), file.end(), kIdat,
		kIdat + 4);
	CHECK(file.end() - idat > 4);
	if (file.end() - idat <= 4)
		return;
	idat[4] = 1;
	CHECK(heic_size(file.data(), file.size(), &width, &height)
		== B_NOT_SUPPORTED);
	CHECK(decode_heic(file.data(), file.size(), image) == B_NOT_SUPPORTED);
}


// A colr box of type nclx counts, also with an ICC profile after it.
static void
test_two_colors()
{
	printf("nclx and ICC colour boxes\n");
	Bytes hvcC = gradient_property("hvcC", HEIF_FOURCC('h', 'v', 'c', 'C'));
	Bytes tile = gradient_data();
	// full range with matrix 0 is refused for 4:2:0, so it tells whether the
	// box was used
	Bytes nclx = { 'n', 'c', 'l', 'x', 0, 1, 0, 13, 0, 0, 0x80 };
	Bytes icc = { 'p', 'r', 'o', 'f', 0, 0, 0, 0, 0, 0, 0, 0 };
	Bytes ispe = ispe_box(64, 64);
	HEICImage image;
	Bytes file = grid_file(1, 64, tile, { hvcC, ispe, box("colr", icc) });
	CHECK(decode_heic(file.data(), file.size(), image) == B_OK);
	file = grid_file(1, 64, tile, { hvcC, ispe, box("colr", nclx) });
	CHECK(decode_heic(file.data(), file.size(), image) == B_NOT_SUPPORTED);
	file = grid_file(1, 64, tile,
		{ hvcC, ispe, box("colr", nclx), box("colr", icc) });
	CHECK(decode_heic(file.data(), file.size(), image) == B_NOT_SUPPORTED);
}


// The time to find items and references does not grow with their number
// squared.
static void
test_many_items()
{
	printf("many items and references\n");
	Bytes hvcC = gradient_property("hvcC", HEIF_FOURCC('h', 'v', 'c', 'C'));
	Bytes file = grid_file(1, 64, gradient_data(), { hvcC, ispe_box(64, 64) },
		65000, 1000000);
	bigtime_t start = system_time();
	HEICImage image;
	CHECK(decode_heic(file.data(), file.size(), image) == B_OK);
	bigtime_t time = system_time() - start;
	printf("  65002 items, 1000001 references: %lld us\n", (long long)time);
	CHECK(time < 2000000);
}


int
main()
{
	test_decode("gradient", kGradient, sizeof(kGradient), 64, 48, false);
	test_decode("clean aperture and rotation", kRotated, sizeof(kRotated),
		30, 40, true);
	test_truncated(kGradient, sizeof(kGradient));
	test_header_only(kGradient, sizeof(kGradient));
	test_large_tiles();
	test_grid_version();
	test_two_colors();
	test_many_items();

	printf("%d checks, %d failed\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
