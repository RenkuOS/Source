/*
 * Copyright 2011, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2014 Haiku, Inc. All rights reserved.
 * Copyright 2026 Janos Szenfner.
 * Copyright 2026 R5OS Contributors.
 *
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Jérôme Duval, korli@users.berlios.de
 *		John Scipione, jscipione@gmail.com
 */


#include "DirectoryIterator.h"
#include "Inode.h"


//#define TRACE_EXFAT
#ifdef TRACE_EXFAT
#	define TRACE(x...) dprintf("\33[34mexfat:\33[0m " x)
#else
#	define TRACE(x...) ;
#endif

#define ERROR(x...) dprintf("\33[34mexfat:\33[0m " x)


//	#pragma mark - DirectoryIterator


DirectoryIterator::DirectoryIterator(Inode* inode)
	:
	fOffset(-2),
	fCluster(inode->StartCluster()),
	fInode(inode),
	fBlock(inode->GetVolume()),
	fCurrent(NULL),
	fClusterChainCount(0)
{
	TRACE("DirectoryIterator::DirectoryIterator() %" B_PRIu32 "\n", fCluster);
}


DirectoryIterator::~DirectoryIterator()
{
}


status_t
DirectoryIterator::InitCheck()
{
	return B_OK;
}


status_t
DirectoryIterator::GetNext(char* name, size_t* _nameLength, ino_t* _id,
	EntryVisitor* visitor)
{
	if (fCluster == EXFAT_CLUSTER_END)
		return B_ENTRY_NOT_FOUND;

	if (fOffset == -2) {
		if (*_nameLength < 3)
			return B_BUFFER_OVERFLOW;

		*_nameLength = 2;
		strlcpy(name, "..", *_nameLength + 1);
		if (fInode->ID() == 1)
			*_id = fInode->ID();
		else
			*_id = fInode->Parent();

		fOffset = -1;
		TRACE("DirectoryIterator::GetNext() found \"..\"\n");

		return B_OK;
	} else if (fOffset == -1) {
		if (*_nameLength < 2)
			return B_BUFFER_OVERFLOW;

		*_nameLength = 1;
		strlcpy(name, ".", *_nameLength + 1);
		*_id = fInode->ID();
		fOffset = 0;
		TRACE("DirectoryIterator::GetNext() found \".\"\n");

		return B_OK;
	}

	// where the entry starts: an entry whose name does not fit the buffer
	// is returned again by the next call
	int64 offset = fOffset;
	cluster_t cluster = fCluster;
	uint32 clusterChainCount = fClusterChainCount;
	off_t block = fCurrent != NULL ? fBlock.BlockNumber() : -1;

	size_t utf16CodeUnitCount = EXFAT_FILENAME_MAX_LENGTH / sizeof(uint16);
	uint16 utf16Name[utf16CodeUnitCount];
	status_t status = _GetNext(utf16Name, &utf16CodeUnitCount, _id, visitor);
	if (status == B_OK) {
		// _GetNext() made sure that the name is complete and not empty
		ssize_t lengthOrStatus = utf16le_to_utf8(utf16Name, utf16CodeUnitCount,
			name, *_nameLength);
		if (lengthOrStatus == B_NAME_TOO_LONG) {
			// read_dir() asks again with a fresh buffer; without going back
			// the entry would be skipped
			status = _Restore(offset, cluster, clusterChainCount, block);
			if (status == B_OK)
				status = B_BUFFER_OVERFLOW;
		} else if (lengthOrStatus < 0)
			status = (status_t)lengthOrStatus;
		else
			*_nameLength = (size_t)lengthOrStatus;
	}

	if (status == B_OK) {
		TRACE("DirectoryIterator::GetNext() cluster: %" B_PRIu32 " id: "
			"%" B_PRIdINO " name: \"%s\", length: %zu\n", fInode->Cluster(),
			*_id, name, *_nameLength);
	} else if (status != B_ENTRY_NOT_FOUND && status != B_BUFFER_OVERFLOW) {
		// B_BUFFER_OVERFLOW is normal: read_dir() asks again
		ERROR("DirectoryIterator::GetNext() (%s)\n", strerror(status));
	}

	return status;
}


//!	Goes back to a position GetNext() saved before reading an entry.
status_t
DirectoryIterator::_Restore(int64 offset, cluster_t cluster,
	uint32 clusterChainCount, off_t block)
{
	fOffset = offset;
	fCluster = cluster;
	fClusterChainCount = clusterChainCount;
	fCurrent = NULL;
	if (block < 0) {
		fBlock.Unset();
		return B_OK;
	}

	const uint8* blockData = fBlock.SetTo(block);
	if (blockData == NULL)
		return B_IO_ERROR;
	// fCurrent is the entry before fOffset
	fCurrent = (struct exfat_entry*)blockData
		+ (fOffset - 1) % fInode->GetVolume()->EntriesPerBlock();
	return B_OK;
}


status_t
DirectoryIterator::Lookup(const char* name, size_t nameLength, ino_t* _id)
{
	if (strcmp(name, ".") == 0) {
		*_id = fInode->ID();
		return B_OK;
	} else if (strcmp(name, "..") == 0) {
		if (fInode->ID() == 1)
			*_id = fInode->ID();
		else
			*_id = fInode->Parent();

		return B_OK;
	}

	Rewind();
	fOffset = 0;

	size_t utf16CodeUnitCount = EXFAT_FILENAME_MAX_LENGTH / sizeof(uint16);
	uint16 utf16Name[utf16CodeUnitCount];
	while (_GetNext(utf16Name, &utf16CodeUnitCount, _id) == B_OK) {
		char utf8Name[nameLength + 1];
		ssize_t lengthOrStatus = utf16le_to_utf8(utf16Name, utf16CodeUnitCount,
			utf8Name, sizeof(utf8Name));
		if (lengthOrStatus > 0 && (size_t)lengthOrStatus == nameLength
			&& strncmp(utf8Name, name, nameLength) == 0) {
			TRACE("DirectoryIterator::Lookup() found ID %" B_PRIdINO "\n",
				*_id);
			return B_OK;
		}
		utf16CodeUnitCount = EXFAT_FILENAME_MAX_LENGTH / sizeof(uint16);
	}

	TRACE("DirectoryIterator::Lookup() not found %s\n", name);

	return B_ENTRY_NOT_FOUND;
}


status_t
DirectoryIterator::LookupEntry(EntryVisitor* visitor)
{
	fCluster = fInode->Cluster();
	fOffset = fInode->Offset();
	fClusterChainCount = 0;
	fCurrent = NULL;

	size_t utf16CodeUnitCount = EXFAT_FILENAME_MAX_LENGTH / sizeof(uint16);
	uint16 utf16Name[utf16CodeUnitCount];
	return _GetNext(utf16Name, &utf16CodeUnitCount, NULL, visitor);
}


status_t
DirectoryIterator::Rewind()
{
	fOffset = -2;
	fCluster = fInode->StartCluster();
	fClusterChainCount = 0;
	fCurrent = NULL;
	return B_OK;
}


void
DirectoryIterator::Iterate(EntryVisitor &visitor)
{
	fOffset = 0;
	fCluster = fInode->StartCluster();
	fClusterChainCount = 0;
	fCurrent = NULL;

	while (_NextEntry() == B_OK) {
		switch (fCurrent->type) {
			case EXFAT_ENTRY_TYPE_BITMAP:
				visitor.VisitBitmap(fCurrent);
				break;
			case EXFAT_ENTRY_TYPE_UPPERCASE:
				visitor.VisitUppercase(fCurrent);
				break;
			case EXFAT_ENTRY_TYPE_LABEL:
				visitor.VisitLabel(fCurrent);
				break;
			case EXFAT_ENTRY_TYPE_FILE:
				visitor.VisitFile(fCurrent);
				break;
			case EXFAT_ENTRY_TYPE_FILEINFO:
				visitor.VisitFileInfo(fCurrent);
				break;
			case EXFAT_ENTRY_TYPE_FILENAME:
				visitor.VisitFilename(fCurrent);
				break;
		}
	}
}


status_t
DirectoryIterator::_GetNext(uint16* utf16Name, size_t* _codeUnitCount,
	ino_t* _id, EntryVisitor* visitor)
{
	size_t nameMax = *_codeUnitCount;
	size_t nameIndex = 0;
	size_t expectedLength = 0;
	status_t status;
	int32 chunkCount = 1;
	bool inFile = false;
	bool fileInfoSeen = false;
	bool skipSet = false;

	while ((status = _NextEntry()) == B_OK) {
		TRACE("DirectoryIterator::_GetNext() %" B_PRIu32 "/%p, type 0x%x, "
			"offset %" B_PRId64 "\n", fInode->Cluster(), fCurrent,
			fCurrent->type, fOffset);
		if (skipSet) {
			chunkCount--;
			if (chunkCount <= 0) {
				skipSet = false;
				inFile = false;
				nameIndex = 0;
				expectedLength = 0;
				fileInfoSeen = false;
				*_codeUnitCount = nameMax;
				chunkCount = 1;
			}
			continue;
		}
		if (fCurrent->type == EXFAT_ENTRY_TYPE_FILE) {
			if (inFile && chunkCount > 0)
				return B_BAD_DATA;
			inFile = true;
			fileInfoSeen = false;
			nameIndex = 0;
			expectedLength = 0;
			*_codeUnitCount = nameMax;
			chunkCount = fCurrent->file.chunkCount;
			if (chunkCount < 2)
				return B_BAD_DATA;
			if (_id != NULL) {
				*_id = fInode->GetVolume()->GetIno(fCluster, fOffset - 1,
					fInode->ID(), fInode->StartCluster(),
					(uint64)fInode->Size(), fInode->StreamFlags(),
					fInode->ID() == 1);
				if (*_id == 0)
					return B_NO_MEMORY;
			}
			TRACE("DirectoryIterator::_GetNext() File chunkCount %" B_PRId32
				"\n", chunkCount);
			if (visitor != NULL)
				visitor->VisitFile(fCurrent);
		} else if (fCurrent->type == EXFAT_ENTRY_TYPE_FILEINFO) {
			if (!inFile) {
				// The entries before this one were removed since the last
				// call, and a new one that starts there reaches up to here.
				continue;
			}
			if (fileInfoSeen || chunkCount <= 0)
				return B_BAD_DATA;
			chunkCount--;
			expectedLength = (size_t)fCurrent->file_info.name_length;
			if (expectedLength == 0 || expectedLength > nameMax)
				return B_BAD_DATA;
			*_codeUnitCount = expectedLength;
			fileInfoSeen = true;
			TRACE("DirectoryIterator::_GetNext() Filename chunk: %" B_PRId32
				", code unit count: %" B_PRIu8 "\n", chunkCount, *_codeUnitCount);
			if (visitor != NULL)
				visitor->VisitFileInfo(fCurrent);
		} else if (fCurrent->type == EXFAT_ENTRY_TYPE_FILENAME) {
			if (!inFile)
				continue;
			if (!fileInfoSeen || chunkCount <= 0 || nameIndex >= expectedLength)
				return B_BAD_DATA;
			chunkCount--;
			size_t avail = expectedLength - nameIndex;
			size_t copyUnits = sizeof(fCurrent->file_name.name) / sizeof(uint16);
			if (copyUnits > avail)
				copyUnits = avail;
			if (copyUnits > 0) {
				memcpy(utf16Name + nameIndex, fCurrent->file_name.name,
					copyUnits * sizeof(uint16));
				nameIndex += copyUnits;
			}
			TRACE("DirectoryIterator::_GetNext() Filename index: %zu\n",
				nameIndex);
			if (visitor != NULL)
				visitor->VisitFilename(fCurrent);
		} else if (inFile && chunkCount > 0 && (fCurrent->type & 0xe0) == 0xe0) {
			// Skip unknown benign secondary entries (0xE0-0xFF)
			chunkCount--;
		} else if (inFile && chunkCount > 0 && (fCurrent->type & 0xc0) == 0xc0) {
			// Unknown critical secondary entry (0xC2-0xDF): skip the entire set
			// and continue with the next primary entry in the directory.
			chunkCount--;
			if (chunkCount > 0) {
				skipSet = true;
			} else {
				inFile = false;
				nameIndex = 0;
				*_codeUnitCount = nameMax;
				chunkCount = 1;
			}
			continue;
		}

		if (chunkCount <= 0) {
			if (!fileInfoSeen || nameIndex != expectedLength)
				return B_BAD_DATA;
			break;
		}
	}

	// The name length must not be zero, and the name entries must have
	// supplied all of it; otherwise the caller would use uninitialized
	// parts of the name buffer.
	if (status == B_OK
		&& (*_codeUnitCount == 0 || *_codeUnitCount > nameIndex)) {
		*_codeUnitCount = 0;
		status = B_BAD_DATA;
	}

#ifdef TRACE_EXFAT
	if (status == B_OK) {
		size_t utf8Length = B_FILE_NAME_LENGTH * 4;
		char utf8Name[utf8Length + 1];
		ssize_t length = utf16le_to_utf8(utf16Name, *_codeUnitCount, utf8Name,
			utf8Length);
		if (length > 0) {
			TRACE("DirectoryIterator::_GetNext() found name: \"%s\", "
				"length: %d\n", utf8Name, length);
		}
	}
#endif

	return status;
}


status_t
DirectoryIterator::_NextEntry()
{
	if (fInode->Size() > 0
		&& (uint64)fOffset * 32 >= (uint64)fInode->Size())
		return B_ENTRY_NOT_FOUND;
	if (fCurrent == NULL) {
		fsblock_t block;
		if (fInode->GetVolume()->ClusterToBlock(fCluster, block) != B_OK)
			return B_BAD_DATA;
		block += (fOffset / fInode->GetVolume()->EntriesPerBlock())
			% (1 << fInode->GetVolume()->SuperBlock().BlocksPerClusterShift());
		TRACE("DirectoryIterator::_NextEntry() init to block %" B_PRIu64 "\n",
			block);
		const uint8* blockData = fBlock.SetTo(block);
		if (blockData == NULL)
			return B_IO_ERROR;
		fCurrent = (struct exfat_entry*)blockData
			+ fOffset % fInode->GetVolume()->EntriesPerBlock();
	} else if ((fOffset % fInode->GetVolume()->EntriesPerBlock()) == 0) {
		fsblock_t block;
		if ((fOffset % fInode->GetVolume()->EntriesPerCluster()) == 0) {
			if (fClusterChainCount
					>= fInode->GetVolume()->SuperBlock().ClusterCount())
				return B_BAD_DATA;
			fClusterChainCount++;
			fCluster = fInode->NextCluster(fCluster);
			if (fCluster < 2 || fCluster >= 0xfffffff8)
				return B_ENTRY_NOT_FOUND;

			if (fInode->GetVolume()->ClusterToBlock(fCluster, block) != B_OK)
				return B_BAD_DATA;
		} else
			block = fBlock.BlockNumber() + 1;

		TRACE("DirectoryIterator::_NextEntry() block %" B_PRIu64 "\n", block);
		const uint8* blockData = fBlock.SetTo(block);
		if (blockData == NULL)
			return B_IO_ERROR;
		fCurrent = (struct exfat_entry*)blockData;
	} else
		fCurrent++;

	if (fCurrent->type == 0) {
		// Stay here: an entry can be added before the next call.
		fCurrent = NULL;
		return B_ENTRY_NOT_FOUND;
	}

	fOffset++;
	return B_OK;
}
