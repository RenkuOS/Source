/*
 * Copyright (c) 2002-2007, Jerome Duval (jerome.duval@free.fr)
 * Distributed under the terms of the MIT License.
 */
#ifndef MULTI_AUDIO_DEVICE_H
#define MULTI_AUDIO_DEVICE_H


#include "hmulti_audio.h"


#define MAX_CONTROLS	128
// Output plus input channels of one device. Every channel array, buffer list
// row and the enable bitmap is sized by it; a device with more is refused.
// This leaves room for 64 outputs and 64 inputs, the per-stream channel limit
// of FreeBSD's uaudio(4) (UAUDIO_CHANNELS_MAX).
#define MAX_CHANNELS	128
#define MAX_BUFFERS		32


class MultiAudioDevice {
public:
						MultiAudioDevice(const char* name, const char* path);
						~MultiAudioDevice();

	status_t			InitCheck() const;

	const char*			Path() const { return fPath; }
	const multi_description& Description() const { return fDescription; }
	const multi_format_info& FormatInfo() const { return fFormatInfo; }
	const multi_buffer_list& BufferList() const { return fBufferList; }
	const multi_mix_control_info& MixControlInfo() const
							{ return fMixControlInfo; }

	status_t			BufferExchange(multi_buffer_info* bufferInfo);
	status_t			SetMix(multi_mix_value_info* mixValueInfo);
	status_t			GetMix(multi_mix_value_info* mixValueInfo);

	status_t			SetInputFrameRate(uint32 multiAudioRate);
	status_t			SetOutputFrameRate(uint32 multiAudioRate);

	// Frames per buffer to ask the driver for, 0 for its default.
	uint32				BufferFrames() const { return fBufferFrames; }
	status_t			SetBufferFrames(uint32 frames);
	// The frames per buffer the driver would run for a request of \a frames
	// (0: its default) at the current format, without changing anything;
	// 0 if the driver cannot say (B_MULTI_GET_BUFFER_FRAMES). The record
	// length, which can be shorter, goes to \a recordFrames (0: none).
	uint32				BufferFramesFor(uint32 frames,
							uint32* recordFrames = NULL) const;
	// The driver's default length at the current output rate, from the last
	// time it was asked for its default at that rate; 0 if it was not.
	uint32				DefaultBufferFrames() const
							{ return fDefaultBufferFramesRate
								== fFormatInfo.output.rate
								? fDefaultBufferFrames : 0; }

	status_t			ForceStop();

	// B_OK while the driver answers requests for this device. usb_audio
	// refuses every request but the buffer exchange while it is unplugged.
	status_t			Probe();

private:
	status_t			_InitDriver();
	status_t			_GetBuffers();

private:
	status_t 			fInitStatus;
	int					fDevice;
	uint32				fBufferFrames;
	uint32				fDefaultBufferFrames;
	uint32				fDefaultBufferFramesRate;
	char				fPath[B_PATH_NAME_LENGTH];

	multi_description	fDescription;
	multi_channel_info	fChannelInfo[MAX_CHANNELS];
	multi_format_info 	fFormatInfo;
	multi_buffer_list 	fBufferList;

	multi_mix_control_info fMixControlInfo;
	multi_mix_control	fMixControl[MAX_CONTROLS];

	buffer_desc			fPlayBufferList[MAX_BUFFERS * MAX_CHANNELS];
	buffer_desc			fRecordBufferList[MAX_BUFFERS * MAX_CHANNELS];
	buffer_desc*		fPlayBuffers[MAX_BUFFERS];
	buffer_desc*		fRecordBuffers[MAX_BUFFERS];
};

#endif	// MULTI_AUDIO_DEVICE_H
