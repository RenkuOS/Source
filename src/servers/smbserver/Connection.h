/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */
#ifndef SMB_SERVER_CONNECTION_H
#define SMB_SERVER_CONNECTION_H

#include "Wire.h"

#include <SupportDefs.h>


extern int32 gActiveConnections;


struct SessionSetupResult {
	uint32 status;
	uint64 sessionId;
};


// One client connection: reads NetBIOS-framed SMB2 messages from the
// socket and answers them, running on its own thread. In this first
// skeleton the command set is NEGOTIATE, SESSION_SETUP and ECHO;
// everything else is answered STATUS_NOT_SUPPORTED, which is legal and
// keeps real clients connected while later pieces land.
class Connection {
public:
								Connection(int fd);
								~Connection();

			status_t			Run();
								// ownership crosses into the thread

	static	int32				_ThreadEntry(void* arg);

private:
			bool				_ReadExact(void* buffer, size_t bytes);
			bool				_WriteExact(const void* buffer, size_t bytes);

			void				_HandleMessage(const uint8* message, size_t size,
									WireWriter& response);
			void				_WriteResponseHeader(WireWriter& response,
									uint16 command, uint32 status, uint64 messageId,
									uint32 treeId, uint64 sessionId, uint16 credits);

			bool				_HandleNegotiate(const uint8* body, size_t size,
									WireWriter& response);
			void				_HandleSessionSetup(const uint8* body, size_t size,
									uint64 sessionId, WireWriter& response,
									SessionSetupResult& result);

			void				_AppendSpnegoInitialBlob(WireWriter& response);
			void				_AppendNtlmChallenge(WireWriter& response, uint32 clientFlags);
			void				_AppendSpnegoResponseToken(WireWriter& response,
									const uint8* token, size_t tokenSize, uint8 state);

			int					fFd;
			bool				fNegotiated;
			bool				fSessionEstablished;
			uint16				fDialect;
			uint32				fNextSessionSerial;
};


#endif // SMB_SERVER_CONNECTION_H
