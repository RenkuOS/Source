/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "WebStreamServer.h"

#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <new>

#include <String.h>


#ifndef MSG_NOSIGNAL
#	define MSG_NOSIGNAL 0
#endif


static const char* kBoundary = "codycamframe";
static const int32 kMaxClients = 8;
static const bigtime_t kFrameTimeout = 5000000;
static const time_t kSendTimeout = 5;
	// s: a viewer that stops reading is dropped, so Stop() does not wait on
	// a send() that shutdown() does not wake up


static const char* kPage =
	"<!DOCTYPE html>\n"
	"<html><head><meta charset=\"utf-8\">"
	"<meta name=\"viewport\" content=\"width=device-width\">"
	"<title>CodyCam</title>"
	"<style>body{margin:0;background:#222;display:flex;"
	"justify-content:center;align-items:center;min-height:100vh}"
	"img{max-width:100%;max-height:100vh}</style></head>\n"
	"<body><img src=\"/stream\" alt=\"CodyCam\"></body></html>\n";


struct client_data {
	WebStreamServer*	server;
	int					socket;
};


static bool
send_all(int socket, const void* data, size_t size)
{
	const uint8* bytes = (const uint8*)data;
	while (size > 0) {
		ssize_t sent = send(socket, bytes, size, MSG_NOSIGNAL);
		if (sent < 0 && errno == EINTR)
			continue;
		if (sent <= 0)
			return false;
		bytes += sent;
		size -= sent;
	}
	return true;
}


static bool
send_string(int socket, const char* text)
{
	return send_all(socket, text, strlen(text));
}


static void
add_timeout(struct timespec& when, bigtime_t timeout)
{
	clock_gettime(CLOCK_REALTIME, &when);
	when.tv_sec += timeout / 1000000;
	when.tv_nsec += (timeout % 1000000) * 1000;
	if (when.tv_nsec >= 1000000000) {
		when.tv_sec++;
		when.tv_nsec -= 1000000000;
	}
}


//	#pragma mark -


WebStreamServer::WebStreamServer()
	:
	fSocket(-1),
	fPort(0),
	fAcceptThread(-1),
	fQuitting(false),
	fFrame(NULL),
	fFrameSize(0),
	fFrameCapacity(0),
	fFrameSequence(0),
	fClientCount(0),
	fFinishedCount(0),
	fStreamCount(0)
{
	pthread_mutex_init(&fLock, NULL);
	pthread_cond_init(&fFrameCondition, NULL);
	pthread_cond_init(&fClientsCondition, NULL);
}


WebStreamServer::~WebStreamServer()
{
	Stop();
	free(fFrame);
	pthread_cond_destroy(&fClientsCondition);
	pthread_cond_destroy(&fFrameCondition);
	pthread_mutex_destroy(&fLock);
}


status_t
WebStreamServer::Start(uint16 port)
{
	Stop();

	// a client that goes away must not end the application
	signal(SIGPIPE, SIG_IGN);

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return errno;

	int reuse = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_len = sizeof(address);
	address.sin_port = htons(port);
	address.sin_addr.s_addr = INADDR_ANY;
	if (bind(fd, (sockaddr*)&address, sizeof(address)) < 0
		|| listen(fd, 4) < 0) {
		status_t status = errno;
		close(fd);
		return status;
	}

	fQuitting = false;
	fSocket = fd;
	fPort = port;
	fAcceptThread = spawn_thread(&_AcceptThread, "web stream server",
		B_NORMAL_PRIORITY, this);
	if (fAcceptThread < 0) {
		status_t status = fAcceptThread;
		close(fd);
		fSocket = -1;
		return status;
	}
	resume_thread(fAcceptThread);
	return B_OK;
}


void
WebStreamServer::Stop()
{
	if (fSocket < 0)
		return;

	fQuitting = true;
	shutdown(fSocket, SHUT_RDWR);
	close(fSocket);
	fSocket = -1;

	status_t status;
	wait_for_thread(fAcceptThread, &status);
	fAcceptThread = -1;

	// wake the clients up and wait for them to go
	pthread_mutex_lock(&fLock);
	for (int32 i = 0; i < fClientCount; i++)
		shutdown(fClients[i], SHUT_RDWR);
	pthread_cond_broadcast(&fFrameCondition);
	// bounded: a client thread waits at most kSendTimeout in send() and
	// 10 s for its request, and then ends
	while (fClientCount > 0)
		pthread_cond_wait(&fClientsCondition, &fLock);
	pthread_mutex_unlock(&fLock);

	_JoinFinishedClients();
}


int32
WebStreamServer::CountClients()
{
	pthread_mutex_lock(&fLock);
	int32 count = fStreamCount;
	pthread_mutex_unlock(&fLock);
	return count;
}


void
WebStreamServer::SetFrame(const void* data, size_t size)
{
	// The buffer is reused, and only grows: a new one for each picture
	// kept the heap several megabytes larger.
	pthread_mutex_lock(&fLock);
	if (size > fFrameCapacity) {
		uint8* frame = (uint8*)realloc(fFrame, size);
		if (frame == NULL) {
			pthread_mutex_unlock(&fLock);
			return;
		}
		fFrame = frame;
		fFrameCapacity = size;
	}
	memcpy(fFrame, data, size);
	fFrameSize = size;
	fFrameSequence++;
	pthread_cond_broadcast(&fFrameCondition);
	pthread_mutex_unlock(&fLock);
}


status_t
WebStreamServer::_AcceptThread(void* self)
{
	((WebStreamServer*)self)->_Accept();
	return B_OK;
}


void
WebStreamServer::_Accept()
{
	while (!fQuitting) {
		int fd = accept(fSocket, NULL, NULL);
		_JoinFinishedClients();
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		pthread_mutex_lock(&fLock);
		bool full = fClientCount >= kMaxClients;
		if (!full)
			fClients[fClientCount++] = fd;
		pthread_mutex_unlock(&fLock);

		if (full) {
			send_string(fd, "HTTP/1.0 503 Service Unavailable\r\n"
				"Connection: close\r\n\r\n");
			close(fd);
			continue;
		}

		client_data* data = new(std::nothrow) client_data;
		thread_id thread = -1;
		if (data != NULL) {
			data->server = this;
			data->socket = fd;
			thread = spawn_thread(&_ClientThread, "web stream client",
				B_NORMAL_PRIORITY, data);
		}
		if (thread < 0) {
			delete data;
			_RemoveClient(fd, false);
			continue;
		}
		resume_thread(thread);
	}
}


status_t
WebStreamServer::_ClientThread(void* _data)
{
	client_data* data = (client_data*)_data;
	data->server->_Serve(data->socket);
	data->server->_RemoveClient(data->socket, true);
	delete data;
	return B_OK;
}


void
WebStreamServer::_Serve(int socket)
{
	// a request that is not complete in 10 s is dropped
	struct timeval timeout = { 10, 0 };
	setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	struct timeval sendTimeout = { kSendTimeout, 0 };
	setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout,
		sizeof(sendTimeout));

	char request[2048];
	size_t length = 0;
	while (length < sizeof(request) - 1) {
		ssize_t bytes = recv(socket, request + length,
			sizeof(request) - 1 - length, 0);
		if (bytes <= 0)
			return;
		length += bytes;
		request[length] = '\0';
		if (strstr(request, "\r\n\r\n") != NULL
			|| strstr(request, "\n\n") != NULL)
			break;
	}

	char method[8];
	char path[256];
	if (sscanf(request, "%7s %255s", method, path) != 2)
		return;
	if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
		send_string(socket, "HTTP/1.0 405 Method Not Allowed\r\n"
			"Allow: GET\r\nConnection: close\r\n\r\n");
		return;
	}
	char* query = strchr(path, '?');
	if (query != NULL)
		*query = '\0';

	if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
		BString header;
		header.SetToFormat("HTTP/1.0 200 OK\r\n"
			"Content-Type: text/html; charset=utf-8\r\n"
			"Content-Length: %" B_PRIuSIZE "\r\n"
			"Cache-Control: no-cache\r\nConnection: close\r\n\r\n",
			strlen(kPage));
		if (send_string(socket, header.String())
			&& strcmp(method, "GET") == 0)
			send_string(socket, kPage);
	} else if (strcmp(path, "/stream") == 0)
		_SendStream(socket);
	else if (strcmp(path, "/snapshot.jpg") == 0)
		_SendSnapshot(socket);
	else {
		send_string(socket, "HTTP/1.0 404 Not Found\r\n"
			"Content-Type: text/plain\r\nConnection: close\r\n\r\n"
			"Not found\n");
	}
}


bool
WebStreamServer::_SendStream(int socket)
{
	BString header;
	header.SetToFormat("HTTP/1.0 200 OK\r\n"
		"Content-Type: multipart/x-mixed-replace; boundary=%s\r\n"
		"Cache-Control: no-cache\r\nPragma: no-cache\r\n"
		"Connection: close\r\n\r\n", kBoundary);
	if (!send_string(socket, header.String()))
		return false;

	// only pictures newer than the last one are sent: it may be old
	pthread_mutex_lock(&fLock);
	fStreamCount++;
	uint32 sequence = fFrameSequence;
	pthread_mutex_unlock(&fLock);

	BString partHeader;
	partHeader.SetToFormat("--%s\r\nContent-Type: image/jpeg\r\n", kBoundary);

	// the copy of each picture goes into the same buffer
	uint8* buffer = NULL;
	size_t capacity = 0;
	bool ok = true;
	while (ok && !fQuitting) {
		if (!_WaitForFrame(sequence, kFrameTimeout))
			continue;
		ok = _SendFrame(socket, partHeader.String(), buffer, capacity);
	}
	free(buffer);

	pthread_mutex_lock(&fLock);
	fStreamCount--;
	pthread_mutex_unlock(&fLock);
	return ok;
}


bool
WebStreamServer::_SendSnapshot(int socket)
{
	// a waiting client makes the pictures be encoded
	pthread_mutex_lock(&fLock);
	fStreamCount++;
	uint32 sequence = fFrameSequence;
	pthread_mutex_unlock(&fLock);

	bool haveFrame = _WaitForFrame(sequence, kFrameTimeout);

	pthread_mutex_lock(&fLock);
	fStreamCount--;
	pthread_mutex_unlock(&fLock);

	if (!haveFrame) {
		return send_string(socket, "HTTP/1.0 503 Service Unavailable\r\n"
			"Content-Type: text/plain\r\nConnection: close\r\n\r\n"
			"No picture from the camera\n");
	}
	uint8* buffer = NULL;
	size_t capacity = 0;
	bool ok = _SendFrame(socket, "HTTP/1.0 200 OK\r\n"
		"Content-Type: image/jpeg\r\nCache-Control: no-cache\r\n"
		"Connection: close\r\n", buffer, capacity);
	free(buffer);
	return ok;
}


/*!	Waits for a picture newer than \a sequence, and updates it. */
bool
WebStreamServer::_WaitForFrame(uint32& sequence, bigtime_t timeout)
{
	struct timespec until;
	add_timeout(until, timeout);

	pthread_mutex_lock(&fLock);
	while (!fQuitting && (fFrame == NULL || fFrameSequence == sequence)) {
		if (pthread_cond_timedwait(&fFrameCondition, &fLock, &until)
				== ETIMEDOUT) {
			break;
		}
	}
	bool newFrame = !fQuitting && fFrame != NULL
		&& fFrameSequence != sequence;
	if (newFrame)
		sequence = fFrameSequence;
	pthread_mutex_unlock(&fLock);
	return newFrame;
}


/*!	Sends the latest picture after \a header, to which its length is added.
	The picture is copied into \a buffer, of \a capacity bytes, which is
	enlarged when it is too small.
*/
bool
WebStreamServer::_SendFrame(int socket, const char* header, uint8*& buffer,
	size_t& capacity)
{
	pthread_mutex_lock(&fLock);
	size_t size = fFrameSize;
	if (size > capacity) {
		uint8* larger = (uint8*)realloc(buffer, size);
		if (larger == NULL) {
			pthread_mutex_unlock(&fLock);
			return false;
		}
		buffer = larger;
		capacity = size;
	}
	memcpy(buffer, fFrame, size);
	pthread_mutex_unlock(&fLock);

	BString lengthHeader;
	lengthHeader.SetToFormat("%sContent-Length: %" B_PRIuSIZE "\r\n\r\n",
		header, size);
	return send_string(socket, lengthHeader.String())
		&& send_all(socket, buffer, size) && send_string(socket, "\r\n");
}


void
WebStreamServer::_RemoveClient(int socket, bool clientThread)
{
	// closed only once Stop() can no longer find it
	pthread_mutex_lock(&fLock);
	for (int32 i = 0; i < fClientCount; i++) {
		if (fClients[i] == socket) {
			fClients[i] = fClients[--fClientCount];
			break;
		}
	}
	close(socket);
	// the thread is joined by the next accept or by Stop(): at most
	// kMaxClients end between two of them
	if (clientThread && fFinishedCount < (int32)B_COUNT_OF(fFinishedThreads))
		fFinishedThreads[fFinishedCount++] = find_thread(NULL);
	pthread_cond_broadcast(&fClientsCondition);
	pthread_mutex_unlock(&fLock);
}


/*!	Joins the client threads that ended, so that they leave no death entry
	behind.
*/
void
WebStreamServer::_JoinFinishedClients()
{
	thread_id threads[B_COUNT_OF(fFinishedThreads)];
	pthread_mutex_lock(&fLock);
	int32 count = fFinishedCount;
	memcpy(threads, fFinishedThreads, count * sizeof(thread_id));
	fFinishedCount = 0;
	pthread_mutex_unlock(&fLock);

	for (int32 i = 0; i < count; i++) {
		status_t status;
		wait_for_thread(threads[i], &status);
	}
}
