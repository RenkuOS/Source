/*
 * Copyright 2020 Suhel Mehta, mehtasuhel@gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#include "Volume.h"

#include "DeviceOpener.h"
#include "Inode.h"


#define TRACE_UFS2
#ifdef TRACE_UFS2
#define TRACE(x...) dprintf("\33[34mufs2:\33[0m " x);
#else
#define TRACE(x...) ;
#endif
#define ERROR(x...) dprintf("\33[34mufs2:\33[0m " x)


bool
ufs2_super_block::IsMagicValid()
{
	return fs_magic == FS_UFS2_MAGIC;
}


bool
ufs2_super_block::IsValid()
{
	if (!IsMagicValid())
		return false;

	// block and fragment sizes must be powers of two, with between one and
	// eight fragments per block
	if (fs_bsize < 4096 || fs_bsize > 65536
		|| (fs_bsize & (fs_bsize - 1)) != 0
		|| fs_fsize < 512 || fs_fsize > fs_bsize
		|| (fs_fsize & (fs_fsize - 1)) != 0
		|| fs_frag != fs_bsize / fs_fsize || fs_frag > 8) {
		return false;
	}

	// these are used as divisors and shifts
	if (fs_fragshift < 0 || fs_fragshift > 3
		|| (1 << fs_fragshift) != fs_frag
		|| fs_bshift < 12 || fs_bshift > 16
		|| (1 << fs_bshift) != fs_bsize
		|| fs_fshift < 9 || fs_fshift > 16
		|| (1 << fs_fshift) != fs_fsize
		|| fs_ipg == 0 || fs_fpg <= 0
		|| fs_inopb == 0 || fs_inopb > (u_int32_t)fs_bsize) {
		return false;
	}

	return true;
}


const char*
Volume::Name() const
{
	// The name may be empty, in that case, userspace will generate one.
	return fSuperBlock.fs_volname;
}


bool
Volume::IsValidSuperBlock()
{
	return fSuperBlock.IsValid();
}


Volume::Volume(fs_volume *volume)
	: fFSVolume(volume),
	fRootNode(NULL)
{
	fFlags = 0;
	mutex_init(&fLock, "ufs2 volume");
	TRACE("Volume::Volume() : Initialising volume\n");
}


Volume::~Volume()
{
	mutex_destroy(&fLock);
	TRACE("Volume::Destructor : Removing Volume\n");
}


status_t
Volume::Identify(int fd, ufs2_super_block *superBlock)
{
	if (read_pos(fd, SBLOCK_UFS2, superBlock,
		sizeof(ufs2_super_block)) != sizeof(ufs2_super_block))
		return B_IO_ERROR;

	if (!superBlock->IsMagicValid())
		return B_BAD_VALUE;

	if (!superBlock->IsValid()) {
		ERROR("Invalid superblock! Identify failed!!\n");
		return B_BAD_VALUE;
	}

	return B_OK;
}


status_t
Volume::Mount(const char *deviceName, uint32 flags)
{
	TRACE("Mounting volume... Please wait.\n");
	flags |= B_MOUNT_READ_ONLY;
	if ((flags & B_MOUNT_READ_ONLY) != 0)
	{
		TRACE("Volume is read only\n");
	}
	else
	{
		TRACE("Volume is read write\n");
	}

	DeviceOpener opener(deviceName, (flags & B_MOUNT_READ_ONLY) != 0
									? O_RDONLY:O_RDWR);
	fDevice = opener.Device();
	if (fDevice < B_OK) {
		ERROR("Could not open device\n");
		return fDevice;
	}

	if (opener.IsReadOnly())
		fFlags |= VOLUME_READ_ONLY;

	status_t status = Identify(fDevice, &fSuperBlock);
	if (status != B_OK) {
		ERROR("Invalid super block\n");
		return status;
	}

	TRACE("Valid super block\n");

	fRootNode = new(std::nothrow) Inode(this, UFS2_ROOT);
	if (fRootNode == NULL)
		return B_NO_MEMORY;

	status = fRootNode->InitCheck();
	if (status == B_OK) {
		status = publish_vnode(this->FSVolume(), UFS2_ROOT, (void*)fRootNode,
			&gufs2VnodeOps, fRootNode->Mode(), 0);
	}
	if (status != B_OK) {
		ERROR("Could not publish the root node\n");
		delete fRootNode;
		fRootNode = NULL;
		return status;
	}

	opener.Keep();
	return B_OK;

}


status_t
Volume::Unmount()
{
	TRACE("Unmounting the volume");

	TRACE("Closing device");
	close(fDevice);

	return B_OK;
}
