/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	FetchFileJob against a local HTTP server that misbehaves: an error status
	must end the download (not retry it forever), a resume the server answers
	with the whole file or the wrong range must not corrupt the file, 307 and
	308 redirects must be followed and other redirects must fail, a
	download that breaks off must be resumed, and the progress must count
	the whole file.
*/


#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <Entry.h>
#include <File.h>
#include <OS.h>
#include <package/Context.h>

#include "FetchFileJob.h"

using namespace BPackageKit;
using BPackageKit::BPrivate::FetchFileJob;


static const char* kContent = "0123456789";
static const char* kPath = "/tmp/fetch_file_job_test.file";

static int32 sRequests;


static void
send_string(int client, const char* string)
{
	send(client, string, strlen(string), 0);
}


static void
handle(int client)
{
	char request[4096];
	ssize_t length = recv(client, request, sizeof(request) - 1, 0);
	if (length <= 0)
		return;
	request[length] = '\0';
	atomic_add(&sRequests, 1);

	char path[256] = "";
	sscanf(request, "GET %255s", path);
	bool ranged = strstr(request, "Range: bytes=5-") != NULL;

	if (strcmp(path, "/file") == 0) {
		if (ranged) {
			send_string(client, "HTTP/1.1 206 Partial Content\r\n"
				"Content-Range: bytes 5-9/10\r\nContent-Length: 5\r\n\r\n"
				"56789");
		} else {
			send_string(client, "HTTP/1.1 200 OK\r\n"
				"Content-Length: 10\r\n\r\n0123456789");
		}
	} else if (strcmp(path, "/503") == 0) {
		send_string(client, "HTTP/1.1 503 Service Unavailable\r\n"
			"Content-Length: 5\r\n\r\nbusy\n");
	} else if (strcmp(path, "/ignore-range") == 0) {
		send_string(client, "HTTP/1.1 200 OK\r\n"
			"Content-Length: 10\r\n\r\n0123456789");
	} else if (strcmp(path, "/bad-range") == 0) {
		send_string(client, "HTTP/1.1 206 Partial Content\r\n"
			"Content-Range: bytes 3-9/10\r\nContent-Length: 7\r\n\r\n"
			"3456789");
	} else if (strcmp(path, "/307") == 0 || strcmp(path, "/308") == 0) {
		char response[256];
		snprintf(response, sizeof(response), "HTTP/1.1 %s Redirect\r\n"
			"Location: /file\r\nContent-Length: 6\r\n\r\nmoved\n", path + 1);
		send_string(client, response);
	} else if (strcmp(path, "/300") == 0) {
		send_string(client, "HTTP/1.1 300 Multiple Choices\r\n"
			"Content-Length: 0\r\n\r\n");
	} else if (strcmp(path, "/break") == 0) {
		// half of the file, then the connection breaks off
		if (ranged) {
			send_string(client, "HTTP/1.1 206 Partial Content\r\n"
				"Content-Range: bytes 5-9/10\r\nContent-Length: 5\r\n\r\n"
				"56789");
		} else {
			send_string(client, "HTTP/1.1 200 OK\r\n"
				"Content-Length: 10\r\n\r\n01234");
		}
	}
	// "/dead" and anything else: close without an answer
}


static int32
server(void* data)
{
	int listener = (int)(addr_t)data;
	while (true) {
		int client = accept(listener, NULL, NULL);
		if (client < 0)
			return errno;
		handle(client);
		close(client);
	}
}


static int32
run_job(void* data)
{
	return ((FetchFileJob*)data)->Run();
}


struct DecisionProvider : BDecisionProvider {
};


struct JobStateListener : BSupportKit::BJobStateListener {
};


static int sFailures;
static int sPort;
static const char* sOnly;


static void
test(const char* path, const char* prefix, bool expectSuccess,
	const char* expectedContent, int32 maxRequests)
{
	if (sOnly != NULL && strcmp(sOnly, path) != 0)
		return;

	BFile file(kPath, B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
	if (prefix != NULL)
		file.Write(prefix, strlen(prefix));
	file.Unset();

	char url[128];
	snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", sPort, path);

	DecisionProvider decisionProvider;
	JobStateListener jobStateListener;
	BContext context(decisionProvider, jobStateListener);
	BEntry entry(kPath);
	FetchFileJob* job = new FetchFileJob(context, path, url, entry);

	sRequests = 0;
	thread_id thread = spawn_thread(run_job, path, B_NORMAL_PRIORITY, job);
	resume_thread(thread);
	status_t result;
	if (wait_for_thread_etc(thread, B_RELATIVE_TIMEOUT, 30000000, &result)
			!= B_OK) {
		printf("FAIL %s: still running after 30 s, %" B_PRId32
			" requests\n", path, sRequests);
		// the job can't be stopped from here: give up on the whole run
		exit(1);
	}

	char content[64] = "";
	BFile readFile(kPath, B_READ_ONLY);
	ssize_t size = readFile.Read(content, sizeof(content) - 1);
	content[size > 0 ? size : 0] = '\0';

	// the progress counts the whole file, also after a resume
	off_t contentLength = strlen(kContent);
	bool ok = (result == B_OK) == expectSuccess && sRequests <= maxRequests
		&& (expectedContent == NULL || strcmp(content, expectedContent) == 0)
		&& (!expectSuccess || (job->DownloadBytes() == contentLength
			&& job->DownloadTotalBytes() == contentLength));
	printf("%s %s: %s, %" B_PRId32 " requests, file \"%s\", progress %"
		B_PRIdOFF "/%" B_PRIdOFF "\n", ok ? "ok" : "FAIL", path,
		strerror(result), sRequests, content,
		expectSuccess ? job->DownloadBytes() : 0,
		expectSuccess ? job->DownloadTotalBytes() : 0);
	if (!ok)
		sFailures++;

	delete job;
	unlink(kPath);
}


int
main(int argc, char** argv)
{
	// a path given runs only the tests of that path
	if (argc > 1)
		sOnly = argv[1];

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
		return 2;
	}
	sPort = ntohs(address.sin_port);

	resume_thread(spawn_thread(server, "server", B_NORMAL_PRIORITY,
		(void*)(addr_t)listener));

	test("/file", NULL, true, kContent, 1);
	test("/file", "01234", true, kContent, 1);
	test("/503", NULL, false, NULL, 1);
	test("/dead", NULL, false, NULL, 1);
	test("/ignore-range", "01234", true, kContent, 1);
	test("/bad-range", "01234", false, NULL, 1);
	test("/307", NULL, true, kContent, 2);
	test("/308", NULL, true, kContent, 2);
	test("/300", NULL, false, NULL, 1);
	test("/break", NULL, true, kContent, 2);

	if (sFailures > 0) {
		printf("%d failed\n", sFailures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
