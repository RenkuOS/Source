/*
 * Copyright 2011-2021, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler <axeld@pinc-software.de>
 *		Rene Gollent <rene@gollent.com>
 *		Oliver Tappe <zooey@hirschkaefer.de>
 *		Stephan Aßmus <superstippi@gmx.de>
 */


#include "FetchFileJob.h"

#include <stdio.h>
#include <sys/wait.h>

#include <OS.h>

#include <Path.h>

#ifdef HAIKU_TARGET_PLATFORM_HAIKU
#	include <HttpRequest.h>
#	include <UrlRequest.h>
#	include <UrlProtocolRoster.h>
using namespace BPrivate::Network;
#endif

#include "FetchUtils.h"


namespace BPackageKit {

namespace BPrivate {


#ifdef HAIKU_TARGET_PLATFORM_HAIKU

// Give up on a connection when the server sends nothing for this long, so
// that a stalled download can't hang pkgman forever.
static const bigtime_t kInactivityTimeout = 60000000LL;
// How often a download that went quiet or broke off is resumed.
static const int32 kMaxStallRetries = 5;
// How long to wait before resuming it.
static const bigtime_t kRetryDelay = 1000000LL;


FetchFileJob::FetchFileJob(const BContext& context, const BString& title,
	const BString& fileURL, const BEntry& targetEntry)
	:
	inherited(context, title),
	fFileURL(fileURL),
	fTargetEntry(targetEntry),
	fTargetFile(&targetEntry, B_CREATE_FILE | B_WRITE_ONLY),
	fError(B_ERROR),
	fDownloadProgress(0.0),
	fBytes(0),
	fTotalBytes(0),
	fResumePosition(0),
	fHttpError(false),
	fBadRange(false),
	fUrlRequest(NULL)
{
}


FetchFileJob::~FetchFileJob()
{
	delete fUrlRequest;
}


float
FetchFileJob::DownloadProgress() const
{
	return fDownloadProgress;
}


const char*
FetchFileJob::DownloadURL() const
{
	return fFileURL.String();
}


const char*
FetchFileJob::DownloadFileName() const
{
	return fTargetEntry.Name();
}


off_t
FetchFileJob::DownloadBytes() const
{
	return fBytes;
}


off_t
FetchFileJob::DownloadTotalBytes() const
{
	return fTotalBytes;
}


status_t
FetchFileJob::Execute()
{
	status_t result = fTargetFile.InitCheck();
	if (result != B_OK)
		return result;

	result = FetchUtils::SetFileType(fTargetFile,
		"application/x-vnd.haiku-package");
	if (result != B_OK) {
		fprintf(stderr, "failed to set file type for '%s': %s\n",
			DownloadFileName(), strerror(result));
	}

	int32 stallRetries = 0;
	bool retry;
	do {
		delete fUrlRequest;
		fUrlRequest = BUrlProtocolRoster::MakeRequest(fFileURL.String(),
			&fTargetFile, this);
		if (fUrlRequest == NULL)
			return B_BAD_VALUE;

		fUrlRequest->SetTimeout(kInactivityTimeout);

		// Try to resume the download where we left off
		fResumePosition = 0;
		fHttpError = false;
		fBadRange = false;
		BHttpRequest* http = dynamic_cast<BHttpRequest*>(fUrlRequest);
		if (http != NULL && fTargetFile.GetSize(&fResumePosition) == B_OK
			&& fResumePosition > 0) {
			http->SetRangeStart(fResumePosition);
			fTargetFile.Seek(0, SEEK_END);
		} else
			fResumePosition = 0;

		thread_id thread = fUrlRequest->Run();
		wait_for_thread(thread, NULL);

		// The connection went quiet or broke off: resume where it stopped,
		// but only a few times, and only when the attempt got some data, or
		// a dead server would have us retry forever. An error answer from
		// the server is not retried: it would only send it again.
		off_t newPosition;
		bool transient = !fHttpError && (fError == B_TIMED_OUT
			|| fError == B_IO_ERROR || fError == B_DEV_TIMEOUT);
		bool progressed = fTargetFile.GetSize(&newPosition) == B_OK
			&& newPosition > fResumePosition;
		retry = transient && progressed && stallRetries < kMaxStallRetries;

		if (fError != B_OK && !retry) {
			// Something went wrong with the download. Remove whatever we
			// wrote to the file, since the content returned by the server was
			// probably not part of the file.
			fTargetFile.SetSize(fResumePosition);
		}

		if (retry) {
			stallRetries++;
			snooze(kRetryDelay);
		}
	} while (retry);

	if (fError == B_OK) {
		result = FetchUtils::MarkDownloadComplete(fTargetFile);
		if (result != B_OK) {
			fprintf(stderr, "failed to mark download '%s' as complete: %s\n",
				DownloadFileName(), strerror(result));
		}
	}

	return fError;
}


void
FetchFileJob::DownloadProgress(BUrlRequest*, off_t bytesReceived,
	off_t bytesTotal)
{
	if (bytesTotal != 0) {
		fBytes = bytesReceived;
		fTotalBytes = bytesTotal;
		fDownloadProgress = (float)bytesReceived/bytesTotal;
		NotifyStateListeners();
	}
}


void
FetchFileJob::HeadersReceived(BUrlRequest* request)
{
	if (fResumePosition == 0)
		return;

	const BHttpResult* httpResult = dynamic_cast<const BHttpResult*>
		(&request->Result());
	if (httpResult == NULL)
		return;

	if (httpResult->StatusCode() == B_HTTP_STATUS_OK) {
		// The server ignored the Range header and sends the whole file:
		// start over instead of appending it to what we have.
		fTargetFile.SetSize(0);
		fTargetFile.Seek(0, SEEK_SET);
		fResumePosition = 0;
	} else if (httpResult->StatusCode() == B_HTTP_STATUS_PARTIAL_CONTENT) {
		// "Content-Range: bytes <first>-<last>/<length>" must start where
		// the file ends.
		off_t start = -1;
		const char* range = httpResult->Headers()["Content-Range"];
		if (range == NULL
			|| sscanf(range, "bytes %" B_SCNdOFF "-", &start) != 1
			|| start != fResumePosition)
			fBadRange = true;
	}
}


void
FetchFileJob::RequestCompleted(BUrlRequest* request, bool success)
{
	fError = request->Status();

	if (success) {
		const BHttpResult* httpResult = dynamic_cast<const BHttpResult*>
			(&request->Result());
		if (httpResult != NULL) {
			uint16 code = httpResult->StatusCode();
			uint16 codeClass = BHttpRequest::StatusCodeClass(code);

			switch (codeClass) {
				case B_HTTP_STATUS_CLASS_CLIENT_ERROR:
				case B_HTTP_STATUS_CLASS_SERVER_ERROR:
					fError = B_IO_ERROR;
					fHttpError = true;
					break;
				case B_HTTP_STATUS_CLASS_REDIRECTION:
					// A redirect that wasn't followed: there is no file.
					fError = B_NOT_SUPPORTED;
					break;
				case B_HTTP_STATUS_CLASS_SUCCESS:
					fError = B_OK;
					break;
				default:
					// No answer at all, or not one we understand.
					fError = B_BAD_DATA;
					break;
			}
			switch (code) {
				case B_HTTP_STATUS_OK:
				case B_HTTP_STATUS_PARTIAL_CONTENT:
					fError = B_OK;
					break;
				case B_HTTP_STATUS_REQUEST_TIMEOUT:
				case B_HTTP_STATUS_GATEWAY_TIMEOUT:
					fError = B_DEV_TIMEOUT;
					break;
				case B_HTTP_STATUS_NOT_IMPLEMENTED:
					fError = B_NOT_SUPPORTED;
					break;
				case B_HTTP_STATUS_UNSUPPORTED_MEDIA_TYPE:
					fError = B_UNKNOWN_MIME_TYPE;
					break;
				case B_HTTP_STATUS_REQUESTED_RANGE_NOT_SATISFIABLE:
					fError = B_RESULT_NOT_REPRESENTABLE; // alias for ERANGE
					break;
				case B_HTTP_STATUS_UNAUTHORIZED:
					fError = B_PERMISSION_DENIED;
					break;
				case B_HTTP_STATUS_FORBIDDEN:
				case B_HTTP_STATUS_METHOD_NOT_ALLOWED:
				case B_HTTP_STATUS_NOT_ACCEPTABLE:
					fError = B_NOT_ALLOWED;
					break;
				case B_HTTP_STATUS_NOT_FOUND:
					fError = B_NAME_NOT_FOUND;
					break;
				case B_HTTP_STATUS_BAD_GATEWAY:
					fError = B_BAD_DATA;
					break;
				default:
					break;
			}

			if (fError == B_OK && fBadRange)
				fError = B_BAD_DATA;
		}
	}

	// Don't let a redirect take an https download to plain http.
	if (fError == B_OK && fFileURL.IStartsWith("https:")
		&& request->Url().Protocol() != "https") {
		fprintf(stderr, "refusing redirect of '%s' to '%s'\n",
			fFileURL.String(), request->Url().UrlString().String());
		fError = B_NOT_ALLOWED;
	}
}


void
FetchFileJob::Cleanup(status_t jobResult)
{
	if (jobResult != B_OK)
		fTargetEntry.Remove();
}


status_t
FetchFileJob::Stop()
{
	if (fUrlRequest == NULL)
		return B_BAD_VALUE;
	return fUrlRequest->Stop();
}


#else // HAIKU_TARGET_PLATFORM_HAIKU


FetchFileJob::FetchFileJob(const BContext& context, const BString& title,
	const BString& fileURL, const BEntry& targetEntry)
	:
	inherited(context, title),
	fFileURL(fileURL),
	fTargetEntry(targetEntry),
	fTargetFile(&targetEntry, B_CREATE_FILE | B_WRITE_ONLY),
	fDownloadProgress(0.0),
	fBytes(0),
	fTotalBytes(0)
{
}


FetchFileJob::~FetchFileJob()
{
}


float
FetchFileJob::DownloadProgress() const
{
	return fDownloadProgress;
}


const char*
FetchFileJob::DownloadURL() const
{
	return fFileURL.String();
}


const char*
FetchFileJob::DownloadFileName() const
{
	return fTargetEntry.Name();
}


off_t
FetchFileJob::DownloadBytes() const
{
	return fBytes;
}


off_t
FetchFileJob::DownloadTotalBytes() const
{
	return fTotalBytes;
}


status_t
FetchFileJob::Execute()
{
	return B_UNSUPPORTED;
}


status_t
FetchFileJob::Stop()
{
	return B_UNSUPPORTED;
}


void
FetchFileJob::Cleanup(status_t jobResult)
{
	if (jobResult != B_OK)
		fTargetEntry.Remove();
}


#endif // HAIKU_TARGET_PLATFORM_HAIKU

}	// namespace BPrivate

}	// namespace BPackageKit
