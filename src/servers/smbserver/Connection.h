/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */
#ifndef SMB_SERVER_CONNECTION_H
#define SMB_SERVER_CONNECTION_H

#include "Wire.h"

#include <map>

#include <String.h>
#include <SupportDefs.h>

#include <dirent.h>

#include <ShareRegistry.h>

class FileSystemBridge;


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
								Connection(int fd,
									BPrivate::BShareRegistry* registry);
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

			void				_HandleTreeConnect(const uint8* body, size_t size,
									uint64 sessionId, WireWriter& response,
									uint32& statusInOut, uint32& treeIdOut);
			void				_HandleCreate(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);
			void				_HandleClose(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);
			void				_HandleQueryDirectory(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);
			void				_HandleRead(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);
			void				_HandleWrite(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);
			void				_HandleFlush(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);
			void				_HandleQueryInfo(const uint8* body, size_t size,
									uint32 treeId, WireWriter& response,
									uint32& statusInOut);

			struct OpenFile {
				bool		writeAccess;
				bool		isDirectory;
				bool		deleteOnClose;
				uint32		treeId;
				DIR*		dirHandle;
				int			fileFd;
				BString		absolutePath;
				BString		pattern;
				uint32		entriesScanned;
				uint32		entriesEmitted;
			};

			struct TreeConnection {
				FileSystemBridge*	bridge;
				bool				writeAccess;
			};

			status_t			_CloseOpenFile(OpenFile& file);
			void				_CloseFilesOfTree(uint32 treeId);
			void				_CloseAllFilesAndTrees();
			void				_FillDirEntry(WireWriter& out, uint8 infoClass,
									const char* name, const char* absolutePath,
									uint32& entrySizeOut);

			void				_AppendSpnegoInitialBlob(WireWriter& response);
			void				_AppendNtlmChallenge(WireWriter& response, uint32 clientFlags);
			void				_AppendSpnegoResponseToken(WireWriter& response,
									const uint8* token, size_t tokenSize, uint8 state);

			BPrivate::BShareRegistry* fRegistry;
			uint32				fNextTreeId;
			uint64				fNextFileId;
			std::map<uint32, TreeConnection> fTrees;
			std::map<uint64, OpenFile> fOpenFiles;

			int					fFd;
			bool				fNegotiated;
			bool				fSessionEstablished;
			uint16				fDialect;
			uint32				fNextSessionSerial;
};


#endif // SMB_SERVER_CONNECTION_H
