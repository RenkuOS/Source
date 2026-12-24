/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	BHttpRequest::SetRefuseDowngrade(): an https server that redirects to
	plain http must end the request with B_NOT_ALLOWED, without a request
	going out over http. Without the option the redirect is followed, which
	also shows that the test's TLS server works.

	The TLS server side is done with OpenSSL directly, with a self-signed
	certificate the request's listener accepts.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>

#include <DataIO.h>
#include <HttpRequest.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolListener.h>
#include <UrlProtocolRoster.h>

using namespace BPrivate::Network;


// A throwaway self-signed certificate for 127.0.0.1, for this test only.
static const char* kCertificate =
	"-----BEGIN CERTIFICATE-----\n"
	"MIIBejCCASCgAwIBAgIUbVqnz8FPiFIDtWSsCUo+g2gsudUwCgYIKoZIzj0EAwIw\n"
	"FDESMBAGA1UEAwwJMTI3LjAuMC4xMCAXDTI2MTIyMzA1NTYwNFoYDzIxMjYxMTI5\n"
	"MDU1NjA0WjAUMRIwEAYDVQQDDAkxMjcuMC4wLjEwWTATBgcqhkjOPQIBBggqhkjO\n"
	"PQMBBwNCAATV/O/Uo+dPredulyZrIV9Du2aqv1vDnRokYEpBYRRtHAZReVUXkzVe\n"
	"EFw8J75oQGVhCzgKwRJIY2/Q8jCnHT2to04wTDAdBgNVHQ4EFgQUUkpQFA2BxUfo\n"
	"vohqxjFnf6dTjGYwDwYDVR0TAQH/BAUwAwEB/zAaBgNVHREEEzARggkxMjcuMC4w\n"
	"LjGHBH8AAAEwCgYIKoZIzj0EAwIDSAAwRQIhAPUsOKqKqBzl4tkzzWa9zoUB8WMO\n"
	"S8ihfzOTK+y9JJQ7AiB4ZDvXuJRI/UaF7Ba4/4lD3wf/C5yK2+CqoUGH37OPNw==\n"
	"-----END CERTIFICATE-----\n";
static const char* kKey =
	"-----BEGIN PRIVATE KEY-----\n"
	"MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQgDV8xCUe6E6VaF/Ww\n"
	"P3gOev4Sw9b9xpCQfZEjrKFDQh+hRANCAATV/O/Uo+dPredulyZrIV9Du2aqv1vD\n"
	"nRokYEpBYRRtHAZReVUXkzVeEFw8J75oQGVhCzgKwRJIY2/Q8jCnHT2t\n"
	"-----END PRIVATE KEY-----\n";

static const bigtime_t kTimeout = 5000000;

static SSL_CTX* sContext;
static int sHttpPort;
static int32 sHttpRequests;


static int
listen_on_loopback(int* _port)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (listener < 0 || bind(listener, (sockaddr*)&address, length) != 0
		|| listen(listener, 5) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		perror("listener");
		return -1;
	}
	*_port = ntohs(address.sin_port);
	return listener;
}


//! Answers every request with a redirect to the plain http server.
static int32
tls_server(void* data)
{
	int listener = (int)(addr_t)data;
	while (true) {
		int client = accept(listener, NULL, NULL);
		if (client < 0)
			return errno;

		SSL* ssl = SSL_new(sContext);
		SSL_set_fd(ssl, client);
		if (SSL_accept(ssl) == 1) {
			char request[4096];
			SSL_read(ssl, request, sizeof(request));
			char response[256];
			snprintf(response, sizeof(response), "HTTP/1.1 302 Found\r\n"
				"Location: http://127.0.0.1:%d/file\r\n"
				"Content-Length: 0\r\n\r\n", sHttpPort);
			SSL_write(ssl, response, strlen(response));
			SSL_shutdown(ssl);
		}
		SSL_free(ssl);
		close(client);
	}
}


static int32
http_server(void* data)
{
	int listener = (int)(addr_t)data;
	while (true) {
		int client = accept(listener, NULL, NULL);
		if (client < 0)
			return errno;

		char request[4096];
		recv(client, request, sizeof(request), 0);
		atomic_add(&sHttpRequests, 1);
		const char* response = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n"
			"data";
		send(client, response, strlen(response), 0);
		close(client);
	}
}


class Listener : public BUrlProtocolListener {
public:
	virtual bool CertificateVerificationFailed(BUrlRequest*, BCertificate&,
		const char*)
	{
		// the test's self-signed certificate
		return true;
	}
};


static bool
test(const char* url, bool refuse, status_t expectedStatus,
	int32 expectedHttpRequests)
{
	sHttpRequests = 0;
	BMallocIO output;
	Listener listener;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output, &listener);
	BHttpRequest* http = dynamic_cast<BHttpRequest*>(request);
	if (http == NULL) {
		printf("FAIL: no http request for %s\n", url);
		return false;
	}
	http->SetRefuseDowngrade(refuse);
	http->SetTimeout(kTimeout);

	thread_id thread = request->Run();
	if (wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 4 * kTimeout, NULL)
			!= B_OK) {
		printf("FAIL refuse=%d: request still running\n", refuse);
		return false;
	}

	status_t status = request->Status();
	bool ok = status == expectedStatus
		&& sHttpRequests == expectedHttpRequests;
	printf("%s refuse=%d: %s, %" B_PRId32 " plain http request(s)\n",
		ok ? "ok" : "FAIL", refuse, strerror(status), sHttpRequests);
	delete request;
	return ok;
}


int
main()
{
	sContext = SSL_CTX_new(TLS_server_method());
	BIO* certificateBIO = BIO_new_mem_buf(kCertificate, -1);
	BIO* keyBIO = BIO_new_mem_buf(kKey, -1);
	X509* certificate = PEM_read_bio_X509(certificateBIO, NULL, NULL, NULL);
	EVP_PKEY* key = PEM_read_bio_PrivateKey(keyBIO, NULL, NULL, NULL);
	if (sContext == NULL || certificate == NULL || key == NULL
		|| SSL_CTX_use_certificate(sContext, certificate) != 1
		|| SSL_CTX_use_PrivateKey(sContext, key) != 1) {
		ERR_print_errors_fp(stderr);
		return 2;
	}

	int tlsPort;
	int tlsListener = listen_on_loopback(&tlsPort);
	int httpListener = listen_on_loopback(&sHttpPort);
	if (tlsListener < 0 || httpListener < 0)
		return 2;

	resume_thread(spawn_thread(tls_server, "tls server", B_NORMAL_PRIORITY,
		(void*)(addr_t)tlsListener));
	resume_thread(spawn_thread(http_server, "http server", B_NORMAL_PRIORITY,
		(void*)(addr_t)httpListener));

	char url[64];
	snprintf(url, sizeof(url), "https://127.0.0.1:%d/file", tlsPort);

	bool ok = test(url, false, B_OK, 1);
	ok = test(url, true, B_NOT_ALLOWED, 0) && ok;
	return ok ? 0 : 1;
}
