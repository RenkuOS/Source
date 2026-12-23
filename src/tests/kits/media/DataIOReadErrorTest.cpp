/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for RenkuOS issue #1597: BMediaFile(BDataIO*) crashed in
	memcpy() when the Read() of a source that cannot seek returned an error,
	as a network stream does when the connection drops. The adapter the Media
	Kit puts in front of such a source stored "the bytes read" in its buffer
	even when the count was an error code.

	The source here serves an MPEG audio stream made in memory, and from a
	given offset on fails every Read() with a given error. Every case runs in
	its own process, so that a crash or a hang in one is reported as a failure
	and the others still run.
*/


#include <DataIO.h>
#include <MediaFile.h>
#include <MediaTrack.h>

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>


// MPEG 1 layer III, 128 kbit/s, 44100 Hz, mono, no padding
static const size_t kPacketSize = 417;
static const uint32 kFramesPerPacket = 1152;
static const uint32 kPacketCount = 4000;
static const size_t kStreamSize = kPacketCount * kPacketSize;
static const int64 kFrameCount = (int64)kPacketCount * kFramesPerPacket;
static const off_t kFailAt = 512 * 1024;
static const unsigned kCaseTimeout = 60;
	// seconds


class FailingSource : public BDataIO {
public:
	FailingSource(const uint8* data, size_t size, off_t failAt,
			status_t error)
		:
		fData(data),
		fSize(size),
		fFailAt(failAt),
		fError(error),
		fPosition(0),
		fErrorsReturned(0)
	{
	}

	virtual ssize_t Read(void* buffer, size_t size)
	{
		off_t end = fSize;
		if (fError != B_OK) {
			if (fPosition >= fFailAt) {
				fErrorsReturned++;
				return fError;
			}
			end = fFailAt;
		}

		if ((off_t)size > end - fPosition)
			size = end - fPosition;
		memcpy(buffer, fData + fPosition, size);
		fPosition += size;
		return size;
	}

	virtual ssize_t Write(const void* buffer, size_t size)
	{
		return B_NOT_ALLOWED;
	}

	off_t Position() const
	{
		return fPosition;
	}

	int32 ErrorsReturned() const
	{
		return fErrorsReturned;
	}

private:
	const uint8*	fData;
	off_t			fSize;
	off_t			fFailAt;
	status_t		fError;
	off_t			fPosition;
	int32			fErrorsReturned;
};


/*!	A stream of packets that have a header and nothing else set: they decode
	to silence.
*/
static uint8*
make_stream()
{
	uint8* data = (uint8*)calloc(kStreamSize, 1);
	if (data == NULL)
		return NULL;

	for (uint32 i = 0; i < kPacketCount; i++) {
		uint8* packet = data + i * kPacketSize;
		packet[0] = 0xff;
		packet[1] = 0xfb;
			// MPEG 1, layer III, no checksum
		packet[2] = 0x90;
			// 128 kbit/s, 44100 Hz
		packet[3] = 0xc4;
			// mono
	}

	return data;
}


static void
crashed(int signal)
{
	// only async-signal-safe calls here
	static const char kMessage[] = "    caught a fatal signal\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(2);
}


/*!	Runs in the child. \a error is the status the source returns from
	\a failAt on, or B_OK for a source that never fails.
*/
static int
run_case(const uint8* data, off_t failAt, status_t error)
{
	signal(SIGSEGV, crashed);
	signal(SIGBUS, crashed);
	alarm(kCaseTimeout);

	FailingSource source(data, kStreamSize, failAt, error);
	BMediaFile file(&source);
	status_t status = file.InitCheck();
	printf("    InitCheck(): %s, %" B_PRIdOFF " bytes read from the source\n",
		strerror(status), source.Position());

	if (error != B_OK && failAt == 0) {
		// nothing could be read at all
		if (status == B_OK) {
			printf("    the file was accepted without any data\n");
			return 1;
		}
		return 0;
	}

	if (status != B_OK)
		return 1;

	BMediaTrack* track = file.TrackAt(0);
	if (track == NULL) {
		printf("    no track\n");
		return 1;
	}

	media_format format;
	format.type = B_MEDIA_RAW_AUDIO;
	format.u.raw_audio = media_raw_audio_format::wildcard;
	status = track->DecodedFormat(&format);
	if (status != B_OK) {
		printf("    DecodedFormat(): %s\n", strerror(status));
		return 1;
	}

	size_t bufferSize = format.u.raw_audio.buffer_size;
	if (bufferSize < 65536)
		bufferSize = 65536;
	char* buffer = (char*)malloc(bufferSize);
	if (buffer == NULL)
		return 1;

	// The loop ends at the first status that is not B_OK. A source that
	// failed must not look like one that goes on forever.
	int64 total = 0;
	int64 calls = 0;
	do {
		int64 frames = 0;
		media_header header;
		status = track->ReadFrames(buffer, &frames, &header);
		if (status == B_OK)
			total += frames;
	} while (status == B_OK && ++calls < kFrameCount);

	printf("    ReadFrames() ended after %" B_PRId64 " of %" B_PRId64
		" frames: %s; the source returned its error %" B_PRId32 " times\n",
		total, kFrameCount, strerror(status), source.ErrorsReturned());

	free(buffer);
	file.ReleaseTrack(track);

	if (status == B_OK) {
		printf("    ReadFrames() never reported the end\n");
		return 1;
	}

	if (error == B_OK) {
		if (total == 0 || total > kFrameCount) {
			printf("    wrong number of frames for the whole stream\n");
			return 1;
		}
		return 0;
	}

	if (source.ErrorsReturned() == 0) {
		printf("    the source was never read up to its error\n");
		return 1;
	}
	if (total == 0 || total >= kFrameCount) {
		printf("    wrong number of frames for the part before the error\n");
		return 1;
	}

	return 0;
}


static bool
test_case(const uint8* data, const char* name, off_t failAt, status_t error)
{
	printf("%s\n", name);
	fflush(stdout);

	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: %s: fork(): %s\n", name, strerror(errno));
		return false;
	}
	if (child == 0) {
		int result = run_case(data, failAt, error);
		fflush(stdout);
		_exit(result);
	}

	int status;
	if (waitpid(child, &status, 0) < 0) {
		printf("FAIL: %s: waitpid(): %s\n", name, strerror(errno));
		return false;
	}

	if (WIFSIGNALED(status)) {
		printf("FAIL: %s: %s\n", name, WTERMSIG(status) == SIGALRM
			? "did not finish in time" : "killed by a signal");
		return false;
	}
	if (WEXITSTATUS(status) != 0) {
		printf("FAIL: %s%s\n", name,
			WEXITSTATUS(status) == 2 ? ": crashed" : "");
		return false;
	}

	printf("PASS: %s\n", name);
	return true;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);

	uint8* data = make_stream();
	if (data == NULL)
		return 1;

	int failures = 0;
	if (!test_case(data, "whole stream, no error", 0, B_OK))
		failures++;
	if (!test_case(data, "B_ERROR on the first read", 0, B_ERROR))
		failures++;
	if (!test_case(data, "B_ERROR after 512 KiB", kFailAt, B_ERROR))
		failures++;
	if (!test_case(data, "B_CANCELED after 512 KiB", kFailAt, B_CANCELED))
		failures++;
	if (!test_case(data, "B_ERROR in the middle of a read", kFailAt + 4321,
			B_ERROR)) {
		failures++;
	}

	printf("%s: %d of 5 cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures);
	return failures == 0 ? 0 : 1;
}
