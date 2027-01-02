/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef INODE_H
#define INODE_H


#include "Volume.h"


struct io_cookie;


static inline uint64
blocks_for(off_t size)
{
	return ((uint64)size + F2FS_BLOCK_SIZE - 1) / F2FS_BLOCK_SIZE;
}


static const uint32 kMaxDirectoryBlocks = UINT32_MAX / F2FS_ENTRIES_PER_BLOCK
	- 1024;
	// so that a position in a directory fits into 32 bits


/*!	The header of an inode is kept in the object; methods that change it need
	WriteBack() afterwards. Everything else stays in the block.
*/
class Inode {
public:
								Inode(Volume* volume, ino_t id);
								~Inode();

			status_t			Init();
			status_t			InitNew(Inode* parent, const char* name,
									mode_t mode);
			status_t			CreateFileCache();

			Volume*				GetVolume() const { return fVolume; }
			ino_t				ID() const { return fID; }
			mode_t				Mode() const { return fMode; }
			bool				IsFile() const { return S_ISREG(fMode); }
			bool				IsDirectory() const { return S_ISDIR(fMode); }
			bool				IsSymLink() const { return S_ISLNK(fMode); }
			bool				IsProtected() const
									// may not be deleted or renamed either
									{ return (fFlags & (F2FS_INODE_IMMUTABLE
										| F2FS_INODE_APPEND_ONLY)) != 0; }
			bool				IsCompressed() const
									{ return IsFile() && (fFlags
										& F2FS_INODE_COMPRESSED) != 0; }
			bool				IsEncrypted() const
									{ return (fAdvise
										& F2FS_ADVISE_ENCRYPTED) != 0; }
			off_t				Size() const { return fSize; }
			uint32				LinkCount() const { return fLinkCount; }
			void*				FileCache() const { return fFileCache; }
			bool				IsDirty() const
									// Changed after the last checkpoint? Needs
									// the volume's lock.
									{ return fChangeVersion
										== fVolume->Version(); }
			rw_lock*			WriteLock() { return &fWriteLock; }

			void				FillStat(struct stat& stat) const;
			status_t			CheckPermissions(int accessMode) const;
			status_t			CheckWritable() const;

			// file data; these lock for themselves
			status_t			ReadPages(off_t pos, const iovec* vecs,
									size_t count, size_t* _length);
			status_t			WritePages(off_t pos, const iovec* vecs,
									size_t count, size_t* _length);
#ifndef FS_SHELL
			status_t			IO(io_request* request);
#endif
			status_t			Write(void* cookie, off_t pos,
									const void* buffer, size_t* _length,
									bool append);
			status_t			SetSize(off_t size);

			// all others need the volume's lock, and those that change
			// something a started transaction
			status_t			WriteBack();
			status_t			UpdateStat(const struct stat& stat,
									uint32 mask);
			void				Touch(bool modified);
			void				ChangeLinkCount(int32 change)
									{ fLinkCount += change; }
			status_t			SetName(ino_t parent, const char* name);
			status_t			Delete();

			status_t			ReadLink(char* buffer, size_t* _size);
			status_t			SetLink(const char* path);

			// directories
			status_t			Lookup(const char* name, ino_t* _id);
			status_t			GetNextEntry(uint32& position, char* name,
									size_t* _length, ino_t* _id);
			status_t			AddEntry(const char* name, ino_t id,
									mode_t mode);
			status_t			RemoveEntry(const char* name);
			status_t			ReplaceEntry(const char* name, ino_t id,
									mode_t mode);
			status_t			IsEmpty();

			// extended attributes
			uint32				XattrNode() const { return fXattrNode; }
			void				SetXattrNode(uint32 nid) { fXattrNode = nid; }
			uint32				InlineXattrSize() const
									{ return (fInline & F2FS_INLINE_XATTR) != 0
										? fXattrAddresses * 4 : 0; }
			uint32				InlineXattrOffset() const
									{ return F2FS_ADDRESSES_PER_INODE
										- fXattrAddresses; }
			void				AddBlocks(int32 count) { fBlocks += count; }

private:
			struct EntryArea;
			class DirectoryBlock;

			uint32				_AddressCount() const
									{ return F2FS_ADDRESSES_PER_INODE
										- fExtraAddresses - fXattrAddresses; }
			uint32				_InlineSize() const
									{ return (_AddressCount() - 1) * 4; }
			uint8*				_InlineData(const NodeBlock& node) const
									{ return (uint8*)(node.Node().inode
										.addresses + fExtraAddresses + 1); }
			uint64				_MaxBlocks() const;
			status_t			_InitFrom(const f2fs_inode& node);

			status_t			_GetDataNode(uint64 block, bool create,
									NodeBlock& node, uint32& index,
									uint32& count);
			uint32				_Address(const NodeBlock& node, uint32 index)
									const;
			status_t			_SetAddress(NodeBlock& node, uint32 index,
									uint32 address);
			status_t			_AllocateData(NodeBlock& node, uint32 index,
									uint32* _block);
			status_t			_FreeData(uint32 address);
			status_t			_Truncate(uint64 firstBlock);
			status_t			_TruncateNode(uint32 nid, uint32 number,
									int32 depth, uint64 start,
									uint64 firstBlock, bool* _freed);

			status_t			_ReserveBlocks(uint64 first, uint64 end);
			uint64				_FindHole(uint64 first, uint64 end);
			status_t			_ClearTail(off_t from, off_t to);
			status_t			_ClearTailOnDisk(off_t from);
			status_t			_ShrinkInlineData(off_t size);
			status_t			_MoveInlineData();
			status_t			_Map(off_t pos, size_t length,
									file_io_vec& vec);
			status_t			_MapForWrite(off_t pos, size_t length,
									file_io_vec* vecs, size_t maxCount,
									size_t* _count, size_t* _length);
			status_t			_ReadBlock(uint32 address, void* buffer);
#ifndef FS_SHELL
			status_t			_TransferUserPages(off_t pos,
									const iovec* vecs, size_t count,
									size_t* _length, bool write);
			status_t			_WriteMapped(const struct io_cookie* cookie,
									io_request* request, void* buffer);
	static	status_t			_GetVecsHook(void* cookie, io_request* request,
									off_t offset, size_t size,
									file_io_vec* vecs, size_t* _count);
	static	status_t			_FinishedHook(void* cookie,
									io_request* request, status_t status,
									bool partialTransfer,
									size_t bytesTransferred);
#endif

			EntryArea			_InlineEntries(const NodeBlock& node) const;
			status_t			_GetDirectoryBlock(uint32 index, bool writable,
									DirectoryBlock& block);
			status_t			_Find(const char* name, bool writable,
									NodeBlock& node, DirectoryBlock& block,
									EntryArea& area, uint32& slot,
									uint32* _blockIndex = NULL);
			status_t			_MoveInlineEntries();

private:
			Volume*				fVolume;
			ino_t				fID;
			rw_lock				fWriteLock;
				// held while the size changes and data goes to the file cache
			void*				fFileCache;

			mode_t				fMode;
			uint8				fAdvise;
			uint8				fInline;
			uid_t				fUID;
			gid_t				fGID;
			uint32				fLinkCount;
			off_t				fSize;
			uint64				fBlocks;
			struct timespec		fAccessTime;
			struct timespec		fChangeTime;
			struct timespec		fModificationTime;
			struct timespec		fCreationTime;
			uint32				fDepth;
			uint8				fLevel;
			uint32				fXattrNode;
			uint32				fFlags;
			uint32				fDevice;
			uint32				fExtraAddresses;
			uint32				fXattrAddresses;
			bool				fHasExtent;
			uint64				fChangeVersion;
									// the last checkpoint before the change
};


#endif	// INODE_H
