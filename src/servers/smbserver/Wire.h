/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * SMB2/3 wire constants and little-endian accessors, per MS-SMB2.
 * Constants mirror the smbfs client's SMB2.h (same project, same
 * license); when both are in the tree together they can be unified.
 * Multi-byte fields are read and written through these helpers, never
 * by casting -- no alignment or endianness assumptions.
 */
#ifndef SMB_SERVER_WIRE_H
#define SMB_SERVER_WIRE_H

#include <SupportDefs.h>
#include <stdlib.h>
#include <string.h>


// protocol dialects (MS-SMB2 2.2.3)
static const uint16 SMB2_DIALECT_202	= 0x0202;
static const uint16 SMB2_DIALECT_21		= 0x0210;
static const uint16 SMB2_DIALECT_30		= 0x0300;
static const uint16 SMB2_DIALECT_302	= 0x0302;
static const uint16 SMB2_DIALECT_311	= 0x0311;

// header (MS-SMB2 2.2.1): 64 bytes
static const size_t SMB2_HEADER_SIZE = 64;
static const uint32 SMB2_PROTOCOL_ID = 0x424d53fe;
	// "\xfeSMB"

// header flags
static const uint32 SMB2_FLAGS_SERVER_TO_REDIR		= 0x00000001;
static const uint32 SMB2_FLAGS_ASYNC_COMMAND		= 0x00000002;
static const uint32 SMB2_FLAGS_RELATED_OPERATIONS	= 0x00000004;
static const uint32 SMB2_FLAGS_SIGNED				= 0x00000008;

// commands (MS-SMB2 2.2.1.2)
enum {
	SMB2_NEGOTIATE			= 0x0000,
	SMB2_SESSION_SETUP		= 0x0001,
	SMB2_LOGOFF				= 0x0002,
	SMB2_TREE_CONNECT		= 0x0003,
	SMB2_TREE_DISCONNECT	= 0x0004,
	SMB2_CREATE				= 0x0005,
	SMB2_CLOSE				= 0x0006,
	SMB2_FLUSH				= 0x0007,
	SMB2_READ				= 0x0008,
	SMB2_WRITE				= 0x0009,
	SMB2_LOCK				= 0x000a,
	SMB2_IOCTL				= 0x000b,
	SMB2_CANCEL				= 0x000c,
	SMB2_ECHO				= 0x000d,
	SMB2_QUERY_DIRECTORY	= 0x000e,
	SMB2_CHANGE_NOTIFY		= 0x000f,
	SMB2_QUERY_INFO			= 0x0010,
	SMB2_SET_INFO			= 0x0011,
	SMB2_OPLOCK_BREAK		= 0x0012
};

// NT status codes (MS-ERREF), subset
static const uint32 NT_STATUS_SUCCESS				= 0x00000000;
static const uint32 NT_STATUS_MORE_PROCESSING_REQUIRED	= 0xc0000016;
static const uint32 NT_STATUS_ACCESS_DENIED			= 0xc0000022;
static const uint32 NT_STATUS_INVALID_PARAMETER		= 0xc000000d;
static const uint32 NT_STATUS_NOT_SUPPORTED			= 0xc00000bb;
static const uint32 NT_STATUS_BAD_NETWORK_NAME		= 0xc00000cc;
static const uint32 NT_STATUS_LOGON_FAILURE			= 0xc000006d;
static const uint32 NT_STATUS_INSUFFICIENT_RESOURCES	= 0xc000009a;
static const uint32 NT_STATUS_USER_SESSION_DELETED	= 0xc0000203;
static const uint32 NT_STATUS_NETWORK_NAME_DELETED	= 0xc00000c9;
static const uint32 NT_STATUS_NO_SUCH_FILE			= 0xc000000f;
static const uint32 NT_STATUS_UNEXPECTED_IO_ERROR	= 0xc00000e9;
static const uint32 NT_STATUS_DISK_FULL				= 0xc000007f;

// NEGOTIATE security modes (MS-SMB2 2.2.3)
static const uint16 SMB2_NEGOTIATE_SIGNING_ENABLED	= 0x0001;
static const uint16 SMB2_NEGOTIATE_SIGNING_REQUIRED	= 0x0002;

// NEGOTIATE capabilities (MS-SMB2 2.2.4)
static const uint32 SMB2_GLOBAL_CAP_DFS			= 0x00000001;
static const uint32 SMB2_GLOBAL_CAP_LEASING		= 0x00000002;
static const uint32 SMB2_GLOBAL_CAP_LARGE_MTU	= 0x00000004;
static const uint32 SMB2_GLOBAL_CAP_MULTI_CHANNEL	= 0x00000008;
static const uint32 SMB2_GLOBAL_CAP_ENCRYPTION	= 0x00000040;

// SESSION_SETUP session flags (MS-SMB2 2.2.6)
static const uint16 SMB2_SESSION_FLAG_IS_GUEST	= 0x0001;
static const uint16 SMB2_SESSION_FLAG_IS_NULL	= 0x0002;


// little-endian accessors -------------------------------------------------

static inline uint16
get_le16(const uint8* p)
{
	return p[0] | (p[1] << 8);
}


static inline uint32
get_le32(const uint8* p)
{
	return p[0] | (p[1] << 8) | ((uint32)p[2] << 16) | ((uint32)p[3] << 24);
}


static inline uint64
get_le64(const uint8* p)
{
	return (uint64)get_le32(p) | ((uint64)get_le32(p + 4) << 32);
}


static inline void
put_le16(uint8* p, uint16 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}


static inline void
put_le32(uint8* p, uint32 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}


static inline void
put_le64(uint8* p, uint64 v)
{
	put_le32(p, (uint32)v);
	put_le32(p + 4, (uint32)(v >> 32));
}


// big-endian 3-byte length used by the NetBIOS framing
static inline uint32
get_be24(const uint8* p)
{
	return (p[1] << 16) | (p[2] << 8) | p[3];
}


static inline void
put_be24(uint8* p, uint32 v)
{
	p[0] = 0; // session message type
	p[1] = (v >> 16) & 0xff;
	p[2] = (v >> 8) & 0xff;
	p[3] = v & 0xff;
}


// hard cap on one compounded response frame. Clients can compound
// thousands of small requests into a single frame; without a cap the
// answers would multiply a small request into gigabytes of server
// memory. 4 MiB is generous for any legitimate chain (a handful of
// operations, each at most the negotiated 64 KiB io size) and small
// enough that reaching it costs little.
static const size_t SMB2_MAX_RESPONSE_SIZE = 4 * 1024 * 1024;


// A growing little-endian output buffer for building responses. All
// writes become no-ops once an allocation fails or the response cap
// is hit; Failed() reports that state, and all patching goes through
// the bounds-checked SetAt methods, so a failed writer can never be
// written through out of bounds.
class WireWriter {
public:
								WireWriter()
									:
									fBuffer(NULL),
									fSize(0),
									fCapacity(0),
									fFailed(false)
								{
								}

								~WireWriter()
								{
									free(fBuffer);
								}

			bool				Reserve(size_t bytes)
								{
									if (bytes <= fCapacity)
										return true;
									if (bytes > SMB2_MAX_RESPONSE_SIZE) {
										fFailed = true;
										return false;
									}
									size_t capacity = fCapacity == 0 ? 1024 : fCapacity;
									while (capacity < bytes)
										capacity *= 2;
									uint8* resized = (uint8*)realloc(fBuffer, capacity);
									if (resized == NULL) {
										fFailed = true;
										return false;
									}
									fBuffer = resized;
									fCapacity = capacity;
									return true;
								}

			bool				Put(const void* data, size_t bytes)
								{
									if (fFailed || !Reserve(fSize + bytes))
										return false;
									memcpy(fBuffer + fSize, data, bytes);
									fSize += bytes;
									return true;
								}

			bool				PutZero(size_t bytes)
								{
									if (fFailed || !Reserve(fSize + bytes))
										return false;
									memset(fBuffer + fSize, 0, bytes);
									fSize += bytes;
									return true;
								}

			bool				Put8(uint8 v)
								{
									return Put(&v, 1);
								}

			bool				Put16(uint16 v)
								{
									uint8 bytes[2];
									put_le16(bytes, v);
									return Put(bytes, 2);
								}

			bool				Put32(uint32 v)
								{
									uint8 bytes[4];
									put_le32(bytes, v);
									return Put(bytes, 4);
								}

			bool				Put64(uint64 v)
								{
									uint8 bytes[8];
									put_le64(bytes, v);
									return Put(bytes, 8);
								}

			bool				PutString16LE(const char* utf8)
								// writes a UTF-16LE string without terminator;
								// ASCII/UTF-8 input is widened byte-wise,
								// which is correct for ASCII (server names
								// are ASCII on this system)
								{
									for (const char* c = utf8; *c != '\0'; c++) {
										if (!Put16((unsigned char)*c))
											return false;
									}
									return true;
								}

			void				SetAt(size_t offset, uint16 v)
								{
									if (offset + 2 <= fSize)
										put_le16(fBuffer + offset, v);
								}

			void				SetAt32(size_t offset, uint32 v)
								{
									if (offset + 4 <= fSize)
										put_le32(fBuffer + offset, v);
								}

			void				SetAt64(size_t offset, uint64 v)
								{
									if (offset + 8 <= fSize)
										put_le64(fBuffer + offset, v);
								}

			bool				Failed() const { return fFailed; }

			uint8*				Data() { return fBuffer; }
			size_t				Size() const { return fSize; }

private:
			uint8*				fBuffer;
			size_t				fSize;
			size_t				fCapacity;
			bool				fFailed;
};



// additional NT status codes used by the browsing commands
static const uint32 NT_STATUS_OBJECT_NAME_NOT_FOUND	= 0xc0000034;
static const uint32 NT_STATUS_NO_MORE_FILES		= 0x80000006;
static const uint32 NT_STATUS_NOT_A_DIRECTORY		= 0xc0000103;
static const uint32 NT_STATUS_FILE_IS_A_DIRECTORY	= 0xc00000ba;
static const uint32 NT_STATUS_BUFFER_OVERFLOW		= 0x80000005;
static const uint32 NT_STATUS_INFO_LENGTH_MISMATCH	= 0xc0000004;
static const uint32 NT_STATUS_DIRECTORY_NOT_EMPTY	= 0xc0000101;
static const uint32 NT_STATUS_END_OF_FILE			= 0xc0000011;
static const uint32 NT_STATUS_OBJECT_NAME_COLLISION	= 0xc0000035;
static const uint32 NT_STATUS_MEDIA_WRITE_PROTECTED	= 0xc00000a2;

// query-directory information classes (subset, MS-FSCC 2.4)
static const uint8 SMB2_FILE_BOTH_DIRECTORY_INFORMATION	= 0x03;
static const uint8 SMB2_FILE_NAMES_INFORMATION		= 0x0c;
static const uint8 SMB2_FILE_ID_BOTH_DIRECTORY_INFORMATION = 0x25;


// query-info information classes (subset, MS-FSCC 2.4)
static const uint8 SMB2_FILE_BASIC_INFORMATION		= 0x04;
static const uint8 SMB2_FILE_STANDARD_INFORMATION	= 0x05;
static const uint8 SMB2_FILE_ALL_INFORMATION		= 0x12;

// create dispositions (MS-SMB2 2.2.13)
static const uint32 SMB2_FILE_OPEN			= 1;
static const uint32 SMB2_FILE_OPEN_IF		= 3;

// create options bits (subset)
static const uint32 SMB2_FILE_DIRECTORY_FILE_OPTION	= 0x00000001;
static const uint32 SMB2_FILE_NON_DIRECTORY_FILE_OPTION	= 0x00000040;

// query-directory flags (MS-SMB2 2.2.33)
static const uint8 SMB2_RESTART_SCANS		= 0x01;
static const uint8 SMB2_RETURN_SINGLE_ENTRY	= 0x02;

// generic access mask bits used in this implementation
static const uint32 SMB2_FILE_READ_DATA_ACCESS	= 0x00000001;
static const uint32 SMB2_FILE_WRITE_DATA_ACCESS	= 0x00000002;

#endif // SMB_SERVER_WIRE_H
