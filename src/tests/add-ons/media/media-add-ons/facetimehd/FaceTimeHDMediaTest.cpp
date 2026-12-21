/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include <Application.h>
#include <Buffer.h>
#include <BufferConsumer.h>
#include <BufferGroup.h>
#include <MediaAddOn.h>
#include <MediaEventLooper.h>
#include <MediaNode.h>
#include <MediaRoster.h>
#include <ParameterWeb.h>
#include <TimeSource.h>

#include <facetimehd.h>

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>


static const char* kDevicePath = FACETIMEHD_DEVICE_DIR "/0";
static const bigtime_t kCodyCamJitterUs = 20000;


static int sFailures = 0;


static void
record_failure(const char* fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	fprintf(stderr, "FAIL: ");
	vfprintf(stderr, fmt, args);
	fprintf(stderr, "\n");
	va_end(args);
	sFailures++;
}


class AutoFD {
public:
	AutoFD(int fd)
		:
		fFD(fd)
	{
	}

	~AutoFD()
	{
		if (fFD >= 0)
			close(fFD);
	}

	int Get() const { return fFD; }

private:
	int	fFD;
};


/* #pragma mark - Kernel Device ioctl Tests */


static void
test_device_info_and_controls()
{
	AutoFD fd(open(kDevicePath, O_RDWR));
	if (fd.Get() < 0) {
		record_failure("open(%s) failed: %s", kDevicePath, strerror(errno));
		return;
	}

	facetimehd_info info;
	memset(&info, 0, sizeof(info));
	if (ioctl(fd.Get(), FACETIMEHD_GET_INFO, &info, sizeof(info)) != 0) {
		record_failure("FACETIMEHD_GET_INFO failed: %s", strerror(errno));
		return;
	}
	if (info.firmware_loaded != 1) {
		record_failure("firmware not loaded");
		return;
	}
	if (info.sensor_width < FACETIMEHD_MIN_WIDTH
		|| info.sensor_height < FACETIMEHD_MIN_HEIGHT) {
		record_failure("invalid sensor dimensions %" B_PRIu32 "x%" B_PRIu32,
			info.sensor_width, info.sensor_height);
		return;
	}
	if (info.sensor_id1 == 0) {
		record_failure("sensor_id1 is zero");
		return;
	}

	/* Save & test all 0..255 clamped controls */
	static const uint32 kClampControls[] = {
		FACETIMEHD_CTRL_BRIGHTNESS,
		FACETIMEHD_CTRL_CONTRAST,
		FACETIMEHD_CTRL_SATURATION,
		FACETIMEHD_CTRL_HUE,
	};
	for (size_t i = 0; i < B_COUNT_OF(kClampControls); i++) {
		facetimehd_control orig;
		orig.id = kClampControls[i];
		orig.value = 0;
		if (ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &orig, sizeof(orig)) != 0) {
			record_failure("GET_CONTROL %" B_PRIu32 " failed",
				kClampControls[i]);
			return;
		}

		facetimehd_control ctrl;
		ctrl.id = kClampControls[i];
		ctrl.value = -50;
		if (ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ctrl.value != 0) {
			record_failure("control %" B_PRIu32 " low clamp expected 0, got %"
				B_PRId32, kClampControls[i], ctrl.value);
			ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
			return;
		}

		ctrl.value = 500;
		if (ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ctrl.value != 255) {
			record_failure("control %" B_PRIu32 " high clamp expected 255, "
				"got %" B_PRId32, kClampControls[i], ctrl.value);
			ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
			return;
		}

		ctrl.value = 142;
		if (ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ctrl.value != 142) {
			record_failure("control %" B_PRIu32 " expected 142, got %" B_PRId32,
				kClampControls[i], ctrl.value);
			ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
			return;
		}

		ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
	}

	/* Boolean controls: AWB and AE auto-priority */
	static const uint32 kBoolControls[] = {
		FACETIMEHD_CTRL_AUTO_WHITE_BALANCE,
		FACETIMEHD_CTRL_EXPOSURE_AUTO_PRIORITY,
	};
	for (size_t i = 0; i < B_COUNT_OF(kBoolControls); i++) {
		facetimehd_control orig;
		orig.id = kBoolControls[i];
		orig.value = 0;
		if (ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &orig, sizeof(orig)) != 0) {
			record_failure("GET_CONTROL bool %" B_PRIu32 " failed",
				kBoolControls[i]);
			return;
		}

		facetimehd_control ctrl;
		ctrl.id = kBoolControls[i];
		ctrl.value = 0;
		if (ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ctrl.value != 0) {
			record_failure("bool control %" B_PRIu32 " expected 0",
				kBoolControls[i]);
			ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
			return;
		}

		ctrl.value = 7;
		if (ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &ctrl, sizeof(ctrl)) != 0
			|| ctrl.value != 1) {
			record_failure("bool control %" B_PRIu32 " expected normalized 1",
				kBoolControls[i]);
			ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
			return;
		}

		ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &orig, sizeof(orig));
	}

	/* Invalid control ID must fail */
	facetimehd_control invalid;
	invalid.id = 9999;
	invalid.value = 0;
	if (ioctl(fd.Get(), FACETIMEHD_GET_CONTROL, &invalid, sizeof(invalid)) == 0
		|| ioctl(fd.Get(), FACETIMEHD_SET_CONTROL, &invalid,
			sizeof(invalid)) == 0) {
		record_failure("invalid control ID unexpectedly succeeded");
		return;
	}

	/* Write must fail on read-only camera device */
	uint8 dummy = 0;
	if (write(fd.Get(), &dummy, 1) >= 0) {
		record_failure("write() unexpectedly succeeded");
		return;
	}

	printf("PASS: test_device_info_and_controls\n");
}


static void
test_device_format_negotiation()
{
	AutoFD fd(open(kDevicePath, O_RDWR));
	if (fd.Get() < 0) {
		record_failure("open(%s) failed", kDevicePath);
		return;
	}

	facetimehd_info info;
	memset(&info, 0, sizeof(info));
	if (ioctl(fd.Get(), FACETIMEHD_GET_INFO, &info, sizeof(info)) != 0) {
		record_failure("GET_INFO failed");
		return;
	}

	facetimehd_format origFmt;
	memset(&origFmt, 0, sizeof(origFmt));
	if (ioctl(fd.Get(), FACETIMEHD_GET_FORMAT, &origFmt, sizeof(origFmt))
			!= 0) {
		record_failure("GET_FORMAT failed");
		return;
	}

	/* Non-8-aligned width -> aligned down to multiple of 8 */
	facetimehd_format fmt;
	memset(&fmt, 0, sizeof(fmt));
	fmt.width = 645;
	fmt.height = 480;
	fmt.frame_rate = 15;
	if (ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &fmt, sizeof(fmt)) != 0
		|| fmt.width != 640 || fmt.height != 480 || fmt.bytes_per_line != 1280
		|| fmt.frame_size != 640 * 480 * 2
		|| fmt.pixel_format != FACETIMEHD_PIX_FMT_YUYV
		|| fmt.frame_rate != 15) {
		record_failure("unexpected clamped format %" B_PRIu32 "x%" B_PRIu32
			"@%" B_PRIu32, fmt.width, fmt.height, fmt.frame_rate);
		ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &origFmt, sizeof(origFmt));
		return;
	}

	/* Below minimum clamping */
	fmt.width = 100;
	fmt.height = 100;
	fmt.frame_rate = 0;
	if (ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &fmt, sizeof(fmt)) != 0
		|| fmt.width != FACETIMEHD_MIN_WIDTH
		|| fmt.height != FACETIMEHD_MIN_HEIGHT || fmt.frame_rate != 2) {
		record_failure("min clamp got %" B_PRIu32 "x%" B_PRIu32 "@%" B_PRIu32,
			fmt.width, fmt.height, fmt.frame_rate);
		ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &origFmt, sizeof(origFmt));
		return;
	}

	/* Above maximum clamping */
	fmt.width = 9999;
	fmt.height = 9999;
	fmt.frame_rate = 120;
	if (ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &fmt, sizeof(fmt)) != 0
		|| fmt.width != (info.sensor_width & ~7u)
		|| fmt.height != info.sensor_height || fmt.frame_rate != 30) {
		record_failure("max clamp got %" B_PRIu32 "x%" B_PRIu32 "@%" B_PRIu32,
			fmt.width, fmt.height, fmt.frame_rate);
		ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &origFmt, sizeof(origFmt));
		return;
	}

	if (ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &origFmt, sizeof(origFmt))
			!= 0) {
		record_failure("restore SET_FORMAT failed");
		return;
	}

	printf("PASS: test_device_format_negotiation\n");
}


static void
test_device_streaming_and_start_stop_stress()
{
	AutoFD fd(open(kDevicePath, O_RDWR));
	if (fd.Get() < 0) {
		record_failure("open(%s) failed", kDevicePath);
		return;
	}

	facetimehd_format fmt;
	memset(&fmt, 0, sizeof(fmt));
	if (ioctl(fd.Get(), FACETIMEHD_GET_FORMAT, &fmt, sizeof(fmt)) != 0) {
		record_failure("GET_FORMAT failed");
		return;
	}

	uint8* frameBuf = (uint8*)calloc(1, fmt.frame_size);
	if (frameBuf == NULL) {
		record_failure("calloc failed");
		return;
	}

	if (ioctl(fd.Get(), FACETIMEHD_START_STREAMING, NULL, 0) != 0) {
		record_failure("START_STREAMING failed: %s", strerror(errno));
		free(frameBuf);
		return;
	}

	/* SET_FORMAT must reject with B_BUSY while streaming */
	facetimehd_format busyFmt = fmt;
	if (ioctl(fd.Get(), FACETIMEHD_SET_FORMAT, &busyFmt, sizeof(busyFmt))
			== 0) {
		record_failure("SET_FORMAT while streaming unexpectedly succeeded");
		ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0);
		free(frameBuf);
		return;
	}

	uint32 prevSeq = 0;
	bigtime_t prevTs = 0;
	for (int i = 0; i < 5; i++) {
		facetimehd_frame frame;
		memset(&frame, 0, sizeof(frame));
		frame.data = frameBuf;
		frame.buffer_size = fmt.frame_size;
		frame.timeout = 2000000;

		if (ioctl(fd.Get(), FACETIMEHD_DEQUEUE_FRAME, &frame, sizeof(frame))
				!= 0) {
			record_failure("DEQUEUE_FRAME[%d] failed: %s", i, strerror(errno));
			ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0);
			free(frameBuf);
			return;
		}
		if (frame.bytes_used != fmt.frame_size || frame.timestamp <= 0
			|| (i > 0 && (frame.sequence <= prevSeq
				|| frame.timestamp <= prevTs))) {
			record_failure("invalid frame[%d]: bytes=%zu seq=%" B_PRIu32
				" ts=%" B_PRIdBIGTIME, i, frame.bytes_used, frame.sequence,
				frame.timestamp);
			ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0);
			free(frameBuf);
			return;
		}
		prevSeq = frame.sequence;
		prevTs = frame.timestamp;
	}

	if (ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0) != 0) {
		record_failure("STOP_STREAMING failed");
		free(frameBuf);
		return;
	}

	/* Repeated start/stop stress test (regression for get_memory_map
	 * B_BUFFER_OVERFLOW under physical memory fragmentation and IOMMU leaks) */
	for (int cycle = 0; cycle < 8; cycle++) {
		if (ioctl(fd.Get(), FACETIMEHD_START_STREAMING, NULL, 0) != 0) {
			record_failure("stress cycle %d START_STREAMING failed: %s",
				cycle, strerror(errno));
			free(frameBuf);
			return;
		}

		facetimehd_frame frame;
		memset(&frame, 0, sizeof(frame));
		frame.data = frameBuf;
		frame.buffer_size = fmt.frame_size;
		frame.timeout = 2000000;
		if (ioctl(fd.Get(), FACETIMEHD_DEQUEUE_FRAME, &frame, sizeof(frame))
				!= 0) {
			record_failure("stress cycle %d DEQUEUE_FRAME failed: %s",
				cycle, strerror(errno));
			ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0);
			free(frameBuf);
			return;
		}

		if (ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0) != 0) {
			record_failure("stress cycle %d STOP_STREAMING failed", cycle);
			free(frameBuf);
			return;
		}
	}

	/* Verify read() interface auto-starts and returns a frame */
	ssize_t n = read(fd.Get(), frameBuf, fmt.frame_size);
	if (n != (ssize_t)fmt.frame_size) {
		record_failure("read() returned %zd expected %" B_PRIu32,
			n, fmt.frame_size);
		ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0);
		free(frameBuf);
		return;
	}
	if (ioctl(fd.Get(), FACETIMEHD_STOP_STREAMING, NULL, 0) != 0) {
		record_failure("STOP_STREAMING after read() failed");
		free(frameBuf);
		return;
	}

	free(frameBuf);
	printf("PASS: test_device_streaming_and_start_stop_stress\n");
}


/* #pragma mark - Media Kit Producer Integration Tests */


class TestVideoConsumer : public BMediaEventLooper, public BBufferConsumer {
public:
	TestVideoConsumer(bool supplyBuffers)
		:
		BMediaNode("FaceTimeHDTestConsumer"),
		BMediaEventLooper(),
		BBufferConsumer(B_MEDIA_RAW_VIDEO),
		fSupplyBuffers(supplyBuffers),
		fGroup(NULL),
		fBufferCount(0),
		fInJitterCount(0),
		fValidTimeSourceCount(0),
		fValidAlphaCount(0),
		fSetBuffersStatus(B_NO_INIT),
		fSetBuffersCompleted(false),
		fEnableCompleted(false)
	{
	}

	virtual ~TestVideoConsumer()
	{
		Quit();
		delete fGroup;
	}

	virtual BMediaAddOn* AddOn(int32* outID) const
	{
		if (outID != NULL)
			*outID = 0;
		return NULL;
	}

	virtual status_t HandleMessage(int32 message, const void* data, size_t size)
	{
		if (BBufferConsumer::HandleMessage(message, data, size) == B_OK)
			return B_OK;
		if (BMediaNode::HandleMessage(message, data, size) == B_OK)
			return B_OK;
		return B_ERROR;
	}

	virtual void NodeRegistered()
	{
		fInput.node = Node();
		fInput.destination.port = ControlPort();
		fInput.destination.id = 0;
		fInput.source = media_source::null;
		fInput.format.type = B_MEDIA_RAW_VIDEO;
		fInput.format.u.raw_video = media_raw_video_format::wildcard;
		fInput.format.u.raw_video.display.format = B_RGB32;
		strlcpy(fInput.name, "TestVideoIn", sizeof(fInput.name));
		Run();
	}

	virtual status_t AcceptFormat(const media_destination& dest,
		media_format* format)
	{
		if (dest != fInput.destination)
			return B_MEDIA_BAD_DESTINATION;
		if (format->type != B_MEDIA_RAW_VIDEO)
			return B_MEDIA_BAD_FORMAT;
		return B_OK;
	}

	virtual status_t GetNextInput(int32* cookie, media_input* outInput)
	{
		if (*cookie != 0)
			return B_BAD_INDEX;
		*outInput = fInput;
		(*cookie)++;
		return B_OK;
	}

	virtual void DisposeInputCookie(int32 cookie)
	{
		(void)cookie;
	}

	virtual status_t RequestCompleted(const media_request_info& info)
	{
		if (info.what == media_request_info::B_SET_OUTPUT_BUFFERS_FOR) {
			fSetBuffersStatus = info.status;
			fSetBuffersCompleted = true;
		} else if (info.what == media_request_info::B_SET_OUTPUT_ENABLED) {
			fEnableCompleted = true;
		}
		return B_OK;
	}

	virtual void BufferReceived(BBuffer* buffer)
	{
		bigtime_t now = TimeSource()->Now();
		bigtime_t diff = now - buffer->Header()->start_time;
		if (diff > -kCodyCamJitterUs && diff < kCodyCamJitterUs)
			atomic_add(&fInJitterCount, 1);
		if (buffer->Header()->time_source > 0)
			atomic_add(&fValidTimeSourceCount, 1);

		const uint8* pixels = (const uint8*)buffer->Data();
		size_t size = buffer->SizeUsed();
		if (size >= 4 && pixels[3] == 255 && pixels[size - 1] == 255)
			atomic_add(&fValidAlphaCount, 1);

		atomic_add(&fBufferCount, 1);
		buffer->Recycle();
	}

	virtual void ProducerDataStatus(const media_destination&, int32, bigtime_t)
	{
	}

	virtual status_t GetLatencyFor(const media_destination&,
		bigtime_t* outLatency, media_node_id* outTimeSource)
	{
		*outLatency = 20000;
		*outTimeSource = TimeSource()->ID();
		return B_OK;
	}

	virtual status_t Connected(const media_source& producer,
		const media_destination& where, const media_format& withFormat,
		media_input* outInput)
	{
		fInput.source = producer;
		fInput.format = withFormat;
		*outInput = fInput;

		if (fSupplyBuffers) {
			size_t size = (size_t)withFormat.u.raw_video.display.bytes_per_row
				* withFormat.u.raw_video.display.line_count;
			fGroup = new BBufferGroup(size, 3);
			if (fGroup->InitCheck() != B_OK)
				return fGroup->InitCheck();
			int32 tag = 1;
			SetOutputBuffersFor(producer, where, fGroup, NULL, &tag, true);
		}
		return B_OK;
	}

	virtual void Disconnected(const media_source&, const media_destination&)
	{
		fInput.source = media_source::null;
	}

	virtual status_t FormatChanged(const media_source&,
		const media_destination&, int32, const media_format&)
	{
		return B_OK;
	}

	virtual void HandleEvent(const media_timed_event*, bigtime_t, bool)
	{
	}

	status_t RequestEnableOutput(bool enabled)
	{
		fEnableCompleted = false;
		int32 tag = 2;
		return SetOutputEnabled(fInput.source, fInput.destination, enabled,
			NULL, &tag);
	}

	status_t RequestResetBufferGroup()
	{
		fSetBuffersCompleted = false;
		fSetBuffersStatus = B_NO_INIT;
		int32 tag = 3;
		return SetOutputBuffersFor(fInput.source, fInput.destination, NULL,
			NULL, &tag, false);
	}

	void ResetCounters()
	{
		atomic_set(&fBufferCount, 0);
		atomic_set(&fInJitterCount, 0);
		atomic_set(&fValidTimeSourceCount, 0);
		atomic_set(&fValidAlphaCount, 0);
	}

	media_input		fInput;
	bool			fSupplyBuffers;
	BBufferGroup*	fGroup;
	int32			fBufferCount;
	int32			fInJitterCount;
	int32			fValidTimeSourceCount;
	int32			fValidAlphaCount;
	status_t		fSetBuffersStatus;
	volatile bool	fSetBuffersCompleted;
	volatile bool	fEnableCompleted;
};


static void
test_media_discovery_and_parameters(BMediaRoster* roster)
{
	/* Dormant node discovery */
	dormant_node_info dormant[32];
	int32 count = B_COUNT_OF(dormant);
	status_t err = roster->GetDormantNodes(dormant, &count, NULL, NULL, NULL,
		B_BUFFER_PRODUCER | B_PHYSICAL_INPUT, 0);
	if (err != B_OK) {
		record_failure("GetDormantNodes failed: %s", strerror(err));
		return;
	}

	bool foundDormant = false;
	for (int32 i = 0; i < count; i++) {
		if (strstr(dormant[i].name, "FaceTime HD") != NULL)
			foundDormant = true;
	}
	if (!foundDormant) {
		record_failure("FaceTime HD dormant node not found");
		return;
	}

	/* Live video input node discovery + B_PHYSICAL_INPUT kind */
	media_node producer;
	err = roster->GetVideoInput(&producer);
	if (err != B_OK) {
		record_failure("GetVideoInput failed: %s", strerror(err));
		return;
	}

	bool ok = true;
	const uint32 kRequiredKinds = B_BUFFER_PRODUCER | B_PHYSICAL_INPUT
		| B_CONTROLLABLE;
	if ((producer.kind & kRequiredKinds) != kRequiredKinds) {
		record_failure("live producer missing required kinds (0x%" B_PRIx32 ")",
			producer.kind);
		ok = false;
	}

	media_output outputs[4];
	int32 outCount = 0;
	if (ok && (roster->GetFreeOutputsFor(producer, outputs, 4, &outCount,
			B_MEDIA_RAW_VIDEO) != B_OK || outCount != 1
			|| outputs[0].format.type != B_MEDIA_RAW_VIDEO
			|| outputs[0].format.u.raw_video.display.format != B_RGB32)) {
		record_failure("unexpected output enumeration (count=%" B_PRId32 ")",
			outCount);
		ok = false;
	}

	BParameterWeb* web = NULL;
	if (ok) {
		err = roster->GetParameterWebFor(producer, &web);
		if (err != B_OK || web == NULL || web->CountParameters() != 5) {
			record_failure("GetParameterWebFor failed or wrong count");
			ok = false;
		}
	}

	if (ok && web != NULL) {
		for (int32 i = 0; i < web->CountParameters(); i++) {
			BParameter* param = web->ParameterAt(i);
			if (param == NULL) {
				record_failure("null parameter at %" B_PRId32, i);
				ok = false;
				break;
			}
			if (param->Type() == BParameter::B_CONTINUOUS_PARAMETER) {
				float orig = 0.0f;
				size_t sz = sizeof(orig);
				bigtime_t when = 0;
				float testVal = 150.0f;
				float readBack = 0.0f;
				if (param->GetValue(&orig, &sz, &when) != B_OK
					|| param->SetValue(&testVal, sizeof(testVal), 0) != B_OK
					|| param->GetValue(&readBack, &sz, &when) != B_OK
					|| readBack != 150.0f) {
					record_failure("continuous param round-trip failed for %s",
						param->Name());
					ok = false;
				}
				param->SetValue(&orig, sizeof(orig), 0);
			} else if (param->Type() == BParameter::B_DISCRETE_PARAMETER) {
				int32 orig = 0;
				size_t sz = sizeof(orig);
				bigtime_t when = 0;
				if (param->GetValue(&orig, &sz, &when) != B_OK) {
					record_failure("discrete GetValue failed for %s",
						param->Name());
					ok = false;
					continue;
				}
				int32 toggled = orig ? 0 : 1;
				int32 readBack = -1;
				if (param->SetValue(&toggled, sizeof(toggled), 0) != B_OK
					|| param->GetValue(&readBack, &sz, &when) != B_OK
					|| readBack != toggled) {
					record_failure("discrete param round-trip failed for %s",
						param->Name());
					ok = false;
				}
				param->SetValue(&orig, sizeof(orig), 0);
			}
		}
	}

	delete web;
	roster->ReleaseNode(producer);
	if (ok)
		printf("PASS: test_media_discovery_and_parameters\n");
}


static void
test_media_format_negotiation(BMediaRoster* roster)
{
	media_node producer;
	if (roster->GetVideoInput(&producer) != B_OK) {
		record_failure("GetVideoInput failed");
		return;
	}

	TestVideoConsumer* consumer = new TestVideoConsumer(false);
	if (roster->RegisterNode(consumer) != B_OK) {
		record_failure("RegisterNode failed");
		consumer->Release();
		roster->ReleaseNode(producer);
		return;
	}

	bool ok = true;
	media_output out;
	media_input in;
	int32 cnt = 0;
	if (roster->GetFreeOutputsFor(producer, &out, 1, &cnt,
			B_MEDIA_RAW_VIDEO) != B_OK || cnt != 1
		|| roster->GetFreeInputsFor(consumer->Node(), &in, 1, &cnt,
			B_MEDIA_RAW_VIDEO) != B_OK || cnt != 1) {
		record_failure("GetFreeOutputsFor/InputsFor failed");
		ok = false;
	}

	if (ok) {
		/* Reject unsupported colorspace (B_GRAY8) */
		media_format badFmt;
		badFmt.type = B_MEDIA_RAW_VIDEO;
		badFmt.u.raw_video = media_raw_video_format::wildcard;
		badFmt.u.raw_video.display.format = B_GRAY8;
		if (roster->Connect(out.source, in.destination, &badFmt, &out, &in)
				== B_OK) {
			record_failure("B_GRAY8 format unexpectedly accepted");
			roster->Disconnect(producer.node, out.source, consumer->ID(),
				in.destination);
			ok = false;
		}
	}

	if (ok) {
		/* Accept 645x480 and align width to 640 */
		media_format fmt640;
		fmt640.type = B_MEDIA_RAW_VIDEO;
		fmt640.u.raw_video = media_raw_video_format::wildcard;
		fmt640.u.raw_video.display.format = B_RGB32;
		fmt640.u.raw_video.display.line_width = 645;
		fmt640.u.raw_video.display.line_count = 480;
		if (roster->Connect(out.source, in.destination, &fmt640, &out, &in)
				!= B_OK) {
			record_failure("Connect 645x480 failed");
			ok = false;
		} else {
			if (fmt640.u.raw_video.display.line_width != 640
				|| fmt640.u.raw_video.display.line_count != 480
				|| fmt640.u.raw_video.display.bytes_per_row != 640 * 4) {
				record_failure("unexpected negotiated format %" B_PRIu32 "x%"
					B_PRIu32, fmt640.u.raw_video.display.line_width,
					fmt640.u.raw_video.display.line_count);
				ok = false;
			}
			roster->Disconnect(producer.node, out.source, consumer->ID(),
				in.destination);
		}
	}

	if (ok) {
		/* Restore 1280x720 */
		cnt = 0;
		if (roster->GetFreeOutputsFor(producer, &out, 1, &cnt,
				B_MEDIA_RAW_VIDEO) != B_OK || cnt != 1
			|| roster->GetFreeInputsFor(consumer->Node(), &in, 1, &cnt,
				B_MEDIA_RAW_VIDEO) != B_OK || cnt != 1) {
			record_failure("GetFreeOutputs/Inputs for restore failed");
			ok = false;
		} else {
			media_format fmt720;
			fmt720.type = B_MEDIA_RAW_VIDEO;
			fmt720.u.raw_video = media_raw_video_format::wildcard;
			fmt720.u.raw_video.display.format = B_RGB32;
			fmt720.u.raw_video.display.line_width = 1280;
			fmt720.u.raw_video.display.line_count = 720;
			if (roster->Connect(out.source, in.destination, &fmt720, &out, &in)
					!= B_OK) {
				record_failure("Connect 1280x720 restore failed");
				ok = false;
			} else {
				roster->Disconnect(producer.node, out.source, consumer->ID(),
					in.destination);
			}
		}
	}

	roster->ReleaseNode(producer);
	roster->UnregisterNode(consumer);
	consumer->Release();
	if (ok)
		printf("PASS: test_media_format_negotiation\n");
}


static void
test_media_streaming_codycam_and_regressions(BMediaRoster* roster)
{
	media_node timeSource;
	media_node producer;
	if (roster->GetTimeSource(&timeSource) != B_OK
		|| roster->GetVideoInput(&producer) != B_OK) {
		record_failure("GetTimeSource/GetVideoInput failed");
		return;
	}

	bool ok = true;

	/* 1. CodyCam-style session: consumer BBufferGroup, EnableOutput(false/true),
	 *    SetBufferGroup(NULL) fallback, and leaving output disabled on disconnect */
	{
		TestVideoConsumer* consumer = new TestVideoConsumer(true);
		if (roster->RegisterNode(consumer) != B_OK) {
			record_failure("RegisterNode failed");
			consumer->Release();
			roster->ReleaseNode(producer);
			return;
		}

		media_output out;
		media_input in;
		int32 cnt = 0;
		bool connected = false;
		if (roster->GetFreeOutputsFor(producer, &out, 1, &cnt,
				B_MEDIA_RAW_VIDEO) == B_OK && cnt == 1
			&& roster->GetFreeInputsFor(consumer->Node(), &in, 1, &cnt,
				B_MEDIA_RAW_VIDEO) == B_OK && cnt == 1) {
			media_format fmt;
			fmt.type = B_MEDIA_RAW_VIDEO;
			fmt.u.raw_video = media_raw_video_format::wildcard;
			fmt.u.raw_video.display.format = B_RGB32;
			if (roster->Connect(out.source, in.destination, &fmt, &out, &in)
					== B_OK) {
				connected = true;
			}
		}

		if (!connected) {
			record_failure("CodyCam session Connect failed");
			ok = false;
		} else {
			roster->SetTimeSourceFor(producer.node, timeSource.node);
			roster->SetTimeSourceFor(consumer->ID(), timeSource.node);

			BTimeSource* tso = roster->MakeTimeSourceFor(producer);
			bigtime_t perf = tso->PerformanceTimeFor(
				BTimeSource::RealTime() + 30000);
			tso->Release();

			roster->StartNode(producer, perf);
			roster->StartNode(consumer->Node(), perf);
			snooze(600000);

			int32 got = atomic_get(&consumer->fBufferCount);
			int32 inJitter = atomic_get(&consumer->fInJitterCount);
			int32 validTS = atomic_get(&consumer->fValidTimeSourceCount);
			int32 validAlpha = atomic_get(&consumer->fValidAlphaCount);

			if (!consumer->fSetBuffersCompleted
				|| consumer->fSetBuffersStatus != B_OK) {
				record_failure("SetOutputBuffersFor did not succeed");
				ok = false;
			} else if (got < 3) {
				record_failure("expected >= 3 buffers, got %" B_PRId32, got);
				ok = false;
			} else if (inJitter != got || validTS != got || validAlpha != got) {
				record_failure("buffer header/pixel checks failed "
					"(got=%" B_PRId32 " jitter=%" B_PRId32 " ts=%" B_PRId32
					" alpha=%" B_PRId32 ")", got, inJitter, validTS, validAlpha);
				ok = false;
			}

			if (ok) {
				consumer->RequestEnableOutput(false);
				snooze(100000);
				consumer->ResetCounters();
				snooze(250000);
				if (atomic_get(&consumer->fBufferCount) != 0) {
					record_failure("received buffers while output disabled");
					ok = false;
				}
			}

			if (ok) {
				consumer->RequestEnableOutput(true);
				snooze(350000);
				if (atomic_get(&consumer->fBufferCount) < 3) {
					record_failure("buffers did not resume on re-enable");
					ok = false;
				}
			}

			if (ok) {
				consumer->RequestResetBufferGroup();
				snooze(100000);
				if (!consumer->fSetBuffersCompleted
					|| consumer->fSetBuffersStatus != B_OK) {
					record_failure("SetBufferGroup(NULL) failed: %s",
						strerror(consumer->fSetBuffersStatus));
					ok = false;
				} else {
					consumer->ResetCounters();
					snooze(350000);
					if (atomic_get(&consumer->fBufferCount) < 3) {
						record_failure("buffers stopped after "
							"SetBufferGroup(NULL)");
						ok = false;
					}
				}
			}

			/* Leave output disabled right before disconnecting to verify the
			 * next Connect() resets fEnabled = true */
			consumer->RequestEnableOutput(false);
			snooze(50000);

			roster->StopNode(producer, 0, true);
			roster->StopNode(consumer->Node(), 0, true);
			roster->Disconnect(producer.node, out.source, consumer->ID(),
				in.destination);
		}

		roster->UnregisterNode(consumer);
		consumer->Release();
	}

	/* 2. Multi-cycle reconnect regression (internal vs consumer buffer groups,
	 *    immediately following a session that left output disabled) */
	for (int cycle = 0; ok && cycle < 3; cycle++) {
		bool supply = (cycle % 2 == 1);
		TestVideoConsumer* consumer = new TestVideoConsumer(supply);
		if (roster->RegisterNode(consumer) != B_OK) {
			record_failure("reconnect cycle %d RegisterNode failed", cycle);
			consumer->Release();
			ok = false;
			break;
		}

		media_output out;
		media_input in;
		int32 cnt = 0;
		bool connected = false;
		if (roster->GetFreeOutputsFor(producer, &out, 1, &cnt,
				B_MEDIA_RAW_VIDEO) == B_OK && cnt == 1
			&& roster->GetFreeInputsFor(consumer->Node(), &in, 1, &cnt,
				B_MEDIA_RAW_VIDEO) == B_OK && cnt == 1) {
			media_format fmt;
			fmt.type = B_MEDIA_RAW_VIDEO;
			fmt.u.raw_video = media_raw_video_format::wildcard;
			fmt.u.raw_video.display.format = B_RGB32;
			if (roster->Connect(out.source, in.destination, &fmt, &out, &in)
					== B_OK) {
				connected = true;
			}
		}

		if (!connected) {
			record_failure("reconnect cycle %d Connect failed", cycle);
			ok = false;
		} else {
			roster->SetTimeSourceFor(producer.node, timeSource.node);
			roster->SetTimeSourceFor(consumer->ID(), timeSource.node);

			BTimeSource* tso = roster->MakeTimeSourceFor(producer);
			bigtime_t perf = tso->PerformanceTimeFor(
				BTimeSource::RealTime() + 30000);
			tso->Release();

			roster->StartNode(producer, perf);
			roster->StartNode(consumer->Node(), perf);
			snooze(500000);

			int32 got = atomic_get(&consumer->fBufferCount);
			if (got < 3) {
				record_failure("reconnect cycle %d (supply=%d) expected >= 3 "
					"buffers, got %" B_PRId32, cycle, supply ? 1 : 0, got);
				ok = false;
			}

			roster->StopNode(producer, 0, true);
			roster->StopNode(consumer->Node(), 0, true);
			roster->Disconnect(producer.node, out.source, consumer->ID(),
				in.destination);
		}

		roster->UnregisterNode(consumer);
		consumer->Release();
	}

	roster->ReleaseNode(producer);
	if (ok)
		printf("PASS: test_media_streaming_codycam_and_regressions\n");
}


int
main()
{
	struct stat st;
	if (stat(kDevicePath, &st) != 0) {
		printf("SKIP: %s not present on this machine\n", kDevicePath);
		return 0;
	}

	test_device_info_and_controls();
	test_device_format_negotiation();
	test_device_streaming_and_start_stop_stress();

	BApplication app("application/x-vnd.renkuos-facetimehd-test");
	status_t err = B_OK;
	BMediaRoster* roster = BMediaRoster::Roster(&err);
	if (roster == NULL || err != B_OK) {
		fprintf(stderr, "FAIL: BMediaRoster::Roster failed: %s\n",
			strerror(err));
		return 1;
	}

	test_media_discovery_and_parameters(roster);
	test_media_format_negotiation(roster);
	test_media_streaming_codycam_and_regressions(roster);

	if (sFailures > 0) {
		fprintf(stderr, "FAILED: %d test(s) failed\n", sFailures);
		return 1;
	}

	printf("ALL FACETIMEHD HARDWARE & MEDIA KIT TESTS PASSED\n");
	return 0;
}
