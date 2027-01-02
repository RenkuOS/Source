/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Extended attributes

	F2FS stores them one after the other: in the inode, and when that part is
	full in one more node. So there are at most about 4 KB for each file.
*/


#include "Attributes.h"


static const char kHaikuPrefix[] = "haiku.";
static const size_t kHaikuPrefixLength = sizeof(kHaikuPrefix) - 1;
static const char kLinuxUserPrefix[] = "linux.user.";
static const size_t kLinuxUserPrefixLength = sizeof(kLinuxUserPrefix) - 1;

static const uint32 kNodeSize = F2FS_BLOCK_SIZE - sizeof(f2fs_node_footer);
static const uint32 kFirstEntry = sizeof(f2fs_xattr_header);


/*!	Of the attributes of Linux, only those of users can be changed; the others
	can be security labels, for example.
*/
static bool
is_writable(const char* name)
{
	return strncmp(name, "linux.", 6) != 0
		|| strncmp(name, kLinuxUserPrefix, kLinuxUserPrefixLength) == 0;
}


Attributes::Attributes(Inode* inode)
	:
	fInode(inode),
	fBuffer(NULL),
	fInlineSize(inode->InlineXattrSize()),
	fSize(fInlineSize + kNodeSize),
	fEnd(kFirstEntry)
{
}


Attributes::~Attributes()
{
	free(fBuffer);
}


status_t
Attributes::Load()
{
	fBuffer = (uint8*)calloc(1, fSize);
	if (fBuffer == NULL)
		return B_NO_MEMORY;

	NodeBlock node(fInode->GetVolume());
	if (fInlineSize > 0) {
		status_t status = node.SetTo(fInode->ID(), fInode->ID());
		if (status != B_OK)
			return status;
		memcpy(fBuffer, node.Node().inode.addresses
			+ fInode->InlineXattrOffset(), fInlineSize);
	}
	if (fInode->XattrNode() != 0) {
		status_t status = node.SetTo(fInode->XattrNode(), fInode->ID(),
			F2FS_XATTR_NODE_OFFSET);
		if (status == B_ENTRY_NOT_FOUND)
			status = B_BAD_DATA;
		if (status != B_OK)
			return status;
		memcpy(fBuffer + fInlineSize, node.Node().xattrs, kNodeSize);
	}

	f2fs_xattr_header* header = (f2fs_xattr_header*)fBuffer;
	if (LE32(header->magic) != F2FS_XATTR_MAGIC) {
		// nothing was stored yet
		memset(fBuffer, 0, fSize);
		header->magic = LE32(F2FS_XATTR_MAGIC);
		header->reference_count = LE32(1);
	}

	const f2fs_xattr_entry* entry;
	uint32 length;
	status_t status;
	while ((status = _EntryAt(fEnd, entry, length)) == B_OK)
		fEnd += length;
	return status == B_ENTRY_NOT_FOUND ? B_OK : status;
}


/*!	Writes everything back. Needs a transaction for three nodes. */
status_t
Attributes::Store()
{
	NodeBlock node(fInode->GetVolume());
	status_t status;

	if (fInlineSize > 0) {
		status = node.SetTo(fInode->ID(), fInode->ID());
		if (status == B_OK)
			status = node.MakeWritable();
		if (status != B_OK)
			return status;
		memcpy(node.WritableNode().inode.addresses
			+ fInode->InlineXattrOffset(), fBuffer, fInlineSize);
	}

	if (fEnd > fInlineSize) {
		uint32 nid = fInode->XattrNode();
		if (nid != 0) {
			status = node.SetTo(nid, fInode->ID(), F2FS_XATTR_NODE_OFFSET);
			if (status == B_OK)
				status = node.MakeWritable();
		} else {
			status = fInode->GetVolume()->Nodes().FindFree(&nid);
			if (status == B_OK) {
				status = node.SetToNew(nid, fInode->ID(),
					F2FS_XATTR_NODE_OFFSET, fInode->IsDirectory());
			}
			fInode->SetXattrNode(nid);
			fInode->AddBlocks(1);
		}
		if (status != B_OK)
			return status;
		memcpy(node.WritableNode().xattrs, fBuffer + fInlineSize, kNodeSize);
	} else if (fInode->XattrNode() != 0) {
		status = node.SetTo(fInode->XattrNode(), fInode->ID(),
			F2FS_XATTR_NODE_OFFSET);
		if (status == B_OK)
			status = node.Free();
		if (status != B_OK)
			return status;
		fInode->SetXattrNode(0);
		fInode->AddBlocks(-1);
	}

	node.Unset();
	fInode->Touch(false);
	return fInode->WriteBack();
}


/*!	Start with a \a position of 0. */
status_t
Attributes::GetNext(uint32& position, Attribute& attribute)
{
	if (position < kFirstEntry)
		position = kFirstEntry;

	const f2fs_xattr_entry* entry;
	uint32 length;
	while (position < fEnd) {
		status_t status = _EntryAt(position, entry, length);
		if (status != B_OK)
			return status;
		position += length;
		if (_Read(entry, attribute))
			return B_OK;
	}
	return B_ENTRY_NOT_FOUND;
}


status_t
Attributes::Find(const char* name, Attribute& attribute)
{
	uint32 offset;
	uint32 length;
	return _Find(name, attribute, offset, length);
}


status_t
Attributes::Set(const char* name, uint32 type, const void* data, size_t size)
{
	if (!is_writable(name))
		return B_NOT_ALLOWED;

	const bool isLinux
		= strncmp(name, kLinuxUserPrefix, kLinuxUserPrefixLength) == 0;
	if (isLinux)
		name += kLinuxUserPrefixLength;

	const size_t prefix = isLinux ? 0 : kHaikuPrefixLength;
	const size_t header = isLinux ? 0 : sizeof(uint32);
	const size_t nameLength = strlen(name) + prefix;
	if (nameLength == 0)
		return B_BAD_VALUE;
	if (nameLength > F2FS_NAME_LENGTH)
		return B_NAME_TOO_LONG;
	if (size > fSize)
		return B_DEVICE_FULL;
	const uint32 length = ROUNDUP(sizeof(f2fs_xattr_entry) + nameLength
		+ header + size, 4);

	const char* fullName = isLinux ? name - kLinuxUserPrefixLength : name;
	Attribute old;
	uint32 oldOffset;
	uint32 oldLength = 0;
	status_t status = _Find(fullName, old, oldOffset, oldLength);
	if (status != B_OK && status != B_ENTRY_NOT_FOUND)
		return status;
	if (status == B_ENTRY_NOT_FOUND)
		oldLength = 0;

	// the list ends with four zero bytes
	if (fEnd - oldLength + length + sizeof(uint32) > fSize)
		return B_DEVICE_FULL;
	if (oldLength > 0)
		Remove(fullName);

	uint8* to = fBuffer + fEnd;
	f2fs_xattr_entry* entry = (f2fs_xattr_entry*)to;
	entry->index = F2FS_XATTR_USER;
	entry->name_length = nameLength;
	entry->value_size = LE16(header + size);
	to += sizeof(f2fs_xattr_entry);
	memcpy(to, kHaikuPrefix, prefix);
	memcpy(to + prefix, name, nameLength - prefix);
	to += nameLength;
	type = LE32(type);
	memcpy(to, &type, header);
	memcpy(to + header, data, size);
	fEnd += length;
	return B_OK;
}


status_t
Attributes::Remove(const char* name)
{
	if (!is_writable(name))
		return B_NOT_ALLOWED;

	Attribute attribute;
	uint32 offset;
	uint32 length;
	status_t status = _Find(name, attribute, offset, length);
	if (status != B_OK)
		return status;

	memmove(fBuffer + offset, fBuffer + offset + length,
		fEnd - offset - length);
	fEnd -= length;
	memset(fBuffer + fEnd, 0, length);
	return B_OK;
}


status_t
Attributes::_EntryAt(uint32 offset, const f2fs_xattr_entry*& entry,
	uint32& length) const
{
	if (offset + sizeof(f2fs_xattr_entry) > fSize)
		return B_ENTRY_NOT_FOUND;
	entry = (const f2fs_xattr_entry*)(fBuffer + offset);
	if (entry->index == 0 && entry->name_length == 0 && entry->value_size == 0)
		return B_ENTRY_NOT_FOUND;

	length = ROUNDUP(sizeof(f2fs_xattr_entry) + entry->name_length
		+ LE16(entry->value_size), 4);
	return length <= fSize - offset ? B_OK : B_BAD_DATA;
}


/*!	Returns false for those that cannot be shown. */
bool
Attributes::_Read(const f2fs_xattr_entry* entry, Attribute& attribute) const
{
	const char* name = (const char*)(entry + 1);
	size_t length = entry->name_length;
	attribute.data = (const uint8*)name + length;
	attribute.size = LE16(entry->value_size);

	const char* prefix;
	switch (entry->index) {
		case F2FS_XATTR_USER:
			prefix = kLinuxUserPrefix;
			break;
		case F2FS_XATTR_TRUSTED:
			prefix = "linux.trusted.";
			break;
		case F2FS_XATTR_SECURITY:
			prefix = "linux.security.";
			break;
		default:
			return false;
	}

	if (entry->index == F2FS_XATTR_USER && length > kHaikuPrefixLength
		&& memcmp(name, kHaikuPrefix, kHaikuPrefixLength) == 0
		&& attribute.size >= sizeof(uint32)) {
		prefix = "";
		name += kHaikuPrefixLength;
		length -= kHaikuPrefixLength;
		memcpy(&attribute.type, attribute.data, sizeof(uint32));
		attribute.type = LE32(attribute.type);
		attribute.data += sizeof(uint32);
		attribute.size -= sizeof(uint32);
	} else
		attribute.type = B_XATTR_TYPE;

	const size_t prefixLength = strlen(prefix);
	if (prefixLength + length >= sizeof(attribute.name))
		return false;
	memcpy(attribute.name, prefix, prefixLength);
	memcpy(attribute.name + prefixLength, name, length);
	attribute.name[prefixLength + length] = '\0';
	return true;
}


status_t
Attributes::_Find(const char* name, Attribute& attribute, uint32& offset,
	uint32& length)
{
	const f2fs_xattr_entry* entry;
	for (offset = kFirstEntry; offset < fEnd; offset += length) {
		status_t status = _EntryAt(offset, entry, length);
		if (status != B_OK)
			return status;
		if (_Read(entry, attribute) && strcmp(attribute.name, name) == 0)
			return B_OK;
	}
	return B_ENTRY_NOT_FOUND;
}
