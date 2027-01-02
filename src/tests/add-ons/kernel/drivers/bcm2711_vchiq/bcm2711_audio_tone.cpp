/*
 * Copyright 2026, RenkuOS contributors.
 * All rights reserved. Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Plays a sine tone through an hmulti sound driver, on the Raspberry Pi 4
	through bcm2711_audio, and reports the pace the driver keeps. The media
	services must not hold the device (they open it when they start).

	bcm2711_audio_tone [-f <Hz>] [-l <dBFS>] [-r <rate>] [-t <seconds>]
		[-o <output number>] [-g <volume dB>] [<device>]
*/


#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <OS.h>

#include <hmulti_audio.h>


static const char* kDefaultDevice = "/dev/audio/hmulti/bcm2711_audio/0";


static int
usage(const char* program)
{
	fprintf(stderr, "usage: %s [-f <Hz>] [-l <dBFS>] [-r <rate>] "
		"[-t <seconds>] [-o <output>] [-g <volume dB>] [<device>]\n"
		"  output: 0 automatic, 1 headphone jack, 2 HDMI 0, 3 HDMI 1\n",
		program);
	return 1;
}


/*!	Sets the driver's output mux and volume, found by their kinds. */
static void
set_mix(int device, int output, float volume)
{
	multi_mix_control controls[32];
	multi_mix_control_info info = {};
	info.info_size = sizeof(info);
	info.control_count = 32;
	info.controls = controls;
	if (ioctl(device, B_MULTI_LIST_MIX_CONTROLS, &info, sizeof(info)) != 0) {
		printf("no mixer controls: %s\n", strerror(errno));
		return;
	}

	multi_mix_value values[32];
	int32 count = 0;
	for (int32 i = 0; i < info.control_count; i++) {
		if ((controls[i].flags & B_MULTI_MIX_KIND_MASK) == B_MULTI_MIX_GAIN
			&& volume <= 0) {
			values[count].id = controls[i].id;
			values[count++].gain = volume;
		} else if ((controls[i].flags & B_MULTI_MIX_KIND_MASK)
				== B_MULTI_MIX_MUX && output >= 0) {
			values[count].id = controls[i].id;
			values[count++].mux = output;
		}
	}

	multi_mix_value_info valueInfo = {};
	valueInfo.info_size = sizeof(valueInfo);
	valueInfo.item_count = count;
	valueInfo.values = values;
	if (count > 0 && ioctl(device, B_MULTI_SET_MIX, &valueInfo,
			sizeof(valueInfo)) != 0) {
		printf("setting output and volume: %s\n", strerror(errno));
	}
	if (ioctl(device, B_MULTI_GET_MIX, &valueInfo, sizeof(valueInfo)) == 0) {
		for (int32 i = 0; i < count; i++) {
			printf("mixer control %" B_PRId32 ": gain %.1f dB, mux %"
				B_PRIu32 "\n", values[i].id, values[i].gain, values[i].mux);
		}
	}
}


int
main(int argc, char** argv)
{
	double frequency = 1000;
	double level = -20;
	uint32 rate = 48000;
	double seconds = 5;
	int output = -1;
	float volume = 1;
		// > 0: leave as is

	int option;
	while ((option = getopt(argc, argv, "f:l:r:t:o:g:")) != -1) {
		switch (option) {
			case 'f': frequency = atof(optarg); break;
			case 'l': level = atof(optarg); break;
			case 'r': rate = strtoul(optarg, NULL, 10); break;
			case 't': seconds = atof(optarg); break;
			case 'o': output = atoi(optarg); break;
			case 'g': volume = atof(optarg); break;
			default: return usage(argv[0]);
		}
	}
	const char* path = optind < argc ? argv[optind] : kDefaultDevice;
	if (level > 0 || frequency <= 0)
		return usage(argv[0]);

	uint32 rateBit;
	switch (rate) {
		case 44100: rateBit = B_SR_44100; break;
		case 48000: rateBit = B_SR_48000; break;
		default: return usage(argv[0]);
	}

	int device = open(path, O_RDWR);
	if (device < 0) {
		fprintf(stderr, "%s: %s\n", path, strerror(errno));
		return 1;
	}

	multi_channel_info channels[16];
	multi_description description = {};
	description.info_size = sizeof(description);
	description.request_channel_count = 16;
	description.channels = channels;
	if (ioctl(device, B_MULTI_GET_DESCRIPTION, &description,
			sizeof(description)) != 0) {
		fprintf(stderr, "description: %s\n", strerror(errno));
		return 1;
	}
	printf("%s (%s): rates %#" B_PRIx32 ", formats %#" B_PRIx32 "\n",
		description.friendly_name, description.vendor_info,
		description.output_rates, description.output_formats);

	set_mix(device, output, volume);

	multi_format_info format = {};
	format.info_size = sizeof(format);
	format.output.rate = rateBit;
	format.output.format = B_FMT_16BIT;
	if (ioctl(device, B_MULTI_SET_GLOBAL_FORMAT, &format, sizeof(format))
			!= 0) {
		fprintf(stderr, "format: %s\n", strerror(errno));
		return 1;
	}

	buffer_desc descriptors[2][2];
	buffer_desc* descriptorLists[2] = { descriptors[0], descriptors[1] };
	multi_buffer_list buffers = {};
	buffers.info_size = sizeof(buffers);
	buffers.request_playback_buffers = 2;
	buffers.request_playback_channels = 2;
	buffers.playback_buffers = descriptorLists;
	if (ioctl(device, B_MULTI_GET_BUFFERS, &buffers, sizeof(buffers)) != 0) {
		fprintf(stderr, "buffers: %s\n", strerror(errno));
		return 1;
	}
	int32 bufferCount = buffers.return_playback_buffers;
	int32 frames = buffers.return_playback_buffer_size;
	printf("%" B_PRId32 " buffers of %" B_PRId32 " frames at %" B_PRIu32
		" Hz; %.0f Hz at %.1f dBFS for %.1f s\n", bufferCount, frames, rate,
		frequency, level, seconds);

	double amplitude = 32767 * pow(10, level / 20);
	double phase = 0;
	double step = 2 * M_PI * frequency / rate;

	multi_buffer_info info = {};
	info.info_size = sizeof(info);
	bigtime_t start = system_time();
	bigtime_t firstTime = 0;
	int64 firstFrames = 0;
	int32 exchanges = 0;
	int32 failures = 0;
	while (system_time() - start < seconds * 1000000) {
		if (ioctl(device, B_MULTI_BUFFER_EXCHANGE, &info, sizeof(info))
				!= 0) {
			if (++failures > 10) {
				fprintf(stderr, "exchange: %s\n", strerror(errno));
				break;
			}
			continue;
		}
		if (exchanges++ == 0) {
			firstTime = info.played_real_time;
			firstFrames = info.played_frames_count;
		}

		// the buffer after the one on its way
		int32 cycle = (info.playback_buffer_cycle + 1) % bufferCount;
		for (int32 channel = 0; channel < 2; channel++) {
			char* sample = buffers.playback_buffers[cycle][channel].base;
			size_t stride = buffers.playback_buffers[cycle][channel].stride;
			double p = phase;
			for (int32 frame = 0; frame < frames; frame++) {
				*(int16*)sample = (int16)lrint(amplitude * sin(p));
				sample += stride;
				p += step;
			}
		}
		phase = fmod(phase + step * frames, 2 * M_PI);
	}

	ioctl(device, B_MULTI_BUFFER_FORCE_STOP, NULL, 0);

	double elapsed = (info.played_real_time - firstTime) / 1000000.0;
	int64 played = info.played_frames_count - firstFrames;
	printf("%" B_PRId32 " exchanges, %" B_PRId32 " failed; %" B_PRId64
		" frames in %.3f s = %.1f frames/s\n", exchanges, failures, played,
		elapsed, elapsed > 0 ? played / elapsed : 0.0);
	close(device);
	return failures > 10 ? 1 : 0;
}
