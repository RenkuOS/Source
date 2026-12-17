/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "WebStreamServer.h"

#include <errno.h>
#include <fcntl.h>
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

#ifdef OPENSSL_ENABLED
#	if defined(__GNUC__) && __GNUC__ < 3
		// gcc 2 does not know the malloc attribute OpenSSL puts on its
		// allocators
#		define OSSL_CRYPTO_ALLOC
#	endif
#	include <openssl/err.h>
#	include <openssl/evp.h>
#	include <openssl/pem.h>
#	include <openssl/rand.h>
#	include <openssl/ssl.h>
#	include <openssl/x509v3.h>
#endif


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


#ifndef OPENSSL_ENABLED
typedef struct ssl_st SSL;
typedef struct ssl_ctx_st SSL_CTX;
#endif


/*!	A client, over HTTPS when it has an SSL session. */
struct connection {
	int					socket;
	SSL*				ssl;
};


struct client_data {
	WebStreamServer*	server;
	int					socket;
};


static bool
send_all(connection& client, const void* data, size_t size)
{
	const uint8* bytes = (const uint8*)data;
	while (size > 0) {
		ssize_t sent;
#ifdef OPENSSL_ENABLED
		if (client.ssl != NULL) {
			int length = size > 65536 ? 65536 : (int)size;
			sent = SSL_write(client.ssl, bytes, length);
			if (sent <= 0)
				return false;
		} else
#endif
		{
			sent = send(client.socket, bytes, size, MSG_NOSIGNAL);
			if (sent < 0 && errno == EINTR)
				continue;
			if (sent <= 0)
				return false;
		}
		bytes += sent;
		size -= sent;
	}
	return true;
}


static bool
send_string(connection& client, const char* text)
{
	return send_all(client, text, strlen(text));
}


/*!	Receives what the client sent; 0 or less when it is gone or too slow. */
static ssize_t
receive(connection& client, void* buffer, size_t size)
{
#ifdef OPENSSL_ENABLED
	if (client.ssl != NULL)
		return SSL_read(client.ssl, buffer, (int)size);
#endif
	ssize_t bytes;
	do {
		bytes = recv(client.socket, buffer, size, 0);
	} while (bytes < 0 && errno == EINTR);
	return bytes;
}


#ifdef OPENSSL_ENABLED


static bool
add_extension(X509* certificate, int nid, const char* value)
{
	X509V3_CTX context;
	X509V3_set_ctx_nodb(&context);
	X509V3_set_ctx(&context, certificate, certificate, NULL, NULL, 0);
	X509_EXTENSION* extension = X509V3_EXT_conf_nid(NULL, &context, nid,
		value);
	if (extension == NULL)
		return false;
	bool ok = X509_add_ext(certificate, extension, -1) == 1;
	X509_EXTENSION_free(extension);
	return ok;
}


/*!	Creates a private key and a certificate signed with it, for the name
	"CodyCam" and \a address, and writes them to \a path, which only its
	owner may read.
*/
static status_t
create_certificate(const char* path, const char* address)
{
	EVP_PKEY* key = EVP_EC_gen("P-256");
	X509* certificate = X509_new();
	if (key == NULL || certificate == NULL) {
		EVP_PKEY_free(key);
		X509_free(certificate);
		return B_NO_MEMORY;
	}

	// a random serial number, for browsers that remember an old certificate
	unsigned char serial[8];
	BIGNUM* number = NULL;
	if (RAND_bytes(serial, sizeof(serial)) == 1) {
		serial[0] &= 0x7f;
		number = BN_bin2bn(serial, sizeof(serial), NULL);
	}

	BString names("DNS:localhost,IP:127.0.0.1");
	if (address != NULL && address[0] != '\0')
		names << ",IP:" << address;

	X509_NAME* name = X509_get_subject_name(certificate);
	bool ok = number != NULL
		&& BN_to_ASN1_INTEGER(number, X509_get_serialNumber(certificate))
			!= NULL
		&& X509_set_version(certificate, 2) == 1
		&& X509_gmtime_adj(X509_getm_notBefore(certificate), 0) != NULL
		&& X509_time_adj_ex(X509_getm_notAfter(certificate), 3650, 0, NULL)
			!= NULL
		&& X509_set_pubkey(certificate, key) == 1
		&& X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
			(const unsigned char*)"CodyCam", -1, -1, 0) == 1
		&& X509_set_issuer_name(certificate, name) == 1
		&& add_extension(certificate, NID_basic_constraints, "CA:FALSE")
		&& add_extension(certificate, NID_key_usage,
			"critical,digitalSignature")
		&& add_extension(certificate, NID_ext_key_usage, "serverAuth")
		&& add_extension(certificate, NID_subject_alt_name, names.String())
		&& X509_sign(certificate, key, EVP_sha256()) > 0;
	BN_free(number);

	status_t status = ok ? B_OK : B_ERROR;
	if (ok) {
		int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		FILE* file = fd >= 0 ? fdopen(fd, "w") : NULL;
		if (file == NULL) {
			status = errno;
			if (fd >= 0)
				close(fd);
		} else {
			if (PEM_write_PrivateKey(file, key, NULL, NULL, 0, NULL, NULL)
					!= 1
				|| PEM_write_X509(file, certificate) != 1)
				status = B_IO_ERROR;
			if (fclose(file) != 0 && status == B_OK)
				status = B_IO_ERROR;
			if (status != B_OK)
				unlink(path);
		}
	}

	X509_free(certificate);
	EVP_PKEY_free(key);
	return status;
}


/*!	Sets up a context for HTTPS with the key and certificate in \a path,
	which are created first when there are none.
*/
static status_t
create_context(const char* path, const char* address, SSL_CTX*& _context)
{
	if (access(path, F_OK) != 0) {
		status_t status = create_certificate(path, address);
		if (status != B_OK)
			return status;
	}

	SSL_CTX* context = SSL_CTX_new(TLS_server_method());
	if (context == NULL)
		return B_NO_MEMORY;

	if (SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1
		|| SSL_CTX_use_certificate_chain_file(context, path) != 1
		|| SSL_CTX_use_PrivateKey_file(context, path, SSL_FILETYPE_PEM) != 1
		|| SSL_CTX_check_private_key(context) != 1) {
		ERR_clear_error();
		SSL_CTX_free(context);
		return B_BAD_DATA;
	}

	_context = context;
	return B_OK;
}


#endif	// OPENSSL_ENABLED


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
	fContext(NULL),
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


/*!	Whether the server can speak HTTPS. */
/* static */ bool
WebStreamServer::SupportsSecure()
{
#ifdef OPENSSL_ENABLED
	return true;
#else
	return false;
#endif
}


/*!	Starts the server on \a port, with HTTPS when there is a
	\a certificateFile. A new certificate is made for the address of the
	computer, \a hostAddress, if it is given.
*/
status_t
WebStreamServer::Start(uint16 port, const char* certificateFile,
	const char* hostAddress)
{
	Stop();

	// a client that goes away must not end the application
	signal(SIGPIPE, SIG_IGN);

	SSL_CTX* context = NULL;
	if (certificateFile != NULL) {
#ifdef OPENSSL_ENABLED
		status_t status = create_context(certificateFile, hostAddress,
			context);
		if (status != B_OK)
			return status;
#else
		return B_NOT_SUPPORTED;
#endif
	}

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		status_t status = errno;
		_FreeContext(context);
		return status;
	}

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
		_FreeContext(context);
		return status;
	}

	fQuitting = false;
	fContext = context;
	fSocket = fd;
	fPort = port;
	fAcceptThread = spawn_thread(&_AcceptThread, "web stream server",
		B_NORMAL_PRIORITY, this);
	if (fAcceptThread < 0) {
		status_t status = fAcceptThread;
		close(fd);
		fSocket = -1;
		_FreeContext(context);
		fContext = NULL;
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

	// no client uses it any more
	_FreeContext(fContext);
	fContext = NULL;
}


/* static */ void
WebStreamServer::_FreeContext(void* context)
{
#ifdef OPENSSL_ENABLED
	SSL_CTX_free((SSL_CTX*)context);
#endif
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
			// over HTTPS, the client would not understand the answer
			if (fContext == NULL) {
				connection client = { fd, NULL };
				send_string(client, "HTTP/1.0 503 Service Unavailable\r\n"
					"Connection: close\r\n\r\n");
			}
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
	WebStreamServer* server = data->server;
	int socket = data->socket;
	delete data;

	// a request, or the setup of HTTPS, that is not complete in 10 s is
	// dropped
	struct timeval timeout = { 10, 0 };
	setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	struct timeval sendTimeout = { kSendTimeout, 0 };
	setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout,
		sizeof(sendTimeout));

	connection client = { socket, NULL };
#ifdef OPENSSL_ENABLED
	// the context lives until Stop() has seen all clients go
	if (server->fContext != NULL) {
		client.ssl = SSL_new((SSL_CTX*)server->fContext);
		if (client.ssl == NULL || SSL_set_fd(client.ssl, socket) != 1
			|| SSL_accept(client.ssl) != 1) {
			SSL_free(client.ssl);
			client.ssl = NULL;
			client.socket = -1;
		}
		ERR_clear_error();
	}
#endif

	if (client.socket >= 0)
		server->_Serve(client);

#ifdef OPENSSL_ENABLED
	if (client.ssl != NULL) {
		SSL_shutdown(client.ssl);
		SSL_free(client.ssl);
		ERR_clear_error();
	}
#endif
	server->_RemoveClient(socket, true);
	return B_OK;
}


void
WebStreamServer::_Serve(connection& client)
{
	char request[2048];
	size_t length = 0;
	while (length < sizeof(request) - 1) {
		ssize_t bytes = receive(client, request + length,
			sizeof(request) - 1 - length);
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
		send_string(client, "HTTP/1.0 405 Method Not Allowed\r\n"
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
		if (send_string(client, header.String())
			&& strcmp(method, "GET") == 0)
			send_string(client, kPage);
	} else if (strcmp(path, "/stream") == 0)
		_SendStream(client);
	else if (strcmp(path, "/snapshot.jpg") == 0)
		_SendSnapshot(client);
	else {
		send_string(client, "HTTP/1.0 404 Not Found\r\n"
			"Content-Type: text/plain\r\nConnection: close\r\n\r\n"
			"Not found\n");
	}
}


bool
WebStreamServer::_SendStream(connection& client)
{
	BString header;
	header.SetToFormat("HTTP/1.0 200 OK\r\n"
		"Content-Type: multipart/x-mixed-replace; boundary=%s\r\n"
		"Cache-Control: no-cache\r\nPragma: no-cache\r\n"
		"Connection: close\r\n\r\n", kBoundary);
	if (!send_string(client, header.String()))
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
		ok = _SendFrame(client, partHeader.String(), buffer, capacity);
	}
	free(buffer);

	pthread_mutex_lock(&fLock);
	fStreamCount--;
	pthread_mutex_unlock(&fLock);
	return ok;
}


bool
WebStreamServer::_SendSnapshot(connection& client)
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
		return send_string(client, "HTTP/1.0 503 Service Unavailable\r\n"
			"Content-Type: text/plain\r\nConnection: close\r\n\r\n"
			"No picture from the camera\n");
	}
	uint8* buffer = NULL;
	size_t capacity = 0;
	bool ok = _SendFrame(client, "HTTP/1.0 200 OK\r\n"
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
WebStreamServer::_SendFrame(connection& client, const char* header,
	uint8*& buffer, size_t& capacity)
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
	return send_string(client, lengthHeader.String())
		&& send_all(client, buffer, size) && send_string(client, "\r\n");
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
