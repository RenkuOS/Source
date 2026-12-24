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

	void				Disconnect();

	bool				IsConnected() const { return fSocket >= 0; }
	uint16				Dialect() const { return fDialect; }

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
