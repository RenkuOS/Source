/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * SMB2/3 protocol constants and wire structures, per MS-SMB2. All wire
 * structures are little-endian and packed; multi-byte fields are read
 * and written through the get/put helpers in SMBBuffer.h rather than
 * by casting, so no alignment assumptions are needed - the structures
 * below are documentation-accurate byte-layout comments, not cast
 * targets.
 */
#ifndef SMB2_H
#define SMB2_H

#include <SupportDefs.h>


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
static const uint32 SMB2_FLAGS_SERVER_TO_REDIR	= 0x00000001;
static const uint32 SMB2_FLAGS_ASYNC_COMMAND	= 0x00000002;
static const uint32 SMB2_FLAGS_RELATED_OPERATIONS	= 0x00000004;
static const uint32 SMB2_FLAGS_SIGNED			= 0x00000008;
static const uint32 SMB2_FLAGS_DFS_OPERATIONS	= 0x10000000;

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

// NT status codes we test for (MS-ERREF)
static const uint32 NT_STATUS_SUCCESS				= 0x00000000;
static const uint32 NT_STATUS_PENDING				= 0x00000103;
static const uint32 NT_STATUS_MORE_PROCESSING_REQUIRED	= 0xc0000016;
static const uint32 NT_STATUS_OBJECT_NAME_NOT_FOUND	= 0xc0000034;
static const uint32 NT_STATUS_OBJECT_PATH_NOT_FOUND	= 0xc000003a;
static const uint32 NT_STATUS_OBJECT_NAME_COLLISION	= 0xc0000035;
static const uint32 NT_STATUS_ACCESS_DENIED			= 0xc0000022;
static const uint32 NT_STATUS_NO_SUCH_FILE			= 0xc000000f;
static const uint32 NT_STATUS_END_OF_FILE			= 0xc0000011;
static const uint32 NT_STATUS_FILE_IS_A_DIRECTORY	= 0xc00000ba;
static const uint32 NT_STATUS_NOT_A_DIRECTORY		= 0xc0000103;
static const uint32 NT_STATUS_SHARING_VIOLATION		= 0xc0000043;
static const uint32 NT_STATUS_NO_MORE_FILES			= 0x80000006;
static const uint32 NT_STATUS_LOGON_FAILURE			= 0xc000006d;
static const uint32 NT_STATUS_ACCOUNT_DISABLED		= 0xc0000064;
static const uint32 NT_STATUS_PASSWORD_EXPIRED		= 0xc0000071;
static const uint32 NT_STATUS_INVALID_PARAMETER		= 0xc000000d;
static const uint32 NT_STATUS_NOT_SUPPORTED			= 0xc00000bb;
static const uint32 NT_STATUS_BAD_NETWORK_NAME		= 0xc00000cc;
static const uint32 NT_STATUS_DISK_FULL				= 0xc000007f;
static const uint32 NT_STATUS_INSUFFICIENT_RESOURCES	= 0xc000009a;
static const uint32 NT_STATUS_NETWORK_SESSION_EXPIRED	= 0xc000035c;
static const uint32 NT_STATUS_USER_SESSION_DELETED	= 0xc0000203;
static const uint32 NT_STATUS_BUFFER_OVERFLOW		= 0x80000005;
static const uint32 NT_STATUS_DIRECTORY_NOT_EMPTY	= 0xc0000101;
static const uint32 NT_STATUS_CANNOT_DELETE			= 0xc0000121;
static const uint32 NT_STATUS_FILE_CLOSED			= 0xc0000128;
static const uint32 NT_STATUS_IO_TIMEOUT			= 0xc00000b5;
static const uint32 NT_STATUS_NETWORK_NAME_DELETED	= 0xc00000c9;
static const uint32 NT_STATUS_CONNECTION_DISCONNECTED	= 0xc000020c;

// CREATE: create dispositions (MS-SMB2 2.2.13)
enum {
	SMB2_FILE_SUPERSEDE		= 0x00000000,
	SMB2_FILE_OPEN			= 0x00000001,
	SMB2_FILE_CREATE		= 0x00000002,
	SMB2_FILE_OPEN_IF		= 0x00000003,
	SMB2_FILE_OVERWRITE		= 0x00000004,
	SMB2_FILE_OVERWRITE_IF	= 0x00000005
};

// CREATE: create options (subset of MS-FSCC)
static const uint32 SMB2_FILE_DIRECTORY_FILE		= 0x00000001;
static const uint32 SMB2_FILE_NON_DIRECTORY_FILE	= 0x00000040;
static const uint32 SMB2_FILE_DELETE_ON_CLOSE		= 0x00001000;

// CREATE: desired access (subset)
static const uint32 SMB2_FILE_READ_DATA			= 0x00000001;
static const uint32 SMB2_FILE_WRITE_DATA		= 0x00000002;
static const uint32 SMB2_FILE_APPEND_DATA		= 0x00000004;
static const uint32 SMB2_FILE_READ_ATTRIBUTES	= 0x00000080;
static const uint32 SMB2_FILE_WRITE_ATTRIBUTES	= 0x00000100;
static const uint32 SMB2_DELETE					= 0x00010000;
static const uint32 SMB2_GENERIC_READ			= 0x80000000;
static const uint32 SMB2_GENERIC_WRITE			= 0x40000000;
static const uint32 SMB2_GENERIC_ALL			= 0x10000000;

// share access
static const uint32 SMB2_FILE_SHARE_READ	= 0x00000001;
static const uint32 SMB2_FILE_SHARE_WRITE	= 0x00000002;
static const uint32 SMB2_FILE_SHARE_DELETE	= 0x00000004;

// file attributes (MS-FSCC)
static const uint32 SMB2_FILE_ATTRIBUTE_READONLY	= 0x00000001;
static const uint32 SMB2_FILE_ATTRIBUTE_HIDDEN		= 0x00000002;
static const uint32 SMB2_FILE_ATTRIBUTE_SYSTEM		= 0x00000004;
static const uint32 SMB2_FILE_ATTRIBUTE_DIRECTORY	= 0x00000010;
static const uint32 SMB2_FILE_ATTRIBUTE_ARCHIVE		= 0x00000020;
static const uint32 SMB2_FILE_ATTRIBUTE_NORMAL		= 0x00000080;

// QUERY_INFO / SET_INFO types (MS-SMB2 2.2.37/39)
enum {
	SMB2_0_INFO_FILE		= 0x01,
	SMB2_0_INFO_FILESYSTEM	= 0x02,
	SMB2_0_INFO_SECURITY	= 0x03,
	SMB2_0_INFO_QUOTA		= 0x04
};

// file information classes (MS-FSCC 2.4), subset
enum {
	SMB2_FILE_DIRECTORY_INFORMATION			= 0x01,
	SMB2_FILE_FULL_DIRECTORY_INFORMATION	= 0x02,
	SMB2_FILE_BOTH_DIRECTORY_INFORMATION	= 0x03,
	SMB2_FILE_BASIC_INFORMATION				= 0x04,
	SMB2_FILE_STANDARD_INFORMATION			= 0x05,
	SMB2_FILE_INTERNAL_INFORMATION			= 0x06,
	SMB2_FILE_NAMES_INFORMATION				= 0x0c,
	SMB2_FILE_POSITION_INFORMATION			= 0x0e,
	SMB2_FILE_END_OF_FILE_INFORMATION		= 0x14,
	SMB2_FILE_ALLOCATION_INFORMATION		= 0x13,
	SMB2_FILE_DISPOSITION_INFORMATION		= 0x0d,
	SMB2_FILE_RENAME_INFORMATION			= 0x0a
};

// QUERY_DIRECTORY flags
static const uint8 SMB2_RESTART_SCANS			= 0x01;
static const uint8 SMB2_RETURN_SINGLE_ENTRY		= 0x02;
static const uint8 SMB2_REOPEN					= 0x10;

// security descriptors flags in session setup are not needed.

// NEGOTIATE security / capabilities (MS-SMB2 2.2.3/4)
static const uint16 SMB2_NEGOTIATE_SIGNING_ENABLED	= 0x0001;
static const uint16 SMB2_NEGOTIATE_SIGNING_REQUIRED	= 0x0002;
static const uint32 SMB2_GLOBAL_CAP_DFS			= 0x00000001;
static const uint32 SMB2_GLOBAL_CAP_LEASING		= 0x00000002;
static const uint32 SMB2_GLOBAL_CAP_LARGE_MTU	= 0x00000004;
static const uint32 SMB2_GLOBAL_CAP_MULTI_CHANNEL	= 0x00000008;
static const uint32 SMB2_GLOBAL_CAP_PERSISTENT_HANDLES	= 0x00000010;
static const uint32 SMB2_GLOBAL_CAP_DIRECTORY_LEASING	= 0x00000020;
static const uint32 SMB2_GLOBAL_CAP_ENCRYPTION	= 0x00000040;

// SMB3.1.1 negotiate context types (MS-SMB2 2.2.3.1)
static const uint16 SMB2_PREAUTH_INTEGRITY_CAPABILITIES	= 0x0001;
static const uint16 SMB2_ENCRYPTION_CAPABILITIES		= 0x0002;
static const uint16 SMB2_PREAUTH_HASH_SHA512			= 0x0001;
static const uint16 SMB2_CIPHER_AES_128_CCM				= 0x0001;
static const uint16 SMB2_CIPHER_AES_128_GCM				= 0x0002;

// oplock levels: we request none/batch minimally
static const uint8 SMB2_OPLOCK_LEVEL_NONE		= 0x00;
static const uint8 SMB2_OPLOCK_LEVEL_II			= 0x01;
static const uint8 SMB2_OPLOCK_LEVEL_BATCH		= 0x09;

// misc
static const uint64 SMB2_MESSAGE_ID_ASYNC		= 0xffffffffffffffff;
static const uint32 SMB2_TREE_CONNECT_FLAG_SHARE_TYPE_DISK = 0x01;


#endif	// SMB2_H
