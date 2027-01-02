/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Decodes an H.264 stream (Annex B) with the Raspberry Pi 4's firmware
	through the bcm2711_h264 driver, and prints a checksum of each picture:

	bcm2711_h264_decode [-q] [-p <pictures per second>] [-k <picture>]
		[-s <picture>] [-r <picture>] <width> <height> <file>

	-q	no checksums, only the summary (for measuring)
	-p	keep this pace instead of going as fast as possible
	-k	kill this program after that many pictures
	-s	after that many pictures, flush (as for a seek) and start again from
		the beginning
	-r	the same with a new decoder instead of the flush, to compare

	The checksums are those of FFmpeg's framecrc (the last column), if all
	values from 1 to 15 are lowered by one first: the firmware's pictures
	differ that much from FFmpeg's, in luma and chroma.
	  ffmpeg -i <file> -pix_fmt yuv420p -fps_mode passthrough -f framecrc -
*/


#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include <OS.h>

#include <bcm2711_h264.h>


static int sDevice;
static uint8* sStream;
static size_t sStreamSize;
static uint8* sPicture;
static const uint32 kPictureSize = 4 * 1024 * 1024;

static bool sQuiet;
static bigtime_t sInterval;
static int32 sKillAt = -1;
static int32 sSeekAt = -1;
static bool sReopen;
static int32 sPictures;
static bcm2711_h264_setup sSetup;
static bigtime_t sStart;
	// of decoding, also after a flush
static bigtime_t sFirstPicture;


/*!	Adler-32 from 0, as FFmpeg's framecrc. */
static void
checksum(uint32& sum, const uint8* data, uint32 size)
{
	uint32 a = sum & 0xffff;
	uint32 b = sum >> 16;
	while (size > 0) {
		uint32 count = size < 5552 ? size : 5552;
		size -= count;
		while (count-- > 0) {
			a += *data++;
			b += a;
		}
		a %= 65521;
		b %= 65521;
	}
	sum = b << 16 | a;
}


static void
print_picture(const bcm2711_h264_frame& frame)
{
	uint32 sum = 0;
	const uint8* plane = sPicture;
	for (int i = 0; i < 3; i++) {
		// luma, Cb, Cr; the chroma planes have half the size each way
		uint32 shift = i == 0 ? 0 : 1;
		uint32 stride = frame.stride >> shift;
		uint32 rows = (frame.height + shift) >> shift;
		for (uint32 y = 0; y < rows; y++) {
			checksum(sum, plane + ((frame.y >> shift) + y) * stride
				+ (frame.x >> shift), (frame.width + shift) >> shift);
		}
		plane += stride * (frame.slice_height >> shift);
	}
	printf("%6" B_PRId32 " %8" B_PRId64 " %" B_PRIu32 "x%" B_PRIu32
		" 0x%08" B_PRIx32 "\n", sPictures, frame.time, frame.width,
		frame.height, sum);
}


/*!	Fetches a picture if there is one within \a timeout. */
static status_t
fetch(bigtime_t timeout)
{
	bcm2711_h264_frame frame = {};
	frame.data = sPicture;
	frame.size = kPictureSize;
	frame.timeout = timeout;
	if (ioctl(sDevice, BCM2711_H264_GET_FRAME, &frame, sizeof(frame)) != 0)
		return errno;

	if (sFirstPicture == 0)
		sFirstPicture = system_time();
	if (!sQuiet)
		print_picture(frame);
	if (sInterval > 0)
		snooze_until(sFirstPicture + sPictures * sInterval, B_SYSTEM_TIMEBASE);
	if (++sPictures == sKillAt)
		kill(getpid(), SIGKILL);
	return B_OK;
}


static status_t
send(const uint8* data, size_t size, uint32 flags, int64 time)
{
	while (true) {
		bcm2711_h264_input input = {};
		input.data = data;
		input.size = size;
		input.flags = flags;
		input.time = time;
		input.timeout = 2000000;
		if (ioctl(sDevice, BCM2711_H264_SEND, &input, sizeof(input)) == 0)
			return B_OK;
		if (errno == B_WOULD_BLOCK) {
			status_t status = fetch(0);
			if (status != B_OK)
				return status;
		} else if (errno != B_INTERRUPTED)
			return errno;
	}
}


/*!	The offset of the next start code from \a offset on, or the end. */
static size_t
next_start_code(size_t offset)
{
	for (; offset + 3 <= sStreamSize; offset++) {
		if (sStream[offset] == 0 && sStream[offset + 1] == 0
			&& sStream[offset + 2] == 1) {
			return offset;
		}
	}
	return sStreamSize;
}


/*!	The end of the access unit that starts at \a offset: before the first
	slice of the next picture, or what comes before that slice.
*/
static size_t
find_unit_end(size_t offset)
{
	bool haveSlice = false;
	size_t nal = next_start_code(offset);
	while (nal + 4 < sStreamSize) {
		uint8 type = sStream[nal + 3] & 0x1f;
		bool slice = type >= 1 && type <= 5;
		// a first slice starts with macroblock 0, coded as a single 1 bit
		bool first = slice && (sStream[nal + 4] & 0x80) != 0;
		if (haveSlice && (first || (type >= 6 && type <= 9)))
			return nal;
		haveSlice |= slice;
		nal = next_start_code(nal + 3);
	}
	return sStreamSize;
}


static status_t
open_decoder()
{
	sDevice = open(BCM2711_H264_DEVICE, O_RDWR);
	if (sDevice < 0
		|| ioctl(sDevice, BCM2711_H264_SETUP, &sSetup, sizeof(sSetup)) != 0) {
		return errno;
	}
	return B_OK;
}


/*!	What a seek does, back to the beginning. */
static status_t
restart()
{
	bigtime_t start = system_time();
	status_t status = B_OK;
	if (sReopen) {
		close(sDevice);
		status = open_decoder();
	} else if (ioctl(sDevice, BCM2711_H264_FLUSH, NULL, 0) != 0)
		status = errno;
	sStart = system_time();
	printf("flush after %" B_PRId32 " pictures: %.1f ms%s\n", sPictures,
		(sStart - start) / 1000.0, sReopen ? ", a new decoder" : "");

	sSeekAt = -1;
	sPictures = 0;
	sFirstPicture = 0;
	return status;
}


static status_t
decode()
{
	int64 unit = 0;
	size_t offset = 0;
	while (offset < sStreamSize) {
		size_t end = find_unit_end(offset);
		int64 time = unit++ * 40000;
		for (size_t sent = offset; sent < end;) {
			size_t size = min_c(end - sent, (size_t)sSetup.input_size);
			uint32 flags = (sent == offset ? BCM2711_H264_UNIT_START : 0)
				| (sent + size == end ? BCM2711_H264_UNIT_END : 0);
			status_t status = send(sStream + sent, size, flags, time);
			if (status != B_OK)
				return status;
			sent += size;
		}
		offset = end;

		// at full speed, send() has fetched all there is
		status_t status;
		do {
			if (sSeekAt >= 0 && sPictures >= sSeekAt) {
				status = restart();
				return status == B_OK ? decode() : status;
			}
		} while ((status = fetch(0)) == B_OK);
		if (status != B_WOULD_BLOCK && status != B_TIMED_OUT
			&& status != B_INTERRUPTED) {
			return status;
		}
	}

	status_t status = send(NULL, 0, BCM2711_H264_END_OF_STREAM, 0);
	while (status == B_OK || status == B_INTERRUPTED)
		status = fetch(3000000);
	return status == B_LAST_BUFFER_ERROR ? B_OK : status;
}


int
main(int argc, char** argv)
{
	int option;
	while ((option = getopt(argc, argv, "qp:k:s:r:")) != -1) {
		switch (option) {
			case 'q':
				sQuiet = true;
				break;
			case 'p':
				sInterval = atof(optarg) > 0 ? 1000000 / atof(optarg) : 0;
				break;
			case 'k':
				sKillAt = atoi(optarg);
				break;
			case 'r':
				sReopen = true;
				// fall through
			case 's':
				sSeekAt = atoi(optarg);
				break;
			default:
				return 1;
		}
	}
	if (argc - optind != 3) {
		fprintf(stderr, "usage: %s [-q] [-p <pictures per second>]"
			" [-k <picture>] [-s <picture>] [-r <picture>] <width> <height>"
			" <file>\n",
			argv[0]);
		return 1;
	}

	FILE* file = fopen(argv[optind + 2], "rb");
	if (file == NULL) {
		perror(argv[optind + 2]);
		return 1;
	}
	fseek(file, 0, SEEK_END);
	sStreamSize = ftell(file);
	rewind(file);
	sStream = (uint8*)malloc(sStreamSize);
	sPicture = (uint8*)malloc(kPictureSize);
	if (sStream == NULL || sPicture == NULL
		|| fread(sStream, 1, sStreamSize, file) != sStreamSize) {
		fprintf(stderr, "cannot read the stream\n");
		return 1;
	}
	fclose(file);

	sSetup.width = atoi(argv[optind]);
	sSetup.height = atoi(argv[optind + 1]);
	bigtime_t start = system_time();
	status_t status = open_decoder();
	if (status != B_OK) {
		fprintf(stderr, "no decoder: %s\n", strerror(status));
		return 1;
	}
	bigtime_t ready = system_time();
	sStart = ready;

	status = decode();
	bigtime_t end = system_time();

	struct rusage usage;
	getrusage(RUSAGE_SELF, &usage);
	double seconds = (end - sStart) / 1000000.0;
	printf("%" B_PRId32 " pictures in %.3f s, %.1f per second, %.1f %% of a"
		" core; set up in %.1f ms, first picture after %.1f ms: %s\n",
		sPictures, seconds, sPictures / seconds,
		(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec
			+ (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1000000.0)
			* 100 / ((end - ready) / 1000000.0),
		(ready - start) / 1000.0,
		sFirstPicture == 0 ? 0 : (sFirstPicture - sStart) / 1000.0,
		strerror(status));

	close(sDevice);
	return status == B_OK ? 0 : 1;
}
