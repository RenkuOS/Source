/*
 * Copyright 2020, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */

#include "FileTest.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <DataIO.h>
#include <File.h>
#include <FileRequest.h>
#include <Url.h>
#include <UrlProtocolRoster.h>
#include <UrlProtocolListener.h>

#include <ThreadedTestCaller.h>
#include <TestUtils.h>

#include "TestServer.h"


using namespace BPrivate::Network;


class StopTestListener : public BDataIO {
public:
	StopTestListener(BUrlRequest* request = NULL)
	{
		SetRequest(request);
	}

	ssize_t Write(const void*, size_t size)
	{
		fRequest->Stop();
		return size;
	}

	void SetRequest(BUrlRequest* request)
	{
		fRequest = request;
	}

private:
	BUrlRequest* fRequest;
};


void
ServiceFileTest::StopTest()
{
	StopTestListener listener;
	char tmpl[] = "/tmp/filestoptestXXXXXX";
	int fd = mkstemp(tmpl);
	CHK(fd != -1);
	close(fd);

	BFile file(tmpl, O_WRONLY | O_CREAT);
	CHK(file.InitCheck() == B_OK);
	BString content;
	/* number chosen to be larger than BFileRequest buffer, adjust as needed */
	content.Append('f', 40960);

	CHK(file.WriteExactly(content.String(), content.Length()) == B_OK);

	BUrl url("file://", true);
	url.SetPath(tmpl);
	BUrlRequest *request = BUrlProtocolRoster::MakeRequest(url, &listener);
	CHK(request != NULL);

	listener.SetRequest(request);
	thread_id thr = request->Run();
	status_t dummy;
	wait_for_thread(thr, &dummy);

	CHK(request->Status() == B_INTERRUPTED);

	delete request;

	request = BUrlProtocolRoster::MakeRequest("file:///", &listener);
	CHK(request != NULL);

	listener.SetRequest(request);
	thr = request->Run();
	wait_for_thread(thr, &dummy);

	CHK(request->Status() == B_INTERRUPTED);

	delete request;
}


static BString
join_path(const char* dir, const char* name)
{
	BString path(dir);
	path << name;
	return path;
}


static status_t
run_file_request(const char* dir, const char* name, BMallocIO& output)
{
	BUrl url("file://", true);
	url.SetPath(join_path(dir, name));
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(url, &output);
	if (request == NULL)
		return B_NO_MEMORY;

	thread_id thread = request->Run();
	status_t dummy;
	wait_for_thread(thread, &dummy);
	status_t status = request->Status();
	delete request;
	return status;
}


static void
write_file(const char* dir, const char* name, const char* content)
{
	BFile file(join_path(dir, name).String(),
		B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	CHK(file.InitCheck() == B_OK);
	CHK(file.WriteExactly(content, strlen(content)) == B_OK);
}


void
ServiceFileTest::EncodedPathTest()
{
	char tmpl[] = "/tmp/fileencodedtestXXXXXX";
	CHK(mkdtemp(tmpl) != NULL);

	write_file(tmpl, "/My File.txt", "space");
	write_file(tmpl, "/50%.txt", "percent");
	write_file(tmpl, "/a+b.txt", "plus");

	// The path is percent-decoded, but "+" stays a "+".
	const char* names[] = { "/My%20File.txt", "/50%25.txt", "/a+b.txt" };
	const char* contents[] = { "space", "percent", "plus" };
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		BMallocIO output;
		CHK(run_file_request(tmpl, names[i], output) == B_OK);
		CHK(output.BufferLength() == strlen(contents[i]));
		CHK(memcmp(output.Buffer(), contents[i], strlen(contents[i])) == 0);
	}

	// A path that decodes to a NUL byte is refused.
	BMallocIO output;
	CHK(run_file_request(tmpl, "/My%00File.txt", output) == B_BAD_VALUE);
	CHK(output.BufferLength() == 0);

	unlink(join_path(tmpl, "/My File.txt").String());
	unlink(join_path(tmpl, "/50%.txt").String());
	unlink(join_path(tmpl, "/a+b.txt").String());
	rmdir(tmpl);
}


/* static */ void
ServiceFileTest::AddTests(BTestSuite& parent)
{
	CppUnit::TestSuite *suite = new CppUnit::TestSuite("ServiceFileTest");

	suite->addTest(new CppUnit::TestCaller<ServiceFileTest>("ServiceFileTest: Stop requests",
		&ServiceFileTest::StopTest));
	suite->addTest(new CppUnit::TestCaller<ServiceFileTest>(
		"ServiceFileTest: Percent-encoded paths",
		&ServiceFileTest::EncodedPathTest));

	parent.addTest("ServiceFileTest", suite);
}
