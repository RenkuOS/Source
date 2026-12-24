/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * A reader for the HEIF container (ISO/IEC 23008-12 on ISO/IEC 14496-12):
 * the items of the meta box, their data, properties and references.
 */
#ifndef HEIF_READER_H
#define HEIF_READER_H

#include <SupportDefs.h>


#define HEIF_FOURCC(a, b, c, d) \
	((uint32)(a) << 24 | (uint32)(b) << 16 | (uint32)(c) << 8 | (uint32)(d))


struct HEIFProperty {
	uint32			type;
	const uint8*	data;		// the box payload, after its 8-byte header
	size_t			size;
};


struct HEIFItem {
	uint32			id;
	uint32			type;

	// location (iloc)
	bool			located;
	uint8			constructionMethod;
	uint32			firstExtent;
	uint32			extentCount;

	// properties (ipma), as indices into the property list, in their order
	uint32			firstProperty;
	uint32			propertyCount;
};


struct HEIFReference {
	uint32			type;
	uint32			from;
	uint32			firstTarget;
	uint32			targetCount;
};


class HEIFReader {
public:
								HEIFReader();
								~HEIFReader();

			// The data must stay valid as long as the reader is used.
			status_t			Parse(const uint8* data, size_t size);

			uint32				PrimaryItemID() const { return fPrimary; }
			const HEIFItem*		FindItem(uint32 id) const;

			// The property of the given type, the last one if there are
			// several. NULL if the item has none.
			const HEIFProperty*	FindProperty(const HEIFItem* item,
									uint32 type) const;
			const HEIFProperty*	PropertyAt(const HEIFItem* item,
									uint32 index) const;

			uint32				CountReferences() const
									{ return fReferenceCount; }
			const HEIFReference& ReferenceAt(uint32 index) const
									{ return fReferences[index]; }
			// The references of an item with the given type. The standard
			// allows one such box for an item; the first counts.
			const HEIFReference* FindReference(uint32 from,
									uint32 type) const;
			// The items a reference points at, in their order.
			const uint32*		Targets(const HEIFReference& reference) const
									{ return fTargets
										+ reference.firstTarget; }

			// The item's data, in one buffer the caller frees with delete[].
			status_t			ItemData(const HEIFItem* item, uint8** _data,
									size_t* _size, size_t maxSize) const;

private:
			struct Extent {
				uint64			offset;
				uint64			length;
			};

			status_t			_ParseMeta(const uint8* data, size_t size);
			status_t			_ParseItemInfo(const uint8* data, size_t size);
			status_t			_ParseLocations(const uint8* data,
									size_t size);
			status_t			_ParseReferences(const uint8* data,
									size_t size);
			status_t			_ParseProperties(const uint8* data,
									size_t size);
			status_t			_ParseAssociations(const uint8* data,
									size_t size);
			HEIFItem*			_FindItem(uint32 id);

			const uint8*		fData;
			size_t				fSize;
			const uint8*		fItemData;		// idat
			size_t				fItemDataSize;

			uint32				fPrimary;
			HEIFItem*			fItems;			// sorted by id
			uint32				fItemCount;
			Extent*				fExtents;
			HEIFProperty*		fProperties;
			uint32				fPropertyCount;
			uint32*				fItemProperties;	// ipma: property indices
			uint32				fItemPropertyCount;
			HEIFReference*		fReferences;
			uint32				fReferenceCount;
			uint32*				fTargets;
};


#endif	// HEIF_READER_H
