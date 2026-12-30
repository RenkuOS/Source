/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */
#ifndef WEB_STREAM_SERVER_H
#define WEB_STREAM_SERVER_H


#include <pthread.h>

#include <OS.h>


/*!	A small HTTP server that shows the camera in a web browser: "/" is a page
	with the live picture, "/stream" the pictures as a multipart MJPEG stream,
	and "/snapshot.jpg" the latest picture. The pictures are JPEG data handed
	over by SetFrame(). All methods may be called from any thread.

	With a certificate file, the server speaks HTTPS. The file holds the
	private key and a self-signed certificate; it is created when it does not
	exist yet.
*/
struct connection;


class WebStreamServer {
public:
								WebStreamServer();
								~WebStreamServer();

			status_t			Start(uint16 port,
									const char* certificateFile = NULL,
									const char* hostAddress = NULL);
			void				Stop();
			bool				IsRunning() const { return fSocket >= 0; }
			bool				IsSecure() const { return fContext != NULL; }
			uint16				Port() const { return fPort; }

	static	bool				SupportsSecure();

			int32				CountClients();
				// the clients that wait for pictures

			void				SetFrame(const void* data, size_t size);

private:
	static	status_t			_AcceptThread(void* self);
	static	status_t			_ClientThread(void* data);
			void				_Accept();
			void				_Serve(connection& client);
			bool				_SendStream(connection& client);
			bool				_SendSnapshot(connection& client);
			bool				_WaitForFrame(uint32& sequence,
									bigtime_t timeout);
			bool				_SendFrame(connection& client,
									const char* header,
									uint8*& buffer, size_t& capacity);
			void				_RemoveClient(int socket, bool clientThread);
			void				_JoinFinishedClients();
	static	void				_FreeContext(void* context);

			int					fSocket;
			void*				fContext;
				// the SSL_CTX for HTTPS
			uint16				fPort;
			thread_id			fAcceptThread;
			volatile bool		fQuitting;

			pthread_mutex_t		fLock;
			pthread_cond_t		fFrameCondition;
			pthread_cond_t		fClientsCondition;
			uint8*				fFrame;
			size_t				fFrameSize;
			size_t				fFrameCapacity;
			uint32				fFrameSequence;
			int					fClients[8];
			int32				fClientCount;
			thread_id			fFinishedThreads[16];
				// client threads that ended and still have to be joined
			int32				fFinishedCount;
			int32				fStreamCount;
};


#endif	// WEB_STREAM_SERVER_H
