/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 *
 * Sound output of the Raspberry Pi 4 through the VideoCore firmware's sound
 * service. Ported from air/OS's bcm2835_audio driver
 * (src/add-ons/kernel/drivers/audio/bcm2835/bcm2835_audio.cpp, MIT); it
 * uses the bcm2711_vchiq module.
 */


/*!	The firmware does the work: the audio packets of both HDMI outputs, the
	PWM of the headphone jack, resampling and volume. This driver hands it
	16 bit stereo samples, 20 ms at a time, as messages of its "AUDS"
	service, and takes its pace from the firmware's reports of what it has
	played.

	The messages are those of Broadcom's vc_vchi_audioserv_defs.h
	(raspberrypi/userland, BSD-3-Clause; only the facts are used here). The
	output numbers (0 automatic, 1 headphone jack, 2 HDMI 0, 3 HDMI 1) and
	the volume unit (1/256 dB of attenuation) are facts of the firmware.
*/


#include <Drivers.h>
#include <KernelExport.h>

#include <stdio.h>
#include <string.h>

#include <bcm2711_vchiq.h>
#include <kernel.h>
#include <lock.h>
#include <util/AutoLock.h>

#include <hmulti_audio.h>


#define ERROR(x...)	dprintf("bcm2711_audio: " x)

#define DEVICE_NAME			"audio/hmulti/bcm2711_audio/0"

#define CHANNELS			2

#define RESULT_TIMEOUT		2000000LL

// the service's messages
enum {
	AUDIO_RESULT,
	AUDIO_COMPLETE,
	AUDIO_CONFIG,
	AUDIO_CONTROL,
	AUDIO_OPEN,
	AUDIO_CLOSE,
	AUDIO_START,
	AUDIO_STOP,
	AUDIO_WRITE
};

#define AUDIO_SERVICE		VCHIQ_FOURCC('A', 'U', 'D', 'S')
#define AUDIO_VERSION		2
	// samples in messages instead of bulk transfers
#define AUDIO_COOKIE1		VCHIQ_FOURCC('B', 'C', 'M', 'A')
#define AUDIO_COOKIE2		VCHIQ_FOURCC('D', 'A', 'T', 'A')
#define AUDIO_MAX_PACKET	4000
#define AUDIO_COUNT_MASK	0x3fffffff
	// the bits above flag an underrun


struct audio_message {
	int32	type;
	union {
		struct {
			uint32	channels;
			uint32	samplerate;
			uint32	bps;
		} config;
		struct {
			uint32	volume;
			uint32	dest;
		} control;
		struct {
			uint32	count;
			uint32	cookie1;
			uint32	cookie2;
			uint16	silence;
			uint16	max_packet;
		} write;
		struct {
			int32	success;
		} result;
		struct {
			int32	count;
			uint32	cookie1;
			uint32	cookie2;
		} complete;
	};
};

struct audio_device {
	mutex			lock;
		// commands that wait for a result, starting and stopping
	bool			opened;
	vchiq_service*	service;
	bool			serviceClosed;

	sem_id			resultSem;
	int32			result;

	uint32			rate;
	float			gain;
	uint32			destination;
};


int32 api_version = B_CUR_DRIVER_API_VERSION;

static bcm2711_vchiq_module_info* sVchiq;
static audio_device sDevice;
static const char* sDeviceNames[] = { DEVICE_NAME, NULL };


//	#pragma mark - the firmware's service


static void
service_hook(void* cookie, uint32 event, const void* data, size_t size)
{
	audio_device* device = (audio_device*)cookie;

	if (event == VCHIQ_EVENT_CLOSED) {
		device->serviceClosed = true;
		release_sem_etc(device->resultSem, 1, B_DO_NOT_RESCHEDULE);
		return;
	}

	const audio_message* message = (const audio_message*)data;
	if (size < 2 * sizeof(int32))
		return;

	if (message->type == AUDIO_RESULT) {
		device->result = message->result.success;
		release_sem_etc(device->resultSem, 1, B_DO_NOT_RESCHEDULE);
	}
}


/*!	Sends a command; waits for its result if the firmware sends one. */
static status_t
send_command(audio_device* device, audio_message& message, bool waitForResult)
{
	if (waitForResult) {
		// drop a late answer to an earlier command
		while (acquire_sem_etc(device->resultSem, 1, B_RELATIVE_TIMEOUT, 0)
				== B_OK) {
		}
	}

	status_t status = sVchiq->queue_message(device->service, &message,
		sizeof(message));
	if (status != B_OK || !waitForResult)
		return status;

	status = acquire_sem_etc(device->resultSem, 1, B_RELATIVE_TIMEOUT,
		RESULT_TIMEOUT);
	if (status != B_OK)
		return status;
	if (device->serviceClosed)
		return B_DEV_NOT_READY;
	return device->result == 0 ? B_OK : B_ERROR;
}


/*!	Volume and output. The device's lock must be held. */
static status_t
send_control(audio_device* device)
{
	audio_message message = {};
	message.type = AUDIO_CONTROL;
	message.control.dest = device->destination;
	message.control.volume = (uint32)(-device->gain * 256);
	return send_command(device, message, true);
}


static status_t
open_service(audio_device* device)
{
	device->serviceClosed = false;
	status_t status = sVchiq->open_service(AUDIO_SERVICE, AUDIO_VERSION,
		AUDIO_VERSION, service_hook, device, &device->service);
	if (status != B_OK) {
		ERROR("the firmware's sound service: %s\n", strerror(status));
		return status;
	}

	audio_message message = {};
	message.type = AUDIO_OPEN;
	status = send_command(device, message, false);
	if (status == B_OK)
		status = send_control(device);
	if (status != B_OK) {
		ERROR("opening the firmware's sound output: %s\n", strerror(status));
		sVchiq->close_service(device->service);
		device->service = NULL;
	}
	return status;
}


static void
close_service(audio_device* device)
{
	audio_message message = {};
	message.type = AUDIO_CLOSE;
	if (!device->serviceClosed)
		send_command(device, message, true);

	sVchiq->close_service(device->service);
	device->service = NULL;
}


//	#pragma mark - multi audio


static const multi_channel_info kChannels[] = {
	{ 0, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{ 1, B_MULTI_OUTPUT_CHANNEL, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{ 2, B_MULTI_OUTPUT_BUS, B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO },
	{ 3, B_MULTI_OUTPUT_BUS, B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
		B_CHANNEL_MINI_JACK_STEREO }
};


static status_t
get_description(multi_description* userData)
{
	multi_description description;
	if (user_memcpy(&description, userData, sizeof(description)) != B_OK)
		return B_BAD_ADDRESS;

	description.interface_version = B_CURRENT_INTERFACE_VERSION;
	description.interface_minimum = B_CURRENT_INTERFACE_VERSION;
	strlcpy(description.friendly_name, "Raspberry Pi sound output",
		sizeof(description.friendly_name));
	strlcpy(description.vendor_info, "Broadcom VideoCore",
		sizeof(description.vendor_info));
	description.output_channel_count = CHANNELS;
	description.input_channel_count = 0;
	description.output_bus_channel_count = CHANNELS;
	description.input_bus_channel_count = 0;
	description.aux_bus_channel_count = 0;
	description.output_rates = B_SR_48000;
	description.input_rates = 0;
	description.max_cvsr_rate = 0;
	description.min_cvsr_rate = 0;
	description.output_formats = B_FMT_16BIT;
	description.input_formats = 0;
	description.lock_sources = B_MULTI_LOCK_INTERNAL;
	description.timecode_sources = 0;
	description.interface_flags = B_MULTI_INTERFACE_PLAYBACK;
	description.start_latency = 40000;
	description.control_panel[0] = '\0';

	if (user_memcpy(userData, &description, sizeof(description)) != B_OK)
		return B_BAD_ADDRESS;
	if ((size_t)description.request_channel_count >= B_COUNT_OF(kChannels)
		&& (!IS_USER_ADDRESS(description.channels)
			|| user_memcpy(description.channels, kChannels, sizeof(kChannels))
				!= B_OK)) {
		return B_BAD_ADDRESS;
	}
	return B_OK;
}


static status_t
get_enabled_channels(multi_channel_enable* userData)
{
	multi_channel_enable data;
	if (user_memcpy(&data, userData, sizeof(data)) != B_OK)
		return B_BAD_ADDRESS;

	uint8 bits = 0x3;
	if (!IS_USER_ADDRESS(data.enable_bits)
		|| user_memcpy(data.enable_bits, &bits, 1) != B_OK) {
		return B_BAD_ADDRESS;
	}
	data.lock_source = B_MULTI_LOCK_INTERNAL;
	return user_memcpy(userData, &data, sizeof(data));
}


static status_t
get_global_format(audio_device* device, multi_format_info* userData)
{
	multi_format_info data;
	if (user_memcpy(&data, userData, sizeof(data)) != B_OK)
		return B_BAD_ADDRESS;

	data.output_latency = 0;
	data.input_latency = 0;
	data.timecode_kind = 0;
	data.input.rate = 0;
	data.input.cvsr = 0;
	data.input.format = 0;
	data.output.rate = B_SR_48000;
	data.output.cvsr = 0;
	data.output.format = B_FMT_16BIT;
	return user_memcpy(userData, &data, sizeof(data));
}


static status_t
set_global_format(audio_device* device, multi_format_info* userData)
{
	multi_format_info data;
	if (user_memcpy(&data, userData, sizeof(data)) != B_OK)
		return B_BAD_ADDRESS;

	if (data.output.rate != B_SR_48000 || data.output.format != B_FMT_16BIT)
		return B_BAD_VALUE;
	return B_OK;
}


//	#pragma mark - device


static status_t
audio_open(const char* name, uint32 flags, void** _cookie)
{
	audio_device* device = &sDevice;

	MutexLocker locker(device->lock);
	if (device->opened)
		return B_BUSY;

	status_t status = open_service(device);
	if (status != B_OK)
		return status;

	device->opened = true;
	*_cookie = device;
	return B_OK;
}


static status_t
audio_close(void* cookie)
{
	return B_OK;
}


static status_t
audio_free(void* cookie)
{
	audio_device* device = (audio_device*)cookie;

	MutexLocker locker(device->lock);
	close_service(device);
	device->opened = false;
	return B_OK;
}


static status_t
audio_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	audio_device* device = (audio_device*)cookie;

	switch (op) {
		case B_MULTI_GET_DESCRIPTION:
			return get_description((multi_description*)buffer);
		case B_MULTI_GET_ENABLED_CHANNELS:
			return get_enabled_channels((multi_channel_enable*)buffer);
		case B_MULTI_SET_ENABLED_CHANNELS:
			return B_OK;
		case B_MULTI_GET_GLOBAL_FORMAT:
			return get_global_format(device, (multi_format_info*)buffer);
		case B_MULTI_SET_GLOBAL_FORMAT:
			return set_global_format(device, (multi_format_info*)buffer);

		case B_MULTI_GET_EVENT_INFO:
		case B_MULTI_SET_EVENT_INFO:
		case B_MULTI_GET_EVENT:
		case B_MULTI_GET_CHANNEL_FORMATS:
		case B_MULTI_SET_CHANNEL_FORMATS:
		case B_MULTI_GET_BUFFERS:
		case B_MULTI_BUFFER_EXCHANGE:
		case B_MULTI_BUFFER_FORCE_STOP:
		case B_MULTI_LIST_MIX_CONTROLS:
		case B_MULTI_GET_MIX:
		case B_MULTI_SET_MIX:
		case B_MULTI_LIST_MIX_CHANNELS:
		case B_MULTI_LIST_MIX_CONNECTIONS:
		case B_MULTI_SET_BUFFERS:
		case B_MULTI_SET_START_TIME:
			return B_NOT_SUPPORTED;
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
audio_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_IO_ERROR;
}


static status_t
audio_write(void* cookie, off_t position, const void* buffer,
	size_t* _length)
{
	*_length = 0;
	return B_IO_ERROR;
}


static device_hooks sHooks = {
	audio_open,
	audio_close,
	audio_free,
	audio_control,
	audio_read,
	audio_write
};


status_t
init_hardware()
{
	return B_OK;
}


/*!	Touches no hardware: the module only loads where ACPI describes the
	VCHIQ doorbell, and the channel starts at the first open.
*/
status_t
init_driver()
{
	status_t status = get_module(BCM2711_VCHIQ_MODULE_NAME,
		(module_info**)&sVchiq);
	if (status != B_OK)
		return status;

	audio_device* device = &sDevice;
	memset(device, 0, sizeof(*device));
	mutex_init(&device->lock, "bcm2711 audio");
	device->rate = 48000;
	device->gain = 0;
	device->destination = 0;
	device->resultSem = create_sem(0, "bcm2711 audio result");
	if (device->resultSem < 0) {
		delete_sem(device->resultSem);
		mutex_destroy(&device->lock);
		put_module(BCM2711_VCHIQ_MODULE_NAME);
		return B_NO_MORE_SEMS;
	}

	return B_OK;
}


void
uninit_driver()
{
	audio_device* device = &sDevice;
	delete_sem(device->resultSem);
	mutex_destroy(&device->lock);
	put_module(BCM2711_VCHIQ_MODULE_NAME);
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	return &sHooks;
}
