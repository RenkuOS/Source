/*
 * Copyright 2011, Haiku Inc. All rights reserved.
 * This file may be used under the terms of the MIT License.
 *
 * Authors:
 *		Jérôme Duval
 */


#include "DataStream.h"

#include "Volume.h"


//#define TRACE_EXFAT
#ifdef TRACE_EXFAT
#	define TRACE(x...) dprintf("\33[34mexfat:\33[0m " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...)	dprintf("\33[34mexfat:\33[0m " x)


DataStream::DataStream(Volume* volume, Inode* inode, off_t size)
	:
	kBlockSize(volume->BlockSize()),
	kClusterSize(volume->ClusterSize()),
	fVolume(volume),
	fInode(inode),
	fSize(size)
{
	fNumBlocks = size == 0 ? 0 : ((size - 1) / kBlockSize) + 1;
}


DataStream::~DataStream()
{
}


status_t
DataStream::FindBlock(off_t pos, off_t& physical, off_t *_length)
{
	if (pos < 0 || pos >= fSize) {
		TRACE("FindBlock: offset outside file\n");
		return B_ENTRY_NOT_FOUND;
	}
	uint64 clusterIndex = (uint64)pos / kClusterSize;
	if (clusterIndex >= fVolume->SuperBlock().ClusterCount())
		return B_BAD_DATA;
	uint32 offset = (uint64)pos % kClusterSize;

	cluster_t cluster = fInode->StartCluster();
	for (uint64 i = 0; i < clusterIndex; i++) {
		cluster = fInode->NextCluster(cluster);
		if (cluster == EXFAT_CLUSTER_END)
			return B_BAD_DATA;
	}
	fsblock_t block;
	if (fVolume->ClusterToBlock(cluster, block) != B_OK)
		return B_BAD_DATA;
	physical = block * kBlockSize + offset;

	// find out how many of the following clusters are contiguous
	uint32 count = 1;
	for (; count < 64; count++) {
		cluster_t next = fInode->NextCluster(cluster);
		fsblock_t nextBlock;
		if (next != cluster + 1
			|| fVolume->ClusterToBlock(next, nextBlock) != B_OK) {
			break;
		}
		cluster = next;
	}
	if (_length != NULL) {
		*_length = min_c((off_t)count * kClusterSize - offset,
			fSize - pos);
	}
	TRACE("inode %" B_PRIdINO ": cluster %" B_PRIu64 ", pos %" B_PRIdOFF ", %"
		B_PRIdOFF "\n", fInode->ID(), clusterIndex, pos, physical);
	return B_OK;
}

