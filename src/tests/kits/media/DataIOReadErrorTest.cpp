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

	The same adapter returned new data from the source for a position that
	it had already read, after a seek back: the reader add-on, which looks
	at the start of a stream more than once, was given a stream with pieces
	missing, and could not open a WAVE stream at all.

	The source here serves an MPEG audio stream or a WAVE stream made in
	memory, and from a given offset on fails every Read() with a given error.
	The samples of the WAVE stream tell their position, and what is decoded
	is compared with them. Every case runs in its own process, so that a
	crash or a hang in one is reported as a failure and the others still run.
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
static const size_t kTagSize = 300000;
	// more than the reader has in its buffer, it has to seek over it

// 16 bit, 44100 Hz, mono
static const size_t kWaveHeaderSize = 44;
static const uint32 kWaveFrameCount = 441000;

static const off_t kFailAt = 512 * 1024;
static const unsigned kCaseTimeout = 60;
	// seconds


struct Stream {
	uint8*	data;
	size_t	size;
	int64	frameCount;
	bool	knownSamples;
};


class FailingSource : public BDataIO {
public:
	FailingSource(const Stream& stream, off_t failAt, status_t error)
		:
		fData(stream.data),
		fSize(stream.size),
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
	to silence. If \a tagSize is not 0, an empty ID3v2 tag with that much
	padding comes first.
*/
static bool
make_mpeg_stream(Stream& stream, size_t tagSize)
{
	size_t packetsAt = tagSize > 0 ? 10 + tagSize : 0;

	stream.size = packetsAt + kPacketCount * kPacketSize;
	stream.frameCount = (int64)kPacketCount * kFramesPerPacket;
	stream.knownSamples = false;
	stream.data = (uint8*)calloc(stream.size, 1);
	if (stream.data == NULL)
		return false;

	if (tagSize > 0) {
		memcpy(stream.data, "ID3\3", 4);
		// the size, seven bits in a byte
		for (int i = 0; i < 4; i++)
			stream.data[6 + i] = (tagSize >> (7 * (3 - i))) & 0x7f;
	}

	for (uint32 i = 0; i < kPacketCount; i++) {
		uint8* packet = stream.data + packetsAt + i * kPacketSize;
		packet[0] = 0xff;
		packet[1] = 0xfb;
			// MPEG 1, layer III, no checksum
		packet[2] = 0x90;
			// 128 kbit/s, 44100 Hz
		packet[3] = 0xc4;
			// mono
	}

	return true;
}


static void
put_le(uint8* at, uint32 value, int bytes)
{
	for (int i = 0; i < bytes; i++)
		at[i] = (value >> (8 * i)) & 0xff;
}


static int16
wave_sample(int64 frame)
{
	return frame & 0x7fff;
}


static bool
make_wave_stream(Stream& stream)
{
	stream.size = kWaveHeaderSize + kWaveFrameCount * 2;
	stream.frameCount = kWaveFrameCount;
	stream.knownSamples = true;
	stream.data = (uint8*)calloc(stream.size, 1);
	if (stream.data == NULL)
		return false;

	uint8* data = stream.data;
	memcpy(data, "RIFF", 4);
	put_le(data + 4, stream.size - 8, 4);
	memcpy(data + 8, "WAVEfmt ", 8);
	put_le(data + 16, 16, 4);
	put_le(data + 20, 1, 2);
		// PCM
	put_le(data + 22, 1, 2);
		// channels
	put_le(data + 24, 44100, 4);
	put_le(data + 28, 44100 * 2, 4);
		// bytes per second
	put_le(data + 32, 2, 2);
		// bytes per frame
	put_le(data + 34, 16, 2);
		// bits per sample
	memcpy(data + 36, "data", 4);
	put_le(data + 40, kWaveFrameCount * 2, 4);

	for (uint32 i = 0; i < kWaveFrameCount; i++)
		put_le(data + kWaveHeaderSize + i * 2, wave_sample(i), 2);

	return true;
}


/*!	Compares \a count decoded frames, the first of them the frame \a first
	of the stream, with what make_wave_stream() put there.
*/
static bool
check_wave_samples(const media_raw_audio_format& format, const void* buffer,
	int64 first, int64 count)
{
	if (format.channel_count != 1) {
		printf("    %" B_PRIu32 " channels decoded\n", format.channel_count);
		return false;
	}

	for (int64 i = 0; i < count; i++) {
		int32 expected = wave_sample(first + i);
		int32 sample;
		switch (format.format) {
			case media_raw_audio_format::B_AUDIO_SHORT:
				sample = ((const int16*)buffer)[i];
				break;
			case media_raw_audio_format::B_AUDIO_INT:
				sample = ((const int32*)buffer)[i] >> 16;
				break;
			case media_raw_audio_format::B_AUDIO_FLOAT:
				sample = (int32)(((const float*)buffer)[i] * 32768.0f
					+ 0.5f);
				break;
			default:
				printf("    sample format %#" B_PRIx32 " not known to the "
					"test\n", format.format);
				return false;
		}

		if (sample != expected) {
			printf("    frame %" B_PRId64 " is %" B_PRId32 ", not %" B_PRId32
				"\n", first + i, sample, expected);
			return false;
		}
	}

	return true;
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
run_case(const Stream& stream, off_t failAt, status_t error)
{
	signal(SIGSEGV, crashed);
	signal(SIGBUS, crashed);
	alarm(kCaseTimeout);

	FailingSource source(stream, failAt, error);
	BMediaFile file(&source);
	status_t status = file.InitCheck();
	printf("    InitCheck(): %s, %" B_PRIdOFF " bytes read from the source\n",
		strerror(status), source.Position());

	if (status != B_OK) {
		// Fine when the source failed before the stream could be told.
		if (source.ErrorsReturned() == 0 || failAt >= kFailAt) {
			printf("    the stream was not accepted\n");
			return 1;
		}
		return 0;
	}
	if (error != B_OK && failAt == 0) {
		printf("    the stream was accepted without any data\n");
		return 1;
	}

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
	bool samplesMatch = true;
	do {
		int64 frames = 0;
		media_header header;
		status = track->ReadFrames(buffer, &frames, &header);
		if (status == B_OK) {
			if (stream.knownSamples && samplesMatch) {
				samplesMatch = check_wave_samples(format.u.raw_audio, buffer,
					total, frames);
			}
			total += frames;
		}
	} while (status == B_OK && ++calls < stream.frameCount);

	printf("    ReadFrames() ended after %" B_PRId64 " of %" B_PRId64
		" frames: %s; the source returned its error %" B_PRId32 " times\n",
		total, stream.frameCount, strerror(status), source.ErrorsReturned());

	free(buffer);
	file.ReleaseTrack(track);

	if (status == B_OK) {
		printf("    ReadFrames() never reported the end\n");
		return 1;
	}
	if (!samplesMatch)
		return 1;

	if (error == B_OK) {
		// The MPEG audio decoder drops the frames of its start-up delay.
		int64 least = stream.frameCount;
		if (!stream.knownSamples)
			least -= kFramesPerPacket;
		if (total < least || total > stream.frameCount) {
			printf("    wrong number of frames for the whole stream\n");
			return 1;
		}
		return 0;
	}

	if (source.ErrorsReturned() == 0) {
		printf("    the source was never read up to its error\n");
		return 1;
	}
	if (total == 0 || total >= stream.frameCount) {
		printf("    wrong number of frames for the part before the error\n");
		return 1;
	}

	return 0;
}


static bool
test_case(const Stream& stream, const char* name, off_t failAt,
	status_t error)
{
	printf("%s\n", name);
	fflush(stdout);

	pid_t child = fork();
	if (child < 0) {
		printf("FAIL: %s: fork(): %s\n", name, strerror(errno));
		return false;
	}
	if (child == 0) {
		int result = run_case(stream, failAt, error);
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

	Stream mpeg;
	Stream mpegWithTag;
	Stream wave;
	if (!make_mpeg_stream(mpeg, 0) || !make_mpeg_stream(mpegWithTag, kTagSize)
		|| !make_wave_stream(wave)) {
		return 1;
	}

	int count = 0;
	int failures = 0;
#define TEST_CASE(stream, name, failAt, error) \
	count++; \
	if (!test_case(stream, name, failAt, error)) \
		failures++;

	TEST_CASE(mpeg, "MPEG audio, no error", 0, B_OK);
	TEST_CASE(mpeg, "MPEG audio, B_ERROR on the first read", 0, B_ERROR);
	TEST_CASE(mpeg, "MPEG audio, B_ERROR after 512 KiB", kFailAt, B_ERROR);
	TEST_CASE(mpeg, "MPEG audio, B_CANCELED after 512 KiB", kFailAt,
		B_CANCELED);
	TEST_CASE(mpeg, "MPEG audio, B_ERROR in the middle of a read",
		kFailAt + 4321, B_ERROR);
	TEST_CASE(mpegWithTag, "MPEG audio behind a tag, no error", 0, B_OK);
	TEST_CASE(mpegWithTag, "MPEG audio behind a tag, B_ERROR in the tag",
		kTagSize / 2, B_ERROR);
	TEST_CASE(wave, "WAVE, no error", 0, B_OK);
	TEST_CASE(wave, "WAVE, B_ERROR after 512 KiB", kFailAt, B_ERROR);

#undef TEST_CASE

	printf("%s: %d of %d cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	return failures == 0 ? 0 : 1;
}
