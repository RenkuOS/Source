/*
 * Copyright (c) 2025 roticv
 * Copyright (c) 2026 Karpeles Lab Inc.
 * Modifications Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Writing of HEIC images, ported from gen2brain/h265 (heic/encode.go,
 * gridenc.go and ycbcr.go): the picture in full range BT.601 4:2:0 with sRGB
 * primaries and transfer, as one item or a grid of tiles, with an alpha
 * plane as an auxiliary item.
 */

#include "HEICEncoder.h"

#include <ByteOrder.h>
#include <DataIO.h>
#include <TranslatorFormats.h>

#include <string.h>

#include <algorithm>
#include <map>
#include <string>
#include <thread>

#include "encoder/encoder.h"


namespace {

namespace enc = hevc::encoder;

// The colour description the samples are written with: sRGB primaries and
// transfer, BT.601 matrix, full range.
const uint16 kPrimaries = 1;
const uint16 kTransfer = 13;
const uint16 kMatrix = 6;

// the auxiliary type of ISO/IEC 23008-12 Annex F naming an alpha plane
const char kAlphaURN[] = "urn:mpeg:hevc:2015:auxid:1";

// what a picture too large for any level is split into
const int kTile = 512;


typedef std::vector<uint8> Bytes;


void
append_u16(Bytes& out, uint32 v)
{
	out.push_back((uint8)(v >> 8));
	out.push_back((uint8)v);
}


void
append_u32(Bytes& out, uint32 v)
{
	append_u16(out, v >> 16);
	append_u16(out, v);
}


void
append(Bytes& out, const Bytes& data)
{
	out.insert(out.end(), data.begin(), data.end());
}


void
append(Bytes& out, const char* text)
{
	out.insert(out.end(), text, text + strlen(text));
}


Bytes
box(const char* type, const Bytes& data)
{
	Bytes out;
	out.reserve(8 + data.size());
	append_u32(out, (uint32)(8 + data.size()));
	append(out, type);
	append(out, data);
	return out;
}


Bytes
full_box(const char* type, uint8 version, uint32 flags, const Bytes& data)
{
	Bytes body;
	append_u32(body, (uint32)version << 24 | (flags & 0xffffff));
	append(body, data);
	return box(type, body);
}


// The full range BT.601 matrix, which is what the nclx box declares.
inline void
rgb_to_ycbcr(int32 r, int32 g, int32 b, uint8& y, int32& cb, int32& cr)
{
	y = (uint8)((19595 * r + 38470 * g + 7471 * b + (1 << 15)) >> 16);
	cb = std::min(std::max((-11056 * r - 21712 * g + 32768 * b
		+ (257 << 15)) >> 16, 0), 255);
	cr = std::min(std::max((32768 * r - 27440 * g - 5328 * b
		+ (257 << 15)) >> 16, 0), 255);
}


// The picture as the encoder codes it: 4:2:0 planes of an even size, the last
// row and column repeated, and the alpha plane at luma resolution.
struct Planes {
	int width;
	int height;
	Bytes y;
	Bytes cb;
	Bytes cr;
	Bytes alpha;
};


void
convert(const uint8* bits, uint32 width, uint32 height, size_t rowBytes,
	bool hasAlpha, Planes& planes)
{
	int w = width;
	int h = height;
	int ew = (w + 1) & ~1;
	int eh = (h + 1) & ~1;
	planes.width = ew;
	planes.height = eh;
	planes.y.resize((size_t)ew * eh);
	planes.cb.resize((size_t)(ew / 2) * (eh / 2));
	planes.cr.resize(planes.cb.size());

	for (int y = 0; y < eh; y += 2) {
		const uint8* rows[2] = {
			bits + (size_t)std::min(y, h - 1) * rowBytes,
			bits + (size_t)std::min(y + 1, h - 1) * rowBytes,
		};
		for (int x = 0; x < ew; x += 2) {
			int32 cbSum = 0;
			int32 crSum = 0;
			for (int j = 0; j < 2; j++) {
				uint8* luma = planes.y.data() + (size_t)(y + j) * ew + x;
				for (int i = 0; i < 2; i++) {
					const uint8* p = rows[j] + 4 * std::min(x + i, w - 1);
					int32 cb;
					int32 cr;
					rgb_to_ycbcr(p[2], p[1], p[0], luma[i], cb, cr);
					cbSum += cb;
					crSum += cr;
				}
			}
			size_t c = (size_t)(y / 2) * (ew / 2) + x / 2;
			planes.cb[c] = (uint8)((cbSum + 2) / 4);
			planes.cr[c] = (uint8)((crSum + 2) / 4);
		}
	}

	if (!hasAlpha)
		return;
	bool opaque = true;
	planes.alpha.resize((size_t)ew * eh);
	for (int y = 0; y < eh; y++) {
		const uint8* row = bits + (size_t)std::min(y, h - 1) * rowBytes;
		uint8* out = planes.alpha.data() + (size_t)y * ew;
		for (int x = 0; x < ew; x++) {
			out[x] = row[4 * std::min(x, w - 1) + 3];
			opaque = opaque && out[x] == 0xff;
		}
	}
	// an opaque picture needs no auxiliary item
	if (opaque)
		planes.alpha.clear();
}


// A tw x th rectangle of a plane, clamped to its edge.
Bytes
cut_tile(const Bytes& src, int stride, int w, int h, int x0, int y0, int tw,
	int th)
{
	Bytes out((size_t)tw * th);
	for (int y = 0; y < th; y++) {
		const uint8* row = src.data() + (size_t)std::min(y0 + y, h - 1) * stride;
		uint8* dst = out.data() + (size_t)y * tw;
		int n = std::max(0, std::min(tw, w - x0));
		std::copy_n(row + x0, n, dst);
		std::fill(dst + n, dst + tw, row[w - 1]);
	}
	return out;
}


// The HEVCDecoderConfigurationRecord of ISO/IEC 14496-15, its profile, tier
// and level the SPS's own.
Bytes
hvcc_record(const enc::Options& options, const std::vector<enc::NalUnit>& nals)
{
	Bytes out;
	out.push_back(1);
	append(out, enc::profile_tier_level(options));
	int chroma = options.chroma == enc::Chroma::kMono ? 0 : 1;
	const uint8 tail[] = { 0xf0, 0, 0xfc, (uint8)(0xfc | chroma),
		(uint8)(0xf8 | (options.bitDepth - 8)),
		(uint8)(0xf8 | (options.bitDepth - 8)), 0, 0, 0x0f, 3 };
	out.insert(out.end(), tail, tail + sizeof(tail));
	for (int i = 0; i < 3; i++) {
		Bytes nal = enc::marshal_nal(nals[i]);
		out.push_back(0x80 | nals[i].type);
		append_u16(out, 1);
		append_u16(out, (uint32)nal.size());
		append(out, nal);
	}
	return out;
}


// One item on its way into the file.
struct Item {
	uint16 id;
	const char* type;
	const char* name;
	bool hidden;
	bool mono;
	Bytes data;
	Bytes properties;
	// iref entries from this item: a type and the items it points to
	std::vector<std::pair<const char*, std::vector<uint16>>> references;
};


// The items and their properties, so that the boxes naming them are written
// once from one list.
class HEICFile {
public:
	HEICFile(int width, int height, int storedWidth, int storedHeight)
		:
		fWidth(width), fHeight(height), fStoredWidth(storedWidth),
		fStoredHeight(storedHeight), fGrid(false), fTile(0), fProperties(0),
		fColr(0), fIspe(0), fIspeTile(0), fPixi(0), fPixiMono(0), fClap(0)
	{
	}

	void SetGrid(int tile)
	{
		fGrid = true;
		fTile = tile;
	}

	// Adds an item with the properties its part calls for: a grid describes
	// the picture, a tile only itself, and a lone picture both.
	void Add(Item item, const Bytes* hvcC)
	{
		bool tile = strcmp(item.type, "hvc1") == 0 && fGrid;
		Bytes& p = item.properties;
		if (tile) {
			p.push_back(_SizeProperty(fIspeTile, fTile, fTile));
		} else if (fGrid) {
			p.push_back(_SizeProperty(fIspe, fWidth, fHeight));
		} else {
			p.push_back(_SizeProperty(fIspe, fStoredWidth, fStoredHeight));
		}
		p.push_back(_PixiProperty(item.mono));
		if (hvcC != NULL)
			p.push_back(_Once(box("hvcC", *hvcC), true));
		if (item.mono) {
			Bytes urn(kAlphaURN, kAlphaURN + sizeof(kAlphaURN));
			p.push_back(_Once(full_box("auxC", 0, 0, urn), true));
		} else if (!tile) {
			p.push_back(_ColorProperty());
		}
		// A grid names its own output size, so only a lone picture needs the
		// clean aperture that takes the repeated edge back off.
		if (!fGrid && fClap == 0
			&& (fStoredWidth != fWidth || fStoredHeight != fHeight)) {
			Bytes clap;
			const int32 values[8] = { fWidth, 1, fHeight, 1,
				-(fStoredWidth - fWidth), 2, -(fStoredHeight - fHeight), 2 };
			for (int32 v : values)
				append_u32(clap, (uint32)v);
			fClap = _Property(box("clap", clap), false);
		}
		if (fClap != 0 && !tile)
			p.push_back(fClap);
		fItems.push_back(std::move(item));
	}

	std::vector<Item>& Items() { return fItems; }

	status_t Marshal(Bytes& file) const
	{
		Bytes ftyp = box("ftyp", Bytes{ 'h', 'e', 'i', 'c', 0, 0, 0, 0, 'm', 'i',
			'f', '1', 'h', 'e', 'i', 'c' });
		uint64 dataSize = 0;
		for (const Item& item : fItems)
			dataSize += item.data.size();

		// the offsets in iloc depend on the size of meta, which they do not
		// change
		Bytes meta;
		status_t status = _Meta(0, meta);
		if (status != B_OK)
			return status;
		uint64 offset = ftyp.size() + meta.size() + 8;
		if (offset + dataSize > 0xffffffff)
			return B_NOT_SUPPORTED;
		status = _Meta(offset, meta);
		if (status != B_OK)
			return status;

		file.clear();
		file.reserve(offset + dataSize);
		append(file, ftyp);
		append(file, meta);
		append_u32(file, (uint32)(8 + dataSize));
		append(file, "mdat");
		for (const Item& item : fItems)
			append(file, item.data);
		return B_OK;
	}

private:
	// Appends a property to ipco and returns the one-based index ipma names
	// it by, with the essential bit set.
	uint8 _Property(const Bytes& data, bool essential)
	{
		append(fIpco, data);
		fProperties++;
		return fProperties | (essential ? 0x80 : 0);
	}

	// The index of a property already written with the same bytes, so the
	// tiles of a grid share one decoder configuration.
	uint8 _Once(const Bytes& data, bool essential)
	{
		std::string key(data.begin(), data.end());
		auto found = fShared.find(key);
		if (found != fShared.end())
			return found->second;
		uint8 index = _Property(data, essential);
		fShared[key] = index;
		return index;
	}

	uint8 _SizeProperty(uint8& index, int width, int height)
	{
		if (index == 0) {
			Bytes ispe;
			append_u32(ispe, width);
			append_u32(ispe, height);
			index = _Property(full_box("ispe", 0, 0, ispe), true);
		}
		return index;
	}

	uint8 _PixiProperty(bool mono)
	{
		uint8& index = mono ? fPixiMono : fPixi;
		if (index == 0) {
			Bytes pixi = mono ? Bytes{ 1, 8 } : Bytes{ 3, 8, 8, 8 };
			index = _Property(full_box("pixi", 0, 0, pixi), true);
		}
		return index;
	}

	uint8 _ColorProperty()
	{
		if (fColr == 0) {
			Bytes nclx;
			append(nclx, "nclx");
			append_u16(nclx, kPrimaries);
			append_u16(nclx, kTransfer);
			append_u16(nclx, kMatrix);
			nclx.push_back(0x80);	// full range
			fColr = _Property(box("colr", nclx), false);
		}
		return fColr;
	}

	status_t _Meta(uint64 offset, Bytes& meta) const
	{
		// ipma names a property by seven bits
		if (fProperties > 0x7f)
			return B_NOT_SUPPORTED;

		Bytes hdlr(4, 0);
		append(hdlr, "pict");
		hdlr.resize(hdlr.size() + 13, 0);
		Bytes pitm;
		append_u16(pitm, 1);

		Bytes infes;
		Bytes ilocs;
		Bytes irefs;
		Bytes ipmas;
		uint32 associations = 0;
		for (const Item& item : fItems) {
			Bytes entry;
			append_u16(entry, item.id);
			append_u16(entry, 0);
			append(entry, item.type);
			append(entry, item.name);
			entry.push_back(0);
			append(infes, full_box("infe", 2, item.hidden ? 1 : 0, entry));

			append_u16(ilocs, item.id);
			append_u16(ilocs, 0);
			append_u16(ilocs, 1);
			append_u32(ilocs, (uint32)offset);
			append_u32(ilocs, (uint32)item.data.size());
			offset += item.data.size();

			for (const auto& entry : item.references) {
				Bytes reference;
				append_u16(reference, item.id);
				append_u16(reference, (uint32)entry.second.size());
				for (uint16 to : entry.second)
					append_u16(reference, to);
				append(irefs, box(entry.first, reference));
			}

			if (item.properties.empty())
				continue;
			append_u16(ipmas, item.id);
			ipmas.push_back((uint8)item.properties.size());
			append(ipmas, item.properties);
			associations++;
		}

		Bytes iinf;
		append_u16(iinf, (uint32)fItems.size());
		append(iinf, infes);
		Bytes iloc{ 0x44, 0 };
		append_u16(iloc, (uint32)fItems.size());
		append(iloc, ilocs);
		Bytes ipma;
		append_u32(ipma, associations);
		append(ipma, ipmas);
		Bytes iprp = box("ipco", fIpco);
		append(iprp, full_box("ipma", 0, 0, ipma));

		Bytes body = full_box("hdlr", 0, 0, hdlr);
		append(body, full_box("pitm", 0, 0, pitm));
		append(body, full_box("iinf", 0, 0, iinf));
		append(body, full_box("iloc", 0, 0, iloc));
		if (!irefs.empty())
			append(body, full_box("iref", 0, 0, irefs));
		append(body, box("iprp", iprp));
		meta = full_box("meta", 0, 0, body);
		return B_OK;
	}

	int fWidth;
	int fHeight;
	int fStoredWidth;
	int fStoredHeight;
	bool fGrid;
	int fTile;
	std::vector<Item> fItems;
	Bytes fIpco;
	uint8 fProperties;
	std::map<std::string, uint8> fShared;
	uint8 fColr;
	uint8 fIspe;
	uint8 fIspeTile;
	uint8 fPixi;
	uint8 fPixiMono;
	uint8 fClap;
};


// Codes one picture as one access unit: the sample data its item carries
// (the slice with its length in front) and its hvcC record.
status_t
code_item(const enc::Options& options, const enc::Frame& frame, Bytes& sample,
	Bytes& hvcC)
{
	std::vector<enc::NalUnit> nals;
	if (!enc::encode_picture(options, frame, nals))
		return B_NOT_SUPPORTED;
	Bytes slice = enc::marshal_nal(nals[3]);
	if (slice.size() + 0x10000 > 0xffffffff)
		return B_NOT_SUPPORTED;
	sample.clear();
	append_u32(sample, (uint32)slice.size());
	append(sample, slice);
	hvcC = hvcc_record(options, nals);
	return B_OK;
}


Item
make_item(uint16 id, const char* type, const char* name, bool hidden,
	bool mono, Bytes data)
{
	Item item;
	item.id = id;
	item.type = type;
	item.name = name;
	item.hidden = hidden;
	item.mono = mono;
	item.data = std::move(data);
	return item;
}

}	// namespace


status_t
encode_heic(const uint8* bits, uint32 width, uint32 height, size_t rowBytes,
	bool hasAlpha, int quality, bool allCores, std::vector<uint8>& file)
{
	if (width == 0 || height == 0)
		return B_BAD_VALUE;
	quality = std::min(std::max(quality, 1), 100);

	Planes planes;
	convert(bits, width, height, rowBytes, hasAlpha, planes);
	int sw = planes.width;
	int sh = planes.height;
	HEICFile heif(width, height, sw, sh);

	enc::Options options;
	options.qp = 51 - quality * 50 / 100;
	options.color.primaries = kPrimaries;
	options.color.transfer = kTransfer;
	options.color.matrix = kMatrix;
	options.color.fullRange = true;
	// every worker holds an encoder and its scratch, so not too many
	if (allCores) {
		options.threads = std::min(8u,
			std::max(1u, std::thread::hardware_concurrency()));
	}
	enc::Options alphaOptions = options;
	alphaOptions.chroma = enc::Chroma::kMono;

	Bytes sample;
	Bytes hvcC;
	enc::Frame frame;
	status_t status;

	// A picture too large for any level is written as a grid of tiles, as is
	// one wider or higher than the levels allow (sqrt(8 * MaxLumaPs), A.4.1).
	int64 coded = (int64)((sw + 15) & ~15) * ((sh + 15) & ~15);
	if (coded <= enc::kMaxLumaSamples && sw <= 16888 && sh <= 16888) {
		options.width = alphaOptions.width = sw;
		options.height = alphaOptions.height = sh;
		frame.y = planes.y.data();
		frame.cb = planes.cb.data();
		frame.cr = planes.cr.data();
		frame.strideY = sw;
		frame.strideC = sw / 2;
		status = code_item(options, frame, sample, hvcC);
		if (status != B_OK)
			return status;
		heif.Add(make_item(1, "hvc1", "image", false, false, sample), &hvcC);

		if (!planes.alpha.empty()) {
			enc::Frame alpha;
			alpha.y = planes.alpha.data();
			alpha.strideY = sw;
			status = code_item(alphaOptions, alpha, sample, hvcC);
			if (status != B_OK)
				return status;
			Item item = make_item(2, "hvc1", "alpha", true, true, sample);
			item.references.push_back({ "auxl", { 1 } });
			heif.Add(item, &hvcC);
		}
		return heif.Marshal(file);
	}

	int columns = (sw + kTile - 1) / kTile;
	int rows = (sh + kTile - 1) / kTile;
	if (rows > 256 || columns > 256 || rows * columns * 2 + 2 > 0xffff)
		return B_NOT_SUPPORTED;

	// 6.6.2.3.1 crops the tiles to the size the grid names. The alpha, if
	// any, is a grid of its own over tiles of its own, tied to the picture's
	// grid: the reader here takes only the alpha of the primary item.
	Bytes grid{ 0, 1, (uint8)(rows - 1), (uint8)(columns - 1) };
	append_u32(grid, width);
	append_u32(grid, height);
	heif.SetGrid(kTile);
	int tiles = rows * columns;
	Item picture = make_item(1, "grid", "grid", false, false, grid);
	picture.references.push_back({ "dimg", {} });
	heif.Add(picture, NULL);

	// The tiles are independent pictures, so with all cores they are coded
	// side by side rather than each as a wavefront, which leaves the file as
	// it is with one core.
	int workers = 1;
	if (allCores) {
		workers = std::max(1, std::min(options.threads, tiles));
		options.threads = alphaOptions.threads = 1;
	}
	options.width = alphaOptions.width = kTile;
	options.height = alphaOptions.height = kTile;
	for (int pass = 0; pass < 2; pass++) {
		bool alphaPass = pass == 1;
		uint16 gridID = alphaPass ? 2 + tiles : 1;
		if (alphaPass) {
			if (planes.alpha.empty())
				break;
			Item alpha = make_item(gridID, "grid", "alpha", true, true, grid);
			alpha.references.push_back({ "dimg", {} });
			alpha.references.push_back({ "auxl", { 1 } });
			heif.Add(alpha, NULL);
		}

		std::vector<Bytes> samples(tiles);
		std::vector<Bytes> records(tiles);
		std::vector<status_t> results(tiles, B_OK);
		auto code_tiles = [&](int first) {
			for (int i = first; i < tiles; i += workers) {
				int x0 = i % columns * kTile;
				int y0 = i / columns * kTile;
				Bytes y;
				Bytes cb;
				Bytes cr;
				enc::Frame tile;
				try {
					if (alphaPass) {
						y = cut_tile(planes.alpha, sw, sw, sh, x0, y0, kTile,
							kTile);
					} else {
						y = cut_tile(planes.y, sw, sw, sh, x0, y0, kTile, kTile);
						cb = cut_tile(planes.cb, sw / 2, sw / 2, sh / 2, x0 / 2,
							y0 / 2, kTile / 2, kTile / 2);
						cr = cut_tile(planes.cr, sw / 2, sw / 2, sh / 2, x0 / 2,
							y0 / 2, kTile / 2, kTile / 2);
						tile.cb = cb.data();
						tile.cr = cr.data();
						tile.strideC = kTile / 2;
					}
					tile.y = y.data();
					tile.strideY = kTile;
					results[i] = code_item(alphaPass ? alphaOptions : options,
						tile, samples[i], records[i]);
				} catch (const std::bad_alloc&) {
					results[i] = B_NO_MEMORY;
				} catch (...) {
					results[i] = B_ERROR;
				}
			}
		};
		// the tiles do not depend on each other, so those of a worker that
		// could not be started are coded here
		std::vector<std::thread> threads;
		int started = 1;
		try {
			for (; started < workers; started++)
				threads.emplace_back(code_tiles, started);
		} catch (...) {
		}
		code_tiles(0);
		for (int first = started; first < workers; first++)
			code_tiles(first);
		for (std::thread& thread : threads)
			thread.join();

		for (int i = 0; i < tiles; i++) {
			if (results[i] != B_OK)
				return results[i];
			uint16 id = gridID + 1 + i;
			heif.Items()[gridID - 1].references[0].second.push_back(id);
			heif.Add(make_item(id, "hvc1", alphaPass ? "alpha" : "tile", true,
				alphaPass, std::move(samples[i])), &records[i]);
		}
	}
	return heif.Marshal(file);
}


// #pragma mark - bitmap streams


namespace {

// TranslatorBitmap bounds are floats, exact only up to 2^24
const uint32 kMaxSide = 65536;
const uint64 kMaxPixels = 64 * 1024 * 1024;


// Converts a row of the stream's colour space to B_RGBA32 (B, G, R, A).
void
to_bgra(const uint8* in, uint8* out, int32 width, color_space colors)
{
	for (int32 x = 0; x < width; x++, out += 4) {
		switch (colors) {
			case B_RGB32_BIG:
			case B_RGBA32_BIG:
				out[0] = in[3];
				out[1] = in[2];
				out[2] = in[1];
				out[3] = in[0];
				in += 4;
				break;
			case B_RGB24:
				out[0] = in[0];
				out[1] = in[1];
				out[2] = in[2];
				out[3] = 255;
				in += 3;
				break;
			case B_RGB24_BIG:
				out[0] = in[2];
				out[1] = in[1];
				out[2] = in[0];
				out[3] = 255;
				in += 3;
				break;
			default:
				// B_GRAY8
				out[0] = out[1] = out[2] = in[0];
				out[3] = 255;
				in++;
				break;
		}
	}
}

}	// namespace


status_t
encode_bitmap(BPositionIO* source, int quality, bool allCores,
	std::vector<uint8>& file)
{
	TranslatorBitmap header;
	if (source->Read(&header, sizeof(header)) != (ssize_t)sizeof(header))
		return B_ERROR;
	swap_data(B_UINT32_TYPE, &header.magic, sizeof(uint32),
		B_SWAP_BENDIAN_TO_HOST);
	swap_data(B_RECT_TYPE, &header.bounds, sizeof(BRect),
		B_SWAP_BENDIAN_TO_HOST);
	swap_data(B_UINT32_TYPE, &header.rowBytes, sizeof(uint32),
		B_SWAP_BENDIAN_TO_HOST);
	swap_data(B_UINT32_TYPE, &header.colors, sizeof(color_space),
		B_SWAP_BENDIAN_TO_HOST);
	swap_data(B_UINT32_TYPE, &header.dataSize, sizeof(uint32),
		B_SWAP_BENDIAN_TO_HOST);
	if (header.magic != B_TRANSLATOR_BITMAP)
		return B_NO_TRANSLATOR;

	// the fourth byte of B_RGB32 is not defined, so only B_RGBA32 has alpha
	bool hasAlpha = false;
	size_t pixelBytes;
	switch (header.colors) {
		case B_RGBA32:
		case B_RGBA32_BIG:
			hasAlpha = true;
			pixelBytes = 4;
			break;
		case B_RGB32:
		case B_RGB32_BIG:
			pixelBytes = 4;
			break;
		case B_RGB24:
		case B_RGB24_BIG:
			pixelBytes = 3;
			break;
		case B_GRAY8:
			pixelBytes = 1;
			break;
		default:
			// B_CMAP8 would need the system palette of the app_server
			return B_NO_TRANSLATOR;
	}

	// bounds are floats: compare before converting to integers
	float right = header.bounds.right - header.bounds.left;
	float bottom = header.bounds.bottom - header.bounds.top;
	if (!(right >= 0 && right < kMaxSide && bottom >= 0 && bottom < kMaxSide))
		return B_ERROR;
	uint32 width = (uint32)right + 1;
	uint32 height = (uint32)bottom + 1;
	if ((uint64)width * height > kMaxPixels)
		return B_ERROR;
	// rowBytes only skips the padding, so a large value makes nothing
	// allocate
	size_t usedBytes = (size_t)width * pixelBytes;
	if (header.rowBytes < usedBytes
		|| (uint64)header.rowBytes * height > header.dataSize) {
		return B_ERROR;
	}

	try {
		size_t outBytes = (size_t)width * 4;
		bool same = header.colors == B_RGB32 || header.colors == B_RGBA32;
		std::vector<uint8> pixels(outBytes * height);
		std::vector<uint8> row(same ? 0 : usedBytes);
		off_t padding = header.rowBytes - usedBytes;
		for (uint32 y = 0; y < height; y++) {
			uint8* out = pixels.data() + y * outBytes;
			if (source->ReadExactly(same ? out : row.data(), usedBytes) != B_OK
				|| (padding > 0 && y + 1 < height
					&& source->Seek(padding, SEEK_CUR) < 0)) {
				return B_ERROR;
			}
			if (!same)
				to_bgra(row.data(), out, width, header.colors);
		}
		return encode_heic(pixels.data(), width, height, outBytes, hasAlpha,
			quality, allCores, file);
	} catch (const std::bad_alloc&) {
		return B_NO_MEMORY;
	} catch (...) {
		// nothing may leave the translator: it would end the application
		return B_ERROR;
	}
}
