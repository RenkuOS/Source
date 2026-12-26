/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 *
 * Synchronous SMB2/3 client session. One request is in flight at a
 * time; throughput on low-latency links is still high because reads
 * and writes move up to the negotiated maximum per request. Concurrent
 * use from several threads is serialized by the caller (the kernel
 * adapter holds the volume lock).
 */
#ifndef SMB_CLIENT_H
#define SMB_CLIENT_H

#include <SupportDefs.h>

#include "SMB2.h"


struct sockaddr;


struct SMBFileID {
	uint64	persistent;
	uint64	volatileID;
};


struct SMBFileInfo {
	uint64	creationTime;
	uint64	lastAccessTime;
	uint64	lastWriteTime;
	uint64	changeTime;
	uint32	attributes;
	uint64	allocationSize;
	uint64	endOfFile;
		// sizes in bytes; times in NT format
	uint64	fileIndex;
		// server-unique file number when known, 0 otherwise
};


struct SMBDirEntry {
	char	name[256];
	uint64	size;
	uint64	allocationSize;
	uint32	attributes;
	uint64	creationTime;
	uint64	lastWriteTime;
	uint64	fileIndex;
};


class SMBSession {
public:
						SMBSession();
						~SMBSession();

	/*!	Connects to host (already resolved) and runs protocol negotiation
		and authentication. port is in host byte order.
	*/
	status_t			Connect(const sockaddr* address, size_t addressLength,
							const char* user, const char* domain,
							const char* password);

	/*!	Mounts one share, e.g. "TEST". Only one tree per session for now. */
	status_t			TreeConnect(const char* share);
	status_t			TreeDisconnect();
	void				Disconnect();

	bool				IsConnected() const { return fSocket >= 0; }
	uint16				Dialect() const { return fDialect; }

	// --- file operations (paths are relative to the tree root,
	// forward-slash separated, UTF-8) ---

	status_t			Open(const char* path, uint32 desiredAccess,
							uint32 createDisposition, uint32 createOptions,
							uint32 fileAttributes, SMBFileID& fileID,
							SMBFileInfo* info);
	status_t			Close(SMBFileID& fileID);

	status_t			Read(SMBFileID& fileID, uint64 offset, void* buffer,
							size_t size, size_t& bytesRead);
	status_t			Write(SMBFileID& fileID, uint64 offset,
							const void* buffer, size_t size, size_t& bytesWritten);

	status_t			QueryInfo(SMBFileID& fileID, SMBFileInfo& info);
	status_t			SetEndOfFile(SMBFileID& fileID, uint64 size);
	status_t			SetBasicInfo(SMBFileID& fileID, const SMBFileInfo& info,
							bool setAttributes, bool setTimes);
	status_t			SetDispositionDelete(SMBFileID& fileID);
	status_t			Rename(SMBFileID& fileID, const char* newPath,
							bool replaceIfExists);

	/*!	Reads up to maxEntries directory entries matching the pattern
		(mostly "*" or a single name) starting or continuing a scan.
		Returns the number of entries or a negative error; when
		restartScan is true the enumeration restarts. endOfScan is set
		when the server has no more entries for this scan.
	*/
	status_t			QueryDirectory(SMBFileID& fileID, const char* pattern,
							bool restartScan, SMBDirEntry* entries,
							int maxEntries, int& entriesRead, bool& endOfScan);

	status_t			Echo();

	/*!	last failing NT status for diagnostics */
	uint32				LastStatus() const { return fLastStatus; }

	/*!	maximum payload sizes negotiated with the server */
	uint32				MaxReadSize() const { return fMaxReadSize; }
	uint32				MaxWriteSize() const { return fMaxWriteSize; }

private:
	status_t			_SendAndReceive(uint16 command, size_t bodyLength,
							bool sign, uint32 extraHeaderFlags = 0);
	status_t			_SendMessage();
	status_t			_ReceiveMessage();
	status_t			_VerifyResponseSignature();
	status_t			_ReadFull(uint8* buffer, size_t size);
	status_t			_WriteFull(const uint8* buffer, size_t size);

	void				_PrepareHeader(uint16 command, uint32 flags);
	void				_SignIfNeeded();
	status_t			_VerifySignature();

	status_t			_Negotiate();
	status_t			_SessionSetup(const char* user, const char* domain,
							const char* password);
	status_t			_SetInfo(uint8 infoClass, const uint8* data,
							size_t dataLength, SMBFileID& fileID);

	static status_t		_PathToUTF16(const char* path, uint8* out, size_t size,
							size_t& outLength);
	static bool			_UTF16ToUTF8(const uint8* in, size_t byteLength,
							char* out, size_t outSize);

	int					fSocket;
	uint16				fDialect;
	uint64				fMessageID;
	uint64				fSessionID;
	uint32				fTreeID;
	bool				fSigningRequired;
	bool				fSigningActive;

	uint8				fSessionKey[16];
	uint8				fSigningKey[16];

	uint32				fMaxReadSize;
	uint32				fMaxWriteSize;
	uint32				fMaxTransactSize;

	uint8*				fSendBuffer;
	size_t				fSendLength;
	uint8*				fReceiveBuffer;
	size_t				fReceiveLength;

	uint32				fLastStatus;

	static const size_t	kBufferSize = 66048 + 256;
		// 64 KiB payload + header + slack
};


#endif	// SMB_CLIENT_H
