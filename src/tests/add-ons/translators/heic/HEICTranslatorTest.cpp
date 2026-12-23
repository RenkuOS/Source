/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Tests of the HEIC translator's reader and decoder, without the
 * Translation Kit: real files decode to the picture they were made from,
 * transformations included, the size the header gives is the decoded size,
 * damaged files and files made to take long are refused, and written files
 * read back as what was written. The HEVC encoder gives the bitstreams of the
 * Go original (gen2brain/h265), and bitmap streams with a bad header are
 * refused.
 */


#include "HEICDecoder.h"
#include "HEICEncoder.h"
#include "HEIFReader.h"

#include <ByteOrder.h>
#include <DataIO.h>
#include <OS.h>
#include <TranslatorFormats.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <vector>

#include "encoder/encoder.h"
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


// Writes a picture with alpha, reads it back and compares, on one core and
// on all. White areas must stay white (an RDOQ overflow once made them grey).
static void
test_write(const char* name, uint32 width, uint32 height, bool white)
{
	printf("write %s\n", name);
	std::vector<uint8> bits((size_t)width * height * 4);
	for (uint32 y = 0; y < height; y++) {
		for (uint32 x = 0; x < width; x++) {
			uint8* pixel = bits.data() + ((size_t)y * width + x) * 4;
			int rgb[3] = { 255, 255, 255 };
			if (!white)
				gradient_pixel(x * 63 / (width - 1), y * 47 / (height - 1), rgb);
			pixel[0] = rgb[2];
			pixel[1] = rgb[1];
			pixel[2] = rgb[0];
			pixel[3] = x < width / 2 ? 255 : 128;
		}
	}

	std::vector<uint8> files[2];
	for (int allCores = 0; allCores < 2; allCores++) {
		CHECK(encode_heic(bits.data(), width, height, width * 4, true, 60,
			allCores != 0, files[allCores]) == B_OK);
		HEICImage image;
		CHECK(decode_heic(files[allCores].data(), files[allCores].size(),
			image) == B_OK);
		CHECK(image.width == width && image.height == height);
		if (image.width != width || image.height != height)
			continue;
		int worst = 0;
		int64 sum = 0;
		for (size_t i = 0; i < bits.size(); i++) {
			int difference = abs(image.bits[i] - bits[i]);
			worst = std::max(worst, difference);
			sum += difference;
		}
		double mean = (double)sum / bits.size();
		printf("  %s: %zu bytes, largest difference %d, mean %.2f\n",
			allCores ? "all cores" : "one core", files[allCores].size(), worst,
			mean);
		CHECK(worst <= (white ? 8 : 32) && mean <= 2);
	}
}


// A long, narrow picture gets a level that allows its width, and is a grid
// when its coded width, a multiple of 16, is too large for every level.
static void
test_levels()
{
	static const struct {
		uint32 width;
		uint32 height;
		uint32 type;
		uint8 level;
	} kCases[] = {
		{ 540, 40, HEIF_FOURCC('h', 'v', 'c', '1'), 60 },
		{ 6000, 40, HEIF_FOURCC('h', 'v', 'c', '1'), 150 },
		{ 40, 6000, HEIF_FOURCC('h', 'v', 'c', '1'), 150 },
		{ 16880, 16, HEIF_FOURCC('h', 'v', 'c', '1'), 180 },
		{ 16882, 16, HEIF_FOURCC('g', 'r', 'i', 'd'), 0 },
		{ 16888, 16, HEIF_FOURCC('g', 'r', 'i', 'd'), 0 },
	};

	printf("levels\n");
	for (const auto& test : kCases) {
		std::vector<uint8> bits(test.width * test.height * 4, 128);
		std::vector<uint8> file;
		CHECK(encode_heic(bits.data(), test.width, test.height,
			test.width * 4, false, 60, false, file) == B_OK);
		HEIFReader reader;
		CHECK(reader.Parse(file.data(), file.size()) == B_OK);
		const HEIFItem* item = reader.FindItem(reader.PrimaryItemID());
		CHECK(item != NULL && item->type == test.type);
		if (item != NULL && test.level != 0) {
			// general_level_idc of the hvcC record
			const HEIFProperty* hvcC = reader.FindProperty(item,
				HEIF_FOURCC('h', 'v', 'c', 'C'));
			CHECK(hvcC != NULL && hvcC->size > 12
				&& hvcC->data[12] == test.level);
		}
		HEICImage image;
		CHECK(decode_heic(file.data(), file.size(), image) == B_OK);
		CHECK(image.width == test.width && image.height == test.height);
	}
}


// The synthetic frame of the golden test: a wrapping ramp with noise, the
// same as in the tool that wrote the frames for the Go encoder.
static uint16
golden_sample(int plane, int x, int y, int depth)
{
	uint32 h = (uint32)x * 73856093u ^ (uint32)y * 19349663u
		^ (uint32)plane * 83492791u;
	h ^= h >> 13;
	h *= 0x5bd1e995u;
	h ^= h >> 15;
	uint32 value = ((uint32)x * 4 + (uint32)y * 3 + plane * 60 + (h & 31))
		& 255;
	return (uint16)(value << (depth - 8)
		| ((h >> 8) & ((1u << (depth - 8)) - 1)));
}


struct GoldenCase {
	int width;
	int height;
	hevc::encoder::Chroma chroma;
	int bitDepth;
	int qp;
	int threads;
	// FNV-1a of the Annex B stream (start code 00 00 00 01 before each NAL
	// unit) that the Go encoder writes for the frame, SAO off
	uint64 hash;
};


// The port must give the bitstreams of gen2brain/h265 commit 9f03ee7 with
// SAO off, byte for byte: a reviewer can recompute the hashes with the Go
// encoder. One case differs on purpose, see below.
static void
test_golden()
{
	using hevc::encoder::Chroma;
	static const GoldenCase kCases[] = {
		{ 96, 80, Chroma::k420, 8, 22, 1, 0xc296a8a414b8d62fULL },
		{ 96, 80, Chroma::k420, 8, 37, 1, 0x220976dd9317e20fULL },
		{ 96, 80, Chroma::k420, 8, 47, 1, 0x8bd96c375bdb55d5ULL },
		{ 96, 80, Chroma::k420, 10, 22, 1, 0xe2fc98f11b68e3b0ULL },
		{ 96, 80, Chroma::k420, 10, 37, 1, 0xb6215dedbf8af56bULL },
		{ 96, 80, Chroma::k420, 10, 47, 1, 0x13b0c21e7820c9fbULL },
		{ 96, 80, Chroma::k420, 12, 22, 1, 0x1ac48266610f9785ULL },
		{ 96, 80, Chroma::k420, 12, 37, 1, 0x0675b422967a0a85ULL },
		{ 96, 80, Chroma::k420, 12, 47, 1, 0x525f626e0a254118ULL },
		{ 96, 80, Chroma::k422, 8, 22, 1, 0xf64607a25520f9a4ULL },
		{ 96, 80, Chroma::k422, 8, 37, 1, 0x751c00f8c0541a4dULL },
		{ 96, 80, Chroma::k422, 8, 47, 1, 0x88cd2825da2a71a3ULL },
		{ 96, 80, Chroma::k422, 10, 22, 1, 0xadd8bf71fa80bffbULL },
		{ 96, 80, Chroma::k422, 10, 37, 1, 0xa262b01652ab00bdULL },
		{ 96, 80, Chroma::k422, 10, 47, 1, 0x021169296fcbd9a4ULL },
		{ 96, 80, Chroma::k422, 12, 22, 1, 0x2b5b3fd6b384dc6fULL },
		{ 96, 80, Chroma::k422, 12, 37, 1, 0x87fa7880f40671bfULL },
		{ 96, 80, Chroma::k422, 12, 47, 1, 0xfafdfdfd8feb6bf4ULL },
		{ 96, 80, Chroma::k444, 8, 22, 1, 0x459813f44e0b661cULL },
		{ 96, 80, Chroma::k444, 8, 37, 1, 0xdbd7d4e83f86756cULL },
		{ 96, 80, Chroma::k444, 8, 47, 1, 0x2ed732a9274baf85ULL },
		{ 96, 80, Chroma::k444, 10, 22, 1, 0x8a489b45f7acc6c0ULL },
		{ 96, 80, Chroma::k444, 10, 37, 1, 0xccf3bca013fd4a4cULL },
		{ 96, 80, Chroma::k444, 10, 47, 1, 0x066a761dea26d948ULL },
		{ 96, 80, Chroma::k444, 12, 22, 1, 0x53364634c752c663ULL },
		{ 96, 80, Chroma::k444, 12, 37, 1, 0x9a0c63bbb4047cefULL },
		{ 96, 80, Chroma::k444, 12, 47, 1, 0x593563c6f3142f0fULL },
		{ 96, 80, Chroma::kMono, 8, 22, 1, 0x8b44d2d140706ae6ULL },
		{ 96, 80, Chroma::kMono, 8, 37, 1, 0xd97ba62095a84a37ULL },
		{ 96, 80, Chroma::kMono, 8, 47, 1, 0x4eeb52bd03303537ULL },
		// The Go encoder gives 0xfd799f00f506b1e8 here: its RDOQ costs wrap
		// around, which the commit "keep the RDOQ costs from wrapping
		// around" stopped.
		{ 96, 80, Chroma::kMono, 10, 22, 1, 0xbec8c012c069b461ULL },
		{ 96, 80, Chroma::kMono, 10, 37, 1, 0x69c68687a3176635ULL },
		{ 96, 80, Chroma::kMono, 10, 47, 1, 0xa4a813e369d03c4fULL },
		{ 96, 80, Chroma::kMono, 12, 22, 1, 0x9a41bb70eb2a724cULL },
		{ 96, 80, Chroma::kMono, 12, 37, 1, 0x0d1501a152ebcb89ULL },
		{ 96, 80, Chroma::kMono, 12, 47, 1, 0x73de0bf30bd7b179ULL },
		// a wavefront: the Go encoder with Threads(2); 3 threads must give
		// the same stream
		{ 200, 136, Chroma::k420, 8, 27, 2, 0x65ff693fe558e3fdULL },
		{ 200, 136, Chroma::k420, 8, 27, 3, 0x65ff693fe558e3fdULL },
	};

	printf("golden bitstreams\n");
	for (const GoldenCase& test : kCases) {
		int shiftW = test.chroma == Chroma::k420
			|| test.chroma == Chroma::k422 ? 1 : 0;
		int shiftH = test.chroma == Chroma::k420 ? 1 : 0;
		int planes = test.chroma == Chroma::kMono ? 1 : 3;
		std::vector<uint16> samples[3];
		std::vector<uint8> bytes[3];
		for (int p = 0; p < planes; p++) {
			int w = p ? test.width >> shiftW : test.width;
			int h = p ? test.height >> shiftH : test.height;
			for (int y = 0; y < h; y++) {
				for (int x = 0; x < w; x++) {
					uint16 v = golden_sample(p, x, y, test.bitDepth);
					samples[p].push_back(v);
					bytes[p].push_back((uint8)v);
				}
			}
		}

		hevc::encoder::Options options;
		options.width = test.width;
		options.height = test.height;
		options.qp = test.qp;
		options.chroma = test.chroma;
		options.bitDepth = test.bitDepth;
		options.threads = test.threads;
		// the colour description the Go tool was given
		options.color.primaries = 1;
		options.color.transfer = 13;
		options.color.matrix = 6;
		options.color.fullRange = true;
		hevc::encoder::Frame frame;
		frame.strideY = test.width;
		frame.strideC = test.width >> shiftW;
		if (test.bitDepth > 8) {
			frame.y16 = samples[0].data();
			if (planes == 3) {
				frame.cb16 = samples[1].data();
				frame.cr16 = samples[2].data();
			}
		} else {
			frame.y = bytes[0].data();
			if (planes == 3) {
				frame.cb = bytes[1].data();
				frame.cr = bytes[2].data();
			}
		}

		std::vector<hevc::encoder::NalUnit> nals;
		CHECK(hevc::encoder::encode_picture(options, frame, nals));
		uint64 hash = 0xcbf29ce484222325ULL;
		auto add = [&](uint8 byte) {
			hash = (hash ^ byte) * 0x100000001b3ULL;
		};
		for (const hevc::encoder::NalUnit& nal : nals) {
			for (uint8 byte : { 0, 0, 0, 1 })
				add(byte);
			for (uint8 byte : hevc::encoder::marshal_nal(nal))
				add(byte);
		}
		if (hash != test.hash) {
			printf("  %dx%d chroma %d, %d bits, QP %d, %d threads: hash "
				"%016llx\n", test.width, test.height, (int)test.chroma,
				test.bitDepth, test.qp, test.threads,
				(unsigned long long)hash);
		}
		CHECK(hash == test.hash);
	}
}


// Writes a translator bitmap stream: the header in big endian, then the rows.
static void
bitmap_stream(BMallocIO& stream, float right, float bottom, uint32 rowBytes,
	color_space colors, uint32 dataSize, const uint8* bits, size_t size)
{
	TranslatorBitmap header;
	header.magic = B_TRANSLATOR_BITMAP;
	header.bounds.Set(0, 0, right, bottom);
	header.rowBytes = rowBytes;
	header.colors = colors;
	header.dataSize = dataSize;
	swap_data(B_UINT32_TYPE, &header, sizeof(header), B_SWAP_HOST_TO_BENDIAN);
	stream.Write(&header, sizeof(header));
	stream.Write(bits, size);
	stream.Seek(0, SEEK_SET);
}


// encode_bitmap, the translator's writer: colour spaces it takes give the
// picture, bad headers are refused before anything is allocated.
static void
test_stream()
{
	printf("bitmap streams\n");
	const uint32 width = 40;
	const uint32 height = 24;
	std::vector<uint8> bgra(width * height * 4);
	for (uint32 i = 0; i < width * height; i++) {
		int rgb[3];
		gradient_pixel(i % width * 63 / (width - 1),
			i / width * 47 / (height - 1), rgb);
		bgra[i * 4] = rgb[2];
		bgra[i * 4 + 1] = rgb[1];
		bgra[i * 4 + 2] = rgb[0];
		bgra[i * 4 + 3] = 255;
	}

	// every colour space it takes, with 8 bytes of padding a row
	struct { color_space colors; uint32 pixelBytes; } kSpaces[] = {
		{ B_RGB32, 4 }, { B_RGBA32, 4 }, { B_RGB32_BIG, 4 },
		{ B_RGBA32_BIG, 4 }, { B_RGB24, 3 }, { B_RGB24_BIG, 3 },
		{ B_GRAY8, 1 },
	};
	for (const auto& space : kSpaces) {
		uint32 rowBytes = width * space.pixelBytes + 8;
		std::vector<uint8> data(rowBytes * height);
		for (uint32 i = 0; i < width * height; i++) {
			uint8* out = data.data() + i / width * rowBytes
				+ i % width * space.pixelBytes;
			const uint8* in = bgra.data() + i * 4;
			switch (space.colors) {
				case B_RGB32_BIG:
				case B_RGBA32_BIG:
					out[0] = in[3]; out[1] = in[2]; out[2] = in[1];
					out[3] = in[0];
					break;
				case B_RGB24:
					memcpy(out, in, 3);
					break;
				case B_RGB24_BIG:
					out[0] = in[2]; out[1] = in[1]; out[2] = in[0];
					break;
				case B_GRAY8:
					out[0] = in[1];
					break;
				default:
					memcpy(out, in, 4);
					break;
			}
		}
		BMallocIO stream;
		bitmap_stream(stream, width - 1, height - 1, rowBytes, space.colors,
			data.size(), data.data(), data.size());
		std::vector<uint8> file;
		CHECK(encode_bitmap(&stream, 60, false, file) == B_OK);
		HEICImage image;
		CHECK(decode_heic(file.data(), file.size(), image) == B_OK);
		CHECK(image.width == width && image.height == height);
		if (image.width != width || image.height != height)
			continue;
		int worst = 0;
		for (uint32 i = 0; i < width * height * 4; i++) {
			int expected = space.colors == B_GRAY8 && i % 4 != 3
				? bgra[i / 4 * 4 + 1] : bgra[i];
			worst = std::max(worst, abs(image.bits[i] - expected));
		}
		printf("  colour space 0x%04x: largest difference %d\n",
			(unsigned)space.colors, worst);
		CHECK(worst <= 32);
	}

	struct {
		const char* name;
		float right;
		float bottom;
		uint32 rowBytes;
		color_space colors;
		uint32 dataSize;
		status_t expected;
	} kBad[] = {
		{ "rowBytes below width * 4", 39, 23, 39 * 4, B_RGBA32, 160 * 24,
			B_ERROR },
		{ "70000 x 1", 69999, 0, 70000 * 4, B_RGBA32, 70000 * 4, B_ERROR },
		{ "negative bounds", -2, 23, 160, B_RGBA32, 160 * 24, B_ERROR },
		{ "dataSize too small", 39, 23, 160, B_RGBA32, 160 * 23, B_ERROR },
		{ "B_CMAP8", 39, 23, 40, B_CMAP8, 40 * 24, B_NO_TRANSLATOR },
		{ "too few rows", 39, 47, 160, B_RGBA32, 160 * 48, B_ERROR },
	};
	for (const auto& bad : kBad) {
		BMallocIO stream;
		bitmap_stream(stream, bad.right, bad.bottom, bad.rowBytes, bad.colors,
			bad.dataSize, bgra.data(), bgra.size());
		std::vector<uint8> file;
		status_t status = encode_bitmap(&stream, 60, false, file);
		printf("  %s: %s\n", bad.name, strerror(status));
		CHECK(status == bad.expected);
	}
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
	test_write("gradient 61x37", 61, 37, false);
	test_write("gradient 320x200", 320, 200, false);
	test_write("white 64x48", 64, 48, true);
	test_levels();
	test_golden();
	test_stream();

	printf("%d checks, %d failed\n", sTests, sFailures);
	return sFailures == 0 ? 0 : 1;
}
