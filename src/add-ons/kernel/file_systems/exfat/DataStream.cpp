/*
 * Copyright 2011, Haiku Inc. All rights reserved.
 * Copyright 2026 R5OS Contributors.
 * This file may be used under the terms of the MIT License.
 *
 * Authors:
 *		Jérôme Duval
 */


#include "DataStream.h"

#include "Volume.h"
#include "exfat_update.h"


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
DataStream::FindBlock(off_t pos, off_t& physical, off_t *_length, off_t maxRun)
{
	if (pos < 0)
		return B_BAD_VALUE;
	if (pos >= fSize) {
		TRACE("FindBlock: offset larger than size\n");
		return B_ENTRY_NOT_FOUND;
	}
	cluster_t cluster = fInode->StartCluster();
	exfat_disk* disk = fVolume->Disk();
	uint32 heap = disk->cluster_count + 1;
	if (cluster < 2 || cluster > heap) {
		static int32 sMapReport = 0;
		if (atomic_add(&sMapReport, 1) == 0) {
			dprintf("exfat: map ino %" B_PRIdINO " pos %" B_PRIdOFF
				" cluster %" B_PRIu32 " heap %" B_PRIu32 "\n",
				fInode->ID(), pos, cluster, heap);
		}
		return B_BAD_DATA;
	}
	uint64 clusterIndex = (uint64)pos / kClusterSize;
	uint64 within = (uint64)pos % kClusterSize;
	// a file cannot have more clusters than the volume; this also bounds
	// the walk through a FAT chain with a cycle
	if (clusterIndex >= disk->cluster_count)
		return B_BAD_DATA;
	if (fInode->IsContiguous()) {
		uint64 next = (uint64)cluster + clusterIndex;
		if (next < 2 || next > heap)
			return B_BAD_DATA;
		cluster = (cluster_t)next;
	} else {
		status_t status = _CheckChain(cluster, heap);
		if (status != B_OK)
			return status;
		uint64 from = 0;
		cluster_t recalled = 0;
		if (fInode->RecallChain(clusterIndex, recalled, from))
			cluster = recalled;
		for (uint64 step = from; step < clusterIndex; step++) {
			cluster_t next = fInode->NextCluster(cluster);
			if (next < 2 || next > heap)
				return B_BAD_DATA;
			cluster = next;
		}
		fInode->RememberChain(clusterIndex, cluster);
	}
	uint32 blocksPerCluster = kClusterSize / kBlockSize;
	uint64 block = disk->data_block
		+ (uint64)(cluster - 2) * blocksPerCluster + within / kBlockSize;
	physical = (off_t)(block * kBlockSize + within % kBlockSize);
	// The disk reads and writes whole sectors. The run stays inside the
	// clusters that hold the file, including the bytes past the file's
	// length in its last cluster. A FAT chain stops at the requested
	// length (at most 1 MiB) instead of walking the rest of the file.
	uint64 lastIndex = (uint64)(fSize - 1) / kClusterSize;
	off_t clusterRest = (off_t)(kClusterSize - within);
	off_t limit = maxRun;
	if (limit <= 0 || limit > (off_t)(1024 * 1024))
		limit = (off_t)(1024 * 1024);
	if (limit < clusterRest)
		limit = clusterRest;
	off_t run = (off_t)((lastIndex - clusterIndex + 1) * kClusterSize
		- within);
	if (run > limit)
		run = limit;
	if (!fInode->IsContiguous()) {
		run = clusterRest;
		cluster_t current = cluster;
		for (uint64 covered = clusterIndex; run < limit && covered < lastIndex;
				covered++) {
			cluster_t next = fInode->NextCluster(current);
			if (next != (cluster_t)(current + 1) || next < 2 || next > heap)
				break;
			current = next;
			run += (off_t)kClusterSize;
		}
	}
	if (_length != NULL)
		*_length = run;
	TRACE("inode %" B_PRIdINO ": pos %" B_PRIdOFF ", %" B_PRIdOFF "\n",
		fInode->ID(), pos, physical);
	return B_OK;
}


/*!	A FAT chain that loops back would make reads return the same clusters
	again without an error. The chain is checked once per inode with Brent's
	cycle detection; the write code only adds free clusters to a chain, so
	the result holds until the start cluster changes.
*/
status_t
DataStream::_CheckChain(cluster_t start, uint32 heap)
{
	int32 state = fInode->ChainState();
	if (state != 0)
		return state > 0 ? B_OK : B_BAD_DATA;

	uint64 clusterCount = fVolume->Disk()->cluster_count;
	cluster_t tortoise = start;
	cluster_t hare = start;
	uint64 power = 1;
	uint64 lambda = 0;
	status_t status = B_BAD_DATA;
	// a chain without a loop is at most as long as the volume
	for (uint64 step = 0; step <= clusterCount; step++) {
		cluster_t next = fInode->NextCluster(hare);
		if (next < 2 || next > heap) {
			// the end of the chain; a broken link is reported by the walk
			status = B_OK;
			break;
		}
		hare = next;
		lambda++;
		if (hare == tortoise)
			break;
		if (lambda == power) {
			tortoise = hare;
			power *= 2;
			lambda = 0;
		}
	}

	if (status != B_OK) {
		ERROR("inode %" B_PRIdINO ": the FAT chain from cluster %" B_PRIu32
			" loops\n", fInode->ID(), start);
	}
	fInode->SetChainState(status == B_OK ? 1 : -1);
	return status;
}

