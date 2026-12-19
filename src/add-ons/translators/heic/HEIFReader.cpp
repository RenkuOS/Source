/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * A reader for the HEIF container, written from ISO/IEC 23008-12 and
 * ISO/IEC 14496-12. Every count and offset in the file is checked against
 * the data before it is used.
 */

#include "HEIFReader.h"

#include <string.h>

#include <new>


static const uint32 kMaxItems = 65535;
static const uint32 kMaxEntries = 1 << 20;


namespace {

// Big-endian reads that stop at the end of the data; ok turns false then.
struct Cursor {
	const uint8*	p;
	const uint8*	end;
	bool			ok;

	Cursor(const uint8* data, size_t size)
		: p(data), end(data + size), ok(true) {}

	size_t Left() const { return ok ? (size_t)(end - p) : 0; }

	uint64 Read(uint32 bytes)
	{
		if (!ok || (size_t)(end - p) < bytes) {
			ok = false;
			return 0;
		}
		uint64 value = 0;
		for (uint32 i = 0; i < bytes; i++)
			value = value << 8 | *p++;
		return value;
	}

	void Skip(size_t bytes)
	{
		if (!ok || (size_t)(end - p) < bytes) {
			ok = false;
			return;
		}
		p += bytes;
	}
};


struct Box {
	uint32			type;
	const uint8*	data;
	size_t			size;
};


// Reads the next box from the cursor. Returns false at the end of the data
// or for a box that does not fit (cursor.ok is false then).
bool
next_box(Cursor& cursor, Box& box)
{
	if (!cursor.ok || cursor.Left() == 0)
		return false;
	const uint8* start = cursor.p;
	uint64 size = cursor.Read(4);
	box.type = (uint32)cursor.Read(4);
	if (size == 1)
		size = cursor.Read(8);
	else if (size == 0)
		size = cursor.end - start;
	if (!cursor.ok)
		return false;
	size_t header = cursor.p - start;
	if (box.type == HEIF_FOURCC('u', 'u', 'i', 'd'))
		header += 16;
	if (size < header || size > (uint64)(cursor.end - start)) {
		cursor.ok = false;
		return false;
	}
	box.data = start + header;
	box.size = (size_t)size - header;
	cursor.p = start + size;
	return true;
}

}	// namespace


HEIFReader::HEIFReader()
	:
	fData(NULL),
	fSize(0),
	fItemData(NULL),
	fItemDataSize(0),
	fPrimary(0),
	fItems(NULL),
	fItemCount(0),
	fExtents(NULL),
	fProperties(NULL),
	fPropertyCount(0),
	fItemProperties(NULL),
	fItemPropertyCount(0),
	fReferences(NULL),
	fReferenceCount(0),
	fTargets(NULL)
{
}


HEIFReader::~HEIFReader()
{
	delete[] fItems;
	delete[] fExtents;
	delete[] fProperties;
	delete[] fItemProperties;
	delete[] fReferences;
	delete[] fTargets;
}


status_t
HEIFReader::Parse(const uint8* data, size_t size)
{
	fData = data;
	fSize = size;

	Cursor cursor(data, size);
	Box box;
	bool haveMeta = false;
	while (next_box(cursor, box)) {
		if (box.type == HEIF_FOURCC('m', 'e', 't', 'a')) {
			if (haveMeta)
				return B_BAD_DATA;
			haveMeta = true;
			status_t status = _ParseMeta(box.data, box.size);
			if (status != B_OK)
				return status;
		}
	}
	if (!cursor.ok || !haveMeta || FindItem(fPrimary) == NULL)
		return B_BAD_DATA;
	return B_OK;
}


const HEIFItem*
HEIFReader::FindItem(uint32 id) const
{
	for (uint32 i = 0; i < fItemCount; i++) {
		if (fItems[i].id == id)
			return &fItems[i];
	}
	return NULL;
}


HEIFItem*
HEIFReader::_FindItem(uint32 id)
{
	return const_cast<HEIFItem*>(FindItem(id));
}


const HEIFItem*
HEIFReader::ItemAt(uint32 index) const
{
	return index < fItemCount ? &fItems[index] : NULL;
}


const HEIFProperty*
HEIFReader::FindProperty(const HEIFItem* item, uint32 type) const
{
	const HEIFProperty* found = NULL;
	for (uint32 i = 0; i < item->propertyCount; i++) {
		const HEIFProperty* property = PropertyAt(item, i);
		if (property != NULL && property->type == type)
			found = property;
	}
	return found;
}


const HEIFProperty*
HEIFReader::PropertyAt(const HEIFItem* item, uint32 index) const
{
	if (index >= item->propertyCount)
		return NULL;
	return &fProperties[fItemProperties[item->firstProperty + index]];
}


uint32
HEIFReader::CountReferences(uint32 from, uint32 type) const
{
	uint32 count = 0;
	for (uint32 i = 0; i < fReferenceCount; i++) {
		if (fReferences[i].from == from && fReferences[i].type == type)
			count += fReferences[i].targetCount;
	}
	return count;
}


uint32
HEIFReader::ReferenceAt(uint32 from, uint32 type, uint32 index) const
{
	for (uint32 i = 0; i < fReferenceCount; i++) {
		const HEIFReference& reference = fReferences[i];
		if (reference.from != from || reference.type != type)
			continue;
		if (index < reference.targetCount)
			return fTargets[reference.firstTarget + index];
		index -= reference.targetCount;
	}
	return 0;
}


bool
HEIFReader::References(uint32 from, uint32 type, uint32 to) const
{
	uint32 count = CountReferences(from, type);
	for (uint32 i = 0; i < count; i++) {
		if (ReferenceAt(from, type, i) == to)
			return true;
	}
	return false;
}


status_t
HEIFReader::ItemData(const HEIFItem* item, uint8** _data, size_t* _size,
	size_t maxSize) const
{
	if (!item->located)
		return B_BAD_DATA;

	const uint8* source;
	uint64 sourceSize;
	if (item->constructionMethod == 0) {
		source = fData;
		sourceSize = fSize;
	} else if (item->constructionMethod == 1) {
		source = fItemData;
		sourceSize = fItemDataSize;
	} else
		return B_NOT_SUPPORTED;
	if (source == NULL)
		return B_BAD_DATA;

	// a length of 0 means "up to the end" (only for a single extent)
	uint64 total = 0;
	for (uint32 i = 0; i < item->extentCount; i++) {
		const Extent& extent = fExtents[item->firstExtent + i];
		if (extent.offset > sourceSize)
			return B_BAD_DATA;
		uint64 length = extent.length;
		if (length == 0 && item->extentCount == 1)
			length = sourceSize - extent.offset;
		if (length > sourceSize - extent.offset)
			return B_BAD_DATA;
		total += length;
		if (total > maxSize)
			return B_BAD_DATA;
	}
	if (total == 0)
		return B_BAD_DATA;

	uint8* data = new (std::nothrow) uint8[total];
	if (data == NULL)
		return B_NO_MEMORY;
	size_t position = 0;
	for (uint32 i = 0; i < item->extentCount; i++) {
		const Extent& extent = fExtents[item->firstExtent + i];
		uint64 length = extent.length;
		if (length == 0 && item->extentCount == 1)
			length = sourceSize - extent.offset;
		memcpy(data + position, source + extent.offset, length);
		position += length;
	}
	*_data = data;
	*_size = total;
	return B_OK;
}


status_t
HEIFReader::_ParseMeta(const uint8* data, size_t size)
{
	Cursor cursor(data, size);
	cursor.Skip(4);		// version, flags

	// the boxes can come in any order, but items must exist before their
	// locations, references and properties are attached
	Box handler = { 0, NULL, 0 };
	Box primary = { 0, NULL, 0 };
	Box info = { 0, NULL, 0 };
	Box locations = { 0, NULL, 0 };
	Box references = { 0, NULL, 0 };
	Box properties = { 0, NULL, 0 };
	Box box;
	while (next_box(cursor, box)) {
		switch (box.type) {
			case HEIF_FOURCC('h', 'd', 'l', 'r'):
				handler = box;
				break;
			case HEIF_FOURCC('p', 'i', 't', 'm'):
				primary = box;
				break;
			case HEIF_FOURCC('i', 'i', 'n', 'f'):
				info = box;
				break;
			case HEIF_FOURCC('i', 'l', 'o', 'c'):
				locations = box;
				break;
			case HEIF_FOURCC('i', 'r', 'e', 'f'):
				references = box;
				break;
			case HEIF_FOURCC('i', 'p', 'r', 'p'):
				properties = box;
				break;
			case HEIF_FOURCC('i', 'd', 'a', 't'):
				fItemData = box.data;
				fItemDataSize = box.size;
				break;
		}
	}
	if (!cursor.ok || handler.data == NULL || primary.data == NULL
		|| info.data == NULL || locations.data == NULL) {
		return B_BAD_DATA;
	}

	// hdlr: version/flags, pre_defined, handler_type
	Cursor hdlr(handler.data, handler.size);
	hdlr.Skip(8);
	if (hdlr.Read(4) != HEIF_FOURCC('p', 'i', 'c', 't') || !hdlr.ok)
		return B_BAD_DATA;

	Cursor pitm(primary.data, primary.size);
	uint32 version = (uint32)pitm.Read(1);
	pitm.Skip(3);
	fPrimary = (uint32)pitm.Read(version == 0 ? 2 : 4);
	if (!pitm.ok)
		return B_BAD_DATA;

	status_t status = _ParseItemInfo(info.data, info.size);
	if (status == B_OK)
		status = _ParseLocations(locations.data, locations.size);
	if (status == B_OK && references.data != NULL)
		status = _ParseReferences(references.data, references.size);
	if (status == B_OK && properties.data != NULL)
		status = _ParseProperties(properties.data, properties.size);
	return status;
}


status_t
HEIFReader::_ParseItemInfo(const uint8* data, size_t size)
{
	Cursor cursor(data, size);
	uint32 version = (uint32)cursor.Read(1);
	cursor.Skip(3);
	uint32 count = (uint32)cursor.Read(version == 0 ? 2 : 4);
	if (!cursor.ok || count > kMaxItems)
		return B_BAD_DATA;

	fItems = new (std::nothrow) HEIFItem[count];
	if (fItems == NULL)
		return B_NO_MEMORY;

	Box box;
	while (fItemCount < count && next_box(cursor, box)) {
		if (box.type != HEIF_FOURCC('i', 'n', 'f', 'e'))
			continue;
		Cursor infe(box.data, box.size);
		uint32 infeVersion = (uint32)infe.Read(1);
		infe.Skip(3);	// flags
		if (infeVersion < 2)
			continue;	// versions 0 and 1 do not describe image items
		HEIFItem& item = fItems[fItemCount];
		memset(&item, 0, sizeof(item));
		item.id = (uint32)infe.Read(infeVersion == 2 ? 2 : 4);
		infe.Skip(2);	// item_protection_index
		item.type = (uint32)infe.Read(4);
		if (!infe.ok)
			return B_BAD_DATA;
		if (FindItem(item.id) != NULL)
			return B_BAD_DATA;
		fItemCount++;
	}
	return cursor.ok ? B_OK : B_BAD_DATA;
}


status_t
HEIFReader::_ParseLocations(const uint8* data, size_t size)
{
	// two passes: count the extents, then fill them in
	for (int pass = 0; pass < 2; pass++) {
		Cursor cursor(data, size);
		uint32 version = (uint32)cursor.Read(1);
		cursor.Skip(3);
		uint32 sizes = (uint32)cursor.Read(2);
		uint32 offsetSize = sizes >> 12;
		uint32 lengthSize = (sizes >> 8) & 0xf;
		uint32 baseOffsetSize = (sizes >> 4) & 0xf;
		uint32 indexSize = version == 1 || version == 2 ? sizes & 0xf : 0;
		if (version > 2)
			return B_NOT_SUPPORTED;
		if ((offsetSize != 0 && offsetSize != 4 && offsetSize != 8)
			|| (lengthSize != 0 && lengthSize != 4 && lengthSize != 8)
			|| (baseOffsetSize != 0 && baseOffsetSize != 4
				&& baseOffsetSize != 8)
			|| (indexSize != 0 && indexSize != 4 && indexSize != 8)) {
			return B_BAD_DATA;
		}
		uint32 count = (uint32)cursor.Read(version < 2 ? 2 : 4);
		if (!cursor.ok || count > kMaxItems)
			return B_BAD_DATA;

		uint32 extents = 0;
		for (uint32 i = 0; i < count; i++) {
			uint32 id = (uint32)cursor.Read(version < 2 ? 2 : 4);
			uint32 method = 0;
			if (version == 1 || version == 2)
				method = (uint32)cursor.Read(2) & 0xf;
			uint32 reference = (uint32)cursor.Read(2);
			uint64 baseOffset = cursor.Read(baseOffsetSize);
			uint32 extentCount = (uint32)cursor.Read(2);
			if (!cursor.ok || extents + extentCount > kMaxEntries)
				return B_BAD_DATA;

			HEIFItem* item = pass == 1 ? _FindItem(id) : NULL;
			if (item != NULL) {
				// only data in this file is supported
				item->located = reference == 0 && extentCount > 0;
				item->constructionMethod = (uint8)method;
				item->firstExtent = extents;
				item->extentCount = extentCount;
			}
			for (uint32 j = 0; j < extentCount; j++) {
				cursor.Skip(indexSize);
				uint64 offset = cursor.Read(offsetSize);
				uint64 length = cursor.Read(lengthSize);
				if (!cursor.ok || offset > ~(uint64)0 - baseOffset)
					return B_BAD_DATA;
				if (pass == 1) {
					fExtents[extents + j].offset = baseOffset + offset;
					fExtents[extents + j].length = length;
				}
			}
			extents += extentCount;
		}

		if (pass == 0) {
			fExtents = new (std::nothrow) Extent[extents > 0 ? extents : 1];
			if (fExtents == NULL)
				return B_NO_MEMORY;
		}
	}
	return B_OK;
}


status_t
HEIFReader::_ParseReferences(const uint8* data, size_t size)
{
	for (int pass = 0; pass < 2; pass++) {
		Cursor cursor(data, size);
		uint32 version = (uint32)cursor.Read(1);
		cursor.Skip(3);
		uint32 idSize = version == 0 ? 2 : 4;

		uint32 references = 0;
		uint32 targets = 0;
		Box box;
		while (next_box(cursor, box)) {
			Cursor entry(box.data, box.size);
			uint32 from = (uint32)entry.Read(idSize);
			uint32 count = (uint32)entry.Read(2);
			if (!entry.ok || targets + count > kMaxEntries
				|| references + 1 > kMaxEntries) {
				return B_BAD_DATA;
			}
			if (pass == 1) {
				HEIFReference& reference = fReferences[references];
				reference.type = box.type;
				reference.from = from;
				reference.firstTarget = targets;
				reference.targetCount = count;
			}
			for (uint32 i = 0; i < count; i++) {
				uint32 to = (uint32)entry.Read(idSize);
				if (pass == 1)
					fTargets[targets + i] = to;
			}
			if (!entry.ok)
				return B_BAD_DATA;
			references++;
			targets += count;
		}
		if (!cursor.ok)
			return B_BAD_DATA;

		if (pass == 0) {
			fReferences = new (std::nothrow)
				HEIFReference[references > 0 ? references : 1];
			fTargets = new (std::nothrow) uint32[targets > 0 ? targets : 1];
			if (fReferences == NULL || fTargets == NULL)
				return B_NO_MEMORY;
			fReferenceCount = references;
		}
	}
	return B_OK;
}


status_t
HEIFReader::_ParseProperties(const uint8* data, size_t size)
{
	Box container = { 0, NULL, 0 };
	Box associations[16];
	uint32 associationCount = 0;

	Cursor cursor(data, size);
	Box box;
	while (next_box(cursor, box)) {
		if (box.type == HEIF_FOURCC('i', 'p', 'c', 'o'))
			container = box;
		else if (box.type == HEIF_FOURCC('i', 'p', 'm', 'a')
			&& associationCount < 16) {
			associations[associationCount++] = box;
		}
	}
	if (!cursor.ok || container.data == NULL)
		return B_BAD_DATA;

	// ipco: the properties, numbered from 1 in their order
	uint32 count = 0;
	Cursor counter(container.data, container.size);
	while (next_box(counter, box)) {
		if (++count > kMaxItems)
			return B_BAD_DATA;
	}
	if (!counter.ok)
		return B_BAD_DATA;
	fProperties = new (std::nothrow) HEIFProperty[count > 0 ? count : 1];
	if (fProperties == NULL)
		return B_NO_MEMORY;
	Cursor reader(container.data, container.size);
	while (fPropertyCount < count && next_box(reader, box)) {
		fProperties[fPropertyCount].type = box.type;
		fProperties[fPropertyCount].data = box.data;
		fProperties[fPropertyCount].size = box.size;
		fPropertyCount++;
	}

	for (uint32 i = 0; i < associationCount; i++) {
		status_t status = _ParseAssociations(associations[i].data,
			associations[i].size);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


status_t
HEIFReader::_ParseAssociations(const uint8* data, size_t size)
{
	uint32 base = fItemPropertyCount;
	for (int pass = 0; pass < 2; pass++) {
		Cursor cursor(data, size);
		uint32 version = (uint32)cursor.Read(1);
		uint32 flags = (uint32)cursor.Read(3);
		uint32 count = (uint32)cursor.Read(4);
		if (!cursor.ok || count > kMaxItems)
			return B_BAD_DATA;

		uint32 total = 0;
		for (uint32 i = 0; i < count; i++) {
			uint32 id = (uint32)cursor.Read(version < 1 ? 2 : 4);
			uint32 associationCount = (uint32)cursor.Read(1);
			HEIFItem* item = pass == 1 ? _FindItem(id) : NULL;
			if (item != NULL) {
				item->firstProperty = base + total;
				item->propertyCount = 0;
			}
			for (uint32 j = 0; j < associationCount; j++) {
				uint32 index = (uint32)cursor.Read((flags & 1) != 0 ? 2 : 1);
				index &= (flags & 1) != 0 ? 0x7fff : 0x7f;
				if (!cursor.ok || index > fPropertyCount)
					return B_BAD_DATA;
				if (index == 0)
					continue;
				if (pass == 1) {
					fItemProperties[base + total] = index - 1;
					if (item != NULL)
						item->propertyCount++;
				}
				total++;
			}
			if (item != NULL && item->propertyCount == 0)
				item->firstProperty = 0;
		}

		if (pass == 0) {
			if (base + total > kMaxEntries)
				return B_BAD_DATA;
			uint32* properties = new (std::nothrow)
				uint32[base + total > 0 ? base + total : 1];
			if (properties == NULL)
				return B_NO_MEMORY;
			if (fItemProperties != NULL) {
				memcpy(properties, fItemProperties, base * sizeof(uint32));
				delete[] fItemProperties;
			}
			fItemProperties = properties;
			fItemPropertyCount = base + total;
		}
	}
	return B_OK;
}
