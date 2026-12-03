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
	uint32 offset = (uint64)pos % kClusterSize;

	cluster_t cluster = fInode->StartCluster();
	for (uint64 i = 0; i < clusterIndex; i++) {
		if (i >= fVolume->SuperBlock().ClusterCount())
			return B_BAD_DATA;
		cluster = fInode->NextCluster(cluster);
		if (cluster == EXFAT_CLUSTER_END)
			return B_BAD_DATA;
	}
	fsblock_t block;
	if (fVolume->ClusterToBlock(cluster, block) != B_OK)
		return B_BAD_DATA;
	physical = block * kBlockSize + offset;

	uint64 remainingClusters = ((uint64)fSize - 1) / kClusterSize
		- clusterIndex + 1;
	uint64 contiguousClusters = 1;
	while (contiguousClusters < remainingClusters
		&& contiguousClusters < fVolume->SuperBlock().ClusterCount()) {
		cluster_t next = fInode->NextCluster(cluster);
		if ((uint64)next != (uint64)cluster + 1)
			break;
		cluster = next;
		contiguousClusters++;
	}
	*_length = min_c((off_t)(contiguousClusters * kClusterSize - offset),
		fSize - pos);
	TRACE("inode %" B_PRIdINO ": cluster %" B_PRIu64 ", pos %" B_PRIdOFF ", %"
		B_PRIdOFF "\n", fInode->ID(), clusterIndex, pos, physical);
	return B_OK;
}

