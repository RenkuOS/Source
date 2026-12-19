/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "FaceTimeHDProducer.h"
#include "ColorConvert.h"

#include <Autolock.h>
#include <Buffer.h>
#include <BufferGroup.h>
#include <ParameterWeb.h>
#include <TimeSource.h>

#include <errno.h>
#include <fcntl.h>
#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>


enum {
	PARAM_GROUP_VIDEO = 1,
	PARAM_BRIGHTNESS = 10,
	PARAM_CONTRAST,
	PARAM_SATURATION,
	PARAM_HUE,
	PARAM_AUTO_WHITE_BALANCE,
};


FaceTimeHDProducer::FaceTimeHDProducer(BMediaAddOn* addOn, const char* name,
	int32 internalID, const char* devicePath)
	:
	BMediaNode(name),
	BMediaEventLooper(),
	BBufferProducer(B_MEDIA_RAW_VIDEO),
	BControllable(),
	fInitStatus(B_NO_INIT),
	fAddOn(addOn),
	fInternalID(internalID),
	fDeviceFD(-1),
	fLock("facetimehd producer lock"),
	fBufferGroup(NULL),
	fMaxWidth(FACETIMEHD_DEFAULT_WIDTH),
	fMaxHeight(FACETIMEHD_DEFAULT_HEIGHT),
	fActiveWidth(FACETIMEHD_DEFAULT_WIDTH),
	fActiveHeight(FACETIMEHD_DEFAULT_HEIGHT),
	fRawFrameSize(FACETIMEHD_DEFAULT_WIDTH * FACETIMEHD_DEFAULT_HEIGHT * 2),
	fInternalLatency(15000),
	fConnected(false),
	fEnabled(true),
	fRunning(false),
	fStopCapture(false),
	fCaptureThread(-1),
	fBrightness(128.0f),
	fContrast(128.0f),
	fSaturation(128.0f),
	fHue(128.0f),
	fAutoWhiteBalance(1),
	fLastParamChange(0)
{
	AddNodeKind(B_PHYSICAL_INPUT);

	fDeviceFD = open(devicePath, O_RDWR);
	if (fDeviceFD < 0) {
		fInitStatus = B_ENTRY_NOT_FOUND;
		return;
	}

	facetimehd_info info;
	memset(&info, 0, sizeof(info));
	if (ioctl(fDeviceFD, FACETIMEHD_GET_INFO, &info, sizeof(info)) == 0) {
		if (info.sensor_width > 0 && info.sensor_height > 0) {
			fMaxWidth = info.sensor_width;
			fMaxHeight = info.sensor_height;
		}
		if (info.active_width > 0 && info.active_height > 0) {
			fActiveWidth = info.active_width;
			fActiveHeight = info.active_height;
		} else {
			fActiveWidth = fMaxWidth;
			fActiveHeight = fMaxHeight;
		}
	}
	fRawFrameSize = fActiveWidth * fActiveHeight * 2;

	fOutput.node = media_node::null;
	fOutput.source = media_source::null;
	fOutput.destination = media_destination::null;
	fOutput.format.type = B_MEDIA_RAW_VIDEO;
	fOutput.format.u.raw_video = media_raw_video_format::wildcard;
	fOutput.format.u.raw_video.field_rate = (float)FACETIMEHD_DEFAULT_FPS;
	fOutput.format.u.raw_video.interlace = 1;
	fOutput.format.u.raw_video.first_active = 0;
	fOutput.format.u.raw_video.last_active = fActiveHeight - 1;
	fOutput.format.u.raw_video.orientation = B_VIDEO_TOP_LEFT_RIGHT;
	fOutput.format.u.raw_video.pixel_width_aspect = 1;
	fOutput.format.u.raw_video.pixel_height_aspect = 1;
	fOutput.format.u.raw_video.display.format = B_RGB32;
	fOutput.format.u.raw_video.display.line_width = fActiveWidth;
	fOutput.format.u.raw_video.display.line_count = fActiveHeight;
	fOutput.format.u.raw_video.display.bytes_per_row = fActiveWidth * 4;
	fOutput.format.u.raw_video.display.pixel_offset = 0;
	fOutput.format.u.raw_video.display.line_offset = 0;
	fOutput.format.u.raw_video.display.flags = 0;
	strlcpy(fOutput.name, name, sizeof(fOutput.name));

	fConnectedFormat = fOutput.format.u.raw_video;
	fInitStatus = B_OK;
}


FaceTimeHDProducer::~FaceTimeHDProducer()
{
	Quit();
	_HandleStop();

	delete fBufferGroup;
	fBufferGroup = NULL;

	if (fDeviceFD >= 0) {
		close(fDeviceFD);
		fDeviceFD = -1;
	}
}


BMediaAddOn*
FaceTimeHDProducer::AddOn(int32* outInternalID) const
{
	if (outInternalID != NULL)
		*outInternalID = fInternalID;
	return fAddOn;
}


status_t
FaceTimeHDProducer::HandleMessage(int32 message, const void* data, size_t size)
{
	if (BBufferProducer::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	if (BControllable::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	if (BMediaNode::HandleMessage(message, data, size) == B_OK)
		return B_OK;
	BMediaNode::HandleBadMessage(message, data, size);
	return B_ERROR;
}


void
FaceTimeHDProducer::NodeRegistered()
{
	fOutput.node = Node();
	fOutput.source.port = ControlPort();
	fOutput.source.id = 0;

	_BuildParameterWeb();
	SetPriority(B_REAL_TIME_PRIORITY);
	Run();
}


void
FaceTimeHDProducer::_BuildParameterWeb()
{
	BParameterWeb* web = new (std::nothrow) BParameterWeb();
	if (web == NULL)
		return;

	BParameterGroup* group = web->MakeGroup("FaceTime HD Camera");
	group->MakeContinuousParameter(PARAM_BRIGHTNESS, B_MEDIA_RAW_VIDEO,
		"Brightness", B_GAIN, "", 0.0f, 255.0f, 1.0f);
	group->MakeContinuousParameter(PARAM_CONTRAST, B_MEDIA_RAW_VIDEO,
		"Contrast", B_GAIN, "", 0.0f, 255.0f, 1.0f);
	group->MakeContinuousParameter(PARAM_SATURATION, B_MEDIA_RAW_VIDEO,
		"Saturation", B_GAIN, "", 0.0f, 255.0f, 1.0f);
	group->MakeContinuousParameter(PARAM_HUE, B_MEDIA_RAW_VIDEO,
		"Hue", B_GAIN, "", 0.0f, 255.0f, 1.0f);
	group->MakeDiscreteParameter(PARAM_AUTO_WHITE_BALANCE, B_MEDIA_RAW_VIDEO,
		"Auto White Balance", B_ENABLE);

	SetParameterWeb(web);
}


void
FaceTimeHDProducer::HandleEvent(const media_timed_event* event,
	bigtime_t lateness, bool realTimeEvent)
{
	(void)lateness;
	(void)realTimeEvent;

	switch (event->type) {
		case BTimedEventQueue::B_START:
			_HandleStart(event->event_time);
			break;
		case BTimedEventQueue::B_STOP:
			_HandleStop();
			break;
		default:
			break;
	}
}


status_t
FaceTimeHDProducer::FormatSuggestionRequested(media_type type, int32 quality,
	media_format* format)
{
	(void)quality;
	if (format == NULL)
		return B_BAD_VALUE;
	if (type != B_MEDIA_UNKNOWN_TYPE && type != B_MEDIA_RAW_VIDEO)
		return B_MEDIA_BAD_FORMAT;

	*format = fOutput.format;
	return B_OK;
}


status_t
FaceTimeHDProducer::FormatProposal(const media_source& output,
	media_format* format)
{
	if (output != fOutput.source)
		return B_MEDIA_BAD_SOURCE;
	if (format == NULL)
		return B_BAD_VALUE;

	if (format->type == B_MEDIA_UNKNOWN_TYPE) {
		*format = fOutput.format;
		return B_OK;
	}
	if (format->type != B_MEDIA_RAW_VIDEO)
		return B_MEDIA_BAD_FORMAT;

	media_raw_video_format& rv = format->u.raw_video;
	if (rv.display.format != B_NO_COLOR_SPACE && rv.display.format != B_RGB32)
		return B_MEDIA_BAD_FORMAT;
	rv.display.format = B_RGB32;

	uint32 width = rv.display.line_width > 0
		? rv.display.line_width : fActiveWidth;
	uint32 height = rv.display.line_count > 0
		? rv.display.line_count : fActiveHeight;

	if (width < FACETIMEHD_MIN_WIDTH)
		width = FACETIMEHD_MIN_WIDTH;
	if (width > fMaxWidth)
		width = fMaxWidth;
	width &= ~7u;
	if (height < FACETIMEHD_MIN_HEIGHT)
		height = FACETIMEHD_MIN_HEIGHT;
	if (height > fMaxHeight)
		height = fMaxHeight;

	rv.display.line_width = width;
	rv.display.line_count = height;
	rv.display.bytes_per_row = width * 4;
	rv.interlace = 1;
	rv.first_active = 0;
	rv.last_active = height - 1;
	rv.orientation = B_VIDEO_TOP_LEFT_RIGHT;
	rv.pixel_width_aspect = 1;
	rv.pixel_height_aspect = 1;
	if (rv.field_rate <= 0.0f)
		rv.field_rate = (float)FACETIMEHD_DEFAULT_FPS;

	return B_OK;
}


status_t
FaceTimeHDProducer::FormatChangeRequested(const media_source& source,
	const media_destination& destination, media_format* ioFormat,
	int32* _deprecated_)
{
	(void)destination;
	(void)_deprecated_;
	if (source != fOutput.source)
		return B_MEDIA_BAD_SOURCE;
	return B_ERROR;
}


status_t
FaceTimeHDProducer::GetNextOutput(int32* cookie, media_output* outOutput)
{
	if (cookie == NULL || outOutput == NULL)
		return B_BAD_VALUE;
	if (*cookie != 0)
		return B_BAD_INDEX;

	*outOutput = fOutput;
	*cookie = 1;
	return B_OK;
}


status_t
FaceTimeHDProducer::DisposeOutputCookie(int32 cookie)
{
	(void)cookie;
	return B_OK;
}


status_t
FaceTimeHDProducer::SetBufferGroup(const media_source& forSource,
	BBufferGroup* group)
{
	if (forSource != fOutput.source)
		return B_MEDIA_BAD_SOURCE;

	BAutolock locker(fLock);
	if (group == fBufferGroup)
		return B_OK;

	if (group == NULL && fConnected) {
		size_t bufSize = (size_t)fActiveWidth * fActiveHeight * 4;
		group = new (std::nothrow) BBufferGroup(bufSize, 4);
		if (group == NULL || group->InitCheck() != B_OK) {
			delete group;
			return B_NO_MEMORY;
		}
	}

	delete fBufferGroup;
	fBufferGroup = group;
	return B_OK;
}


status_t
FaceTimeHDProducer::GetLatency(bigtime_t* outLatency)
{
	if (outLatency == NULL)
		return B_BAD_VALUE;
	*outLatency = EventLatency() + SchedulingLatency();
	return B_OK;
}


status_t
FaceTimeHDProducer::_ApplyFormat(uint32 width, uint32 height, float fieldRate)
{
	facetimehd_format fmt;
	memset(&fmt, 0, sizeof(fmt));
	fmt.width = width;
	fmt.height = height;
	fmt.pixel_format = FACETIMEHD_PIX_FMT_YUYV;
	fmt.frame_rate = fieldRate >= 2.0f ? (uint32)(fieldRate + 0.5f)
		: FACETIMEHD_DEFAULT_FPS;

	if (ioctl(fDeviceFD, FACETIMEHD_SET_FORMAT, &fmt, sizeof(fmt)) != 0)
		return B_ERROR;

	fActiveWidth = fmt.width;
	fActiveHeight = fmt.height;
	fRawFrameSize = fmt.frame_size;
	return B_OK;
}


status_t
FaceTimeHDProducer::PrepareToConnect(const media_source& what,
	const media_destination& where, media_format* format,
	media_source* outSource, char* outName)
{
	BAutolock locker(fLock);

	if (what != fOutput.source)
		return B_MEDIA_BAD_SOURCE;
	if (fConnected)
		return B_MEDIA_ALREADY_CONNECTED;

	status_t status = FormatProposal(what, format);
	if (status != B_OK)
		return status;

	media_raw_video_format& rv = format->u.raw_video;
	status = _ApplyFormat(rv.display.line_width, rv.display.line_count,
		rv.field_rate);
	if (status != B_OK)
		return status;

	rv.display.line_width = fActiveWidth;
	rv.display.line_count = fActiveHeight;
	rv.display.bytes_per_row = fActiveWidth * 4;
	rv.last_active = fActiveHeight - 1;

	fOutput.destination = where;
	fOutput.format = *format;
	fConnectedFormat = rv;

	*outSource = fOutput.source;
	strlcpy(outName, fOutput.name, B_MEDIA_NAME_LENGTH);
	return B_OK;
}


void
FaceTimeHDProducer::Connect(status_t error, const media_source& source,
	const media_destination& destination, const media_format& format,
	char* ioName)
{
	BAutolock locker(fLock);

	if (source != fOutput.source)
		return;

	if (error != B_OK) {
		fOutput.destination = media_destination::null;
		delete fBufferGroup;
		fBufferGroup = NULL;
		return;
	}

	fOutput.destination = destination;
	fOutput.format = format;
	fConnectedFormat = format.u.raw_video;
	fConnected = true;
	fEnabled = true;
	strlcpy(ioName, fOutput.name, B_MEDIA_NAME_LENGTH);

	if (fBufferGroup == NULL) {
		size_t bufSize = (size_t)fActiveWidth * fActiveHeight * 4;
		fBufferGroup = new (std::nothrow) BBufferGroup(bufSize, 4);
		if (fBufferGroup == NULL || fBufferGroup->InitCheck() != B_OK) {
			delete fBufferGroup;
			fBufferGroup = NULL;
		}
	}

	bigtime_t downstreamLatency = 0;
	media_node_id timeSource;
	if (FindLatencyFor(destination, &downstreamLatency, &timeSource) == B_OK)
		SetEventLatency(downstreamLatency + fInternalLatency);
	else
		SetEventLatency(fInternalLatency);
}


void
FaceTimeHDProducer::Disconnect(const media_source& what,
	const media_destination& where)
{
	if (what != fOutput.source || where != fOutput.destination)
		return;

	_HandleStop();

	BAutolock locker(fLock);
	fConnected = false;
	fEnabled = false;
	fOutput.destination = media_destination::null;

	delete fBufferGroup;
	fBufferGroup = NULL;
}


void
FaceTimeHDProducer::LateNoticeReceived(const media_source& what,
	bigtime_t howMuch, bigtime_t performanceTime)
{
	(void)what;
	(void)howMuch;
	(void)performanceTime;
}


void
FaceTimeHDProducer::EnableOutput(const media_source& what, bool enabled,
	int32* _deprecated_)
{
	(void)_deprecated_;
	if (what == fOutput.source) {
		BAutolock locker(fLock);
		fEnabled = enabled;
	}
}


status_t
FaceTimeHDProducer::SetPlayRate(int32 numer, int32 denom)
{
	(void)numer;
	(void)denom;
	return B_ERROR;
}


void
FaceTimeHDProducer::AdditionalBufferRequested(const media_source& source,
	media_buffer_id prevBuffer, bigtime_t prevTime,
	const media_seek_tag* prevTag)
{
	(void)source;
	(void)prevBuffer;
	(void)prevTime;
	(void)prevTag;
}


void
FaceTimeHDProducer::LatencyChanged(const media_source& source,
	const media_destination& destination, bigtime_t newLatency, uint32 flags)
{
	(void)destination;
	(void)flags;
	if (source == fOutput.source)
		SetEventLatency(newLatency + fInternalLatency);
}


status_t
FaceTimeHDProducer::GetParameterValue(int32 id, bigtime_t* lastChange,
	void* value, size_t* size)
{
	if (value == NULL || size == NULL)
		return B_BAD_VALUE;

	BAutolock locker(fLock);
	if (lastChange != NULL)
		*lastChange = fLastParamChange;

	switch (id) {
		case PARAM_BRIGHTNESS:
			if (*size < sizeof(float))
				return B_NO_MEMORY;
			*(float*)value = fBrightness;
			*size = sizeof(float);
			return B_OK;
		case PARAM_CONTRAST:
			if (*size < sizeof(float))
				return B_NO_MEMORY;
			*(float*)value = fContrast;
			*size = sizeof(float);
			return B_OK;
		case PARAM_SATURATION:
			if (*size < sizeof(float))
				return B_NO_MEMORY;
			*(float*)value = fSaturation;
			*size = sizeof(float);
			return B_OK;
		case PARAM_HUE:
			if (*size < sizeof(float))
				return B_NO_MEMORY;
			*(float*)value = fHue;
			*size = sizeof(float);
			return B_OK;
		case PARAM_AUTO_WHITE_BALANCE:
			if (*size < sizeof(int32))
				return B_NO_MEMORY;
			*(int32*)value = fAutoWhiteBalance;
			*size = sizeof(int32);
			return B_OK;
		default:
			return B_BAD_VALUE;
	}
}


static inline float
clamp_control_float(float v)
{
	if (!(v >= 0.0f))
		return 0.0f;
	if (v > 255.0f)
		return 255.0f;
	return v;
}


void
FaceTimeHDProducer::SetParameterValue(int32 id, bigtime_t when,
	const void* value, size_t size)
{
	if (value == NULL)
		return;

	BAutolock locker(fLock);
	facetimehd_control ctrl;
	memset(&ctrl, 0, sizeof(ctrl));

	switch (id) {
		case PARAM_BRIGHTNESS:
			if (size < sizeof(float))
				return;
			fBrightness = clamp_control_float(*(const float*)value);
			ctrl.id = FACETIMEHD_CTRL_BRIGHTNESS;
			ctrl.value = (int32)(fBrightness + 0.5f);
			break;
		case PARAM_CONTRAST:
			if (size < sizeof(float))
				return;
			fContrast = clamp_control_float(*(const float*)value);
			ctrl.id = FACETIMEHD_CTRL_CONTRAST;
			ctrl.value = (int32)(fContrast + 0.5f);
			break;
		case PARAM_SATURATION:
			if (size < sizeof(float))
				return;
			fSaturation = clamp_control_float(*(const float*)value);
			ctrl.id = FACETIMEHD_CTRL_SATURATION;
			ctrl.value = (int32)(fSaturation + 0.5f);
			break;
		case PARAM_HUE:
			if (size < sizeof(float))
				return;
			fHue = clamp_control_float(*(const float*)value);
			ctrl.id = FACETIMEHD_CTRL_HUE;
			ctrl.value = (int32)(fHue + 0.5f);
			break;
		case PARAM_AUTO_WHITE_BALANCE:
			if (size < sizeof(int32))
				return;
			fAutoWhiteBalance = *(const int32*)value ? 1 : 0;
			ctrl.id = FACETIMEHD_CTRL_AUTO_WHITE_BALANCE;
			ctrl.value = fAutoWhiteBalance;
			break;
		default:
			return;
	}

	fLastParamChange = when;
	if (fDeviceFD >= 0)
		ioctl(fDeviceFD, FACETIMEHD_SET_CONTROL, &ctrl, sizeof(ctrl));
	BroadcastNewParameterValue(when, id, const_cast<void*>(value), size);
}


void
FaceTimeHDProducer::_HandleStart(bigtime_t performanceTime)
{
	(void)performanceTime;
	BAutolock locker(fLock);

	if (fRunning)
		return;

	if (fDeviceFD < 0)
		return;

	if (ioctl(fDeviceFD, FACETIMEHD_START_STREAMING, NULL, 0) != 0) {
		fprintf(stderr, "FaceTimeHDProducer: START_STREAMING failed: %s\n",
			strerror(errno));
		return;
	}

	fStopCapture = false;
	fRunning = true;
	fCaptureThread = spawn_thread(_CaptureThreadEntry, "facetimehd capture",
		B_REAL_TIME_PRIORITY, this);
	if (fCaptureThread >= 0) {
		resume_thread(fCaptureThread);
	} else {
		fRunning = false;
		ioctl(fDeviceFD, FACETIMEHD_STOP_STREAMING, NULL, 0);
	}
}


void
FaceTimeHDProducer::_HandleStop()
{
	thread_id threadToJoin = -1;
	{
		BAutolock locker(fLock);
		if (!fRunning)
			return;
		fStopCapture = true;
		fRunning = false;
		threadToJoin = fCaptureThread;
		fCaptureThread = -1;
	}

	if (fDeviceFD >= 0)
		ioctl(fDeviceFD, FACETIMEHD_STOP_STREAMING, NULL, 0);

	if (threadToJoin >= 0) {
		status_t dummy;
		wait_for_thread(threadToJoin, &dummy);
	}
}


int32
FaceTimeHDProducer::_CaptureThreadEntry(void* arg)
{
	return ((FaceTimeHDProducer*)arg)->_CaptureLoop();
}


int32
FaceTimeHDProducer::_CaptureLoop()
{
	size_t rawSize = 0;
	{
		BAutolock locker(fLock);
		rawSize = fRawFrameSize;
	}
	if (rawSize == 0)
		return B_BAD_VALUE;

	uint8* rawBuf = (uint8*)malloc(rawSize);
	if (rawBuf == NULL)
		return B_NO_MEMORY;

	while (!fStopCapture) {
		facetimehd_frame frame;
		memset(&frame, 0, sizeof(frame));
		frame.data = rawBuf;
		frame.buffer_size = rawSize;
		frame.timeout = 500000;

		if (ioctl(fDeviceFD, FACETIMEHD_DEQUEUE_FRAME, &frame, sizeof(frame))
				!= 0) {
			if (fStopCapture)
				break;
			snooze(5000);
			continue;
		}

		BAutolock locker(fLock);
		if (!fConnected || !fEnabled || fBufferGroup == NULL)
			continue;

		size_t rgbSize = (size_t)fActiveWidth * fActiveHeight * 4;
		BBuffer* buffer = fBufferGroup->RequestBuffer(rgbSize, 50000);
		if (buffer == NULL)
			continue;

		fthd_yuyv_to_rgb32((uint8_t*)buffer->Data(), rawBuf, frame.bytes_used,
			fActiveWidth, fActiveHeight);

		media_header* hdr = buffer->Header();
		hdr->type = B_MEDIA_RAW_VIDEO;
		hdr->size_used = rgbSize;
		BTimeSource* timeSource = TimeSource();
		hdr->time_source = timeSource != NULL ? timeSource->ID() : 0;
		bigtime_t now = system_time();
		hdr->start_time = timeSource != NULL
			? timeSource->PerformanceTimeFor(now) : now;
		hdr->file_pos = 0;
		hdr->orig_size = 0;
		hdr->data_offset = 0;
		hdr->u.raw_video.field_gamma = 1.0f;
		hdr->u.raw_video.field_number = frame.sequence;
		hdr->u.raw_video.field_sequence = frame.sequence;
		hdr->u.raw_video.line_count = fActiveHeight;
		hdr->u.raw_video.first_active_line = 0;
		hdr->u.raw_video.pulldown_number = 0;

		if (SendBuffer(buffer, fOutput.source, fOutput.destination) != B_OK)
			buffer->Recycle();
	}

	free(rawBuf);
	return B_OK;
}
