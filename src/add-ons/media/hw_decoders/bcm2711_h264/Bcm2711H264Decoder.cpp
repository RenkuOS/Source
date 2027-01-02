/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	H.264 on the Raspberry Pi 4's firmware for the FFmpeg add-on, through the
	bcm2711_h264 driver (see HwVideoDecoderPlugin.h for the interface). What
	the driver refuses, or fails at later, the FFmpeg add-on decodes in
	software. Parts are ported from air/OS's rpi_mmal add-on
	(src/add-ons/media/plugins/rpi_mmal/RpiMmalPlugin.cpp, MIT).
*/


#include <HwVideoDecoderPlugin.h>

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <deque>
#include <new>

#include <bcm2711_h264.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
}

#include "h264_headers.h"


// Pictures the decoder may be behind before we wait for it: it works on the
// next ones while the caller shows this one.
static const int32 kMaxAhead = 4;
static const bigtime_t kTimeout = 2000000;


class Bcm2711H264Decoder {
public:
	Bcm2711H264Decoder()
		:
		fDevice(-1),
		fInputSize(0),
		fLengthSize(0),
		fStarted(false),
		fEnding(false),
		fAhead(0),
		fPool(NULL),
		fPictureSize(0)
	{
	}

	~Bcm2711H264Decoder()
	{
		_DropPictures();
		av_buffer_pool_uninit(&fPool);
		if (fDevice >= 0)
			close(fDevice);
	}

	bool Init(int width, int height, const uint8_t* codecData, int size)
	{
		if (width <= 0 || height <= 0 || size <= 0
			|| !h264_parse_codec_data(codecData, size, fParameterSets,
				&fLengthSize)) {
			return false;
		}

		fDevice = open(BCM2711_H264_DEVICE, O_RDWR | O_CLOEXEC);
		if (fDevice < 0)
			return false;
		bcm2711_h264_setup setup = {};
		setup.width = width;
		setup.height = height;
		if (ioctl(fDevice, BCM2711_H264_SETUP, &setup, sizeof(setup)) != 0)
			return false;
		fInputSize = setup.input_size;
		return true;
	}

	status_t Decode(const uint8_t* data, size_t size, int64_t pts,
		AVFrame* frame, bool* _ready)
	{
		fUnit.clear();
		if (!fStarted)
			fUnit = fParameterSets;
		if (!h264_append_packet(fUnit, data, size, fLengthSize))
			return B_BAD_DATA;

		for (size_t sent = 0; sent < fUnit.size();) {
			size_t piece = min_c(fUnit.size() - sent, (size_t)fInputSize);
			uint32 flags = (sent == 0 ? BCM2711_H264_UNIT_START : 0)
				| (sent + piece == fUnit.size() ? BCM2711_H264_UNIT_END : 0);
			status_t status = _Send(&fUnit[sent], piece, flags, pts);
			if (status != B_OK)
				return status;
			fStarted = true;
			sent += piece;
		}
		fAhead++;

		if (fPictures.empty()) {
			bool wait = fAhead > kMaxAhead;
			status_t status = _Fetch(wait ? kTimeout : 0);
			if (status != B_OK && status != B_WOULD_BLOCK
				&& (wait || status != B_TIMED_OUT)) {
				return status;
			}
		}
		_TakePicture(frame, _ready);
		return B_OK;
	}

	status_t Flush(AVFrame* frame, bool* _ready)
	{
		if (!fStarted)
			return B_LAST_BUFFER_ERROR;
		if (!fEnding) {
			status_t status = _Send(NULL, 0, BCM2711_H264_END_OF_STREAM, 0);
			if (status != B_OK)
				return status;
			fEnding = true;
		}
		if (fPictures.empty()) {
			status_t status = _Fetch(kTimeout);
			if (status != B_OK)
				return status;
		}
		_TakePicture(frame, _ready);
		return B_OK;
	}

	void Reset()
	{
		_DropPictures();
		// if this fails, so will the next call, and software takes over
		if (fStarted)
			ioctl(fDevice, BCM2711_H264_FLUSH, NULL, 0);
		fStarted = false;
		fEnding = false;
		fAhead = 0;
	}

private:
	status_t _Send(const uint8_t* data, size_t size, uint32 flags, int64 time)
	{
		while (true) {
			bcm2711_h264_input input = {};
			input.data = data;
			input.size = size;
			input.flags = flags;
			input.time = time;
			input.timeout = kTimeout;
			if (ioctl(fDevice, BCM2711_H264_SEND, &input, sizeof(input)) == 0)
				return B_OK;
			if (errno == B_WOULD_BLOCK) {
				// no room before we take a picture out
				status_t status = _Fetch(0);
				if (status != B_OK)
					return status;
			} else if (errno != B_INTERRUPTED)
				return errno;
		}
	}

	/*!	Appends the decoder's next picture to fPictures. */
	status_t _Fetch(bigtime_t timeout)
	{
		while (true) {
			AVBufferRef* buffer = NULL;
			if (fPool != NULL) {
				buffer = av_buffer_pool_get(fPool);
				if (buffer == NULL)
					return B_NO_MEMORY;
			}

			bcm2711_h264_frame picture = {};
			picture.data = buffer != NULL ? buffer->data : NULL;
			picture.size = fPictureSize;
			picture.timeout = timeout;
			status_t status = ioctl(fDevice, BCM2711_H264_GET_FRAME, &picture,
				sizeof(picture)) == 0 ? B_OK : errno;
			if (status == B_OK) {
				fAhead--;
				return _AddPicture(picture, buffer);
			}

			av_buffer_unref(&buffer);
			if (status == B_BUFFER_OVERFLOW) {
				// the first picture, or larger ones from now on
				av_buffer_pool_uninit(&fPool);
				fPool = av_buffer_pool_init(
					picture.size + AV_INPUT_BUFFER_PADDING_SIZE, NULL);
				if (fPool == NULL)
					return B_NO_MEMORY;
				fPictureSize = picture.size;
			} else if (status != B_INTERRUPTED)
				return status;
		}
	}

	status_t _AddPicture(const bcm2711_h264_frame& picture,
		AVBufferRef* buffer)
	{
		AVFrame* frame = av_frame_alloc();
		if (frame == NULL) {
			av_buffer_unref(&buffer);
			return B_NO_MEMORY;
		}
		frame->buf[0] = buffer;
		frame->format = AV_PIX_FMT_YUV420P;
		frame->width = picture.width;
		frame->height = picture.height;
		frame->pts = picture.time;

		uint8_t* plane = buffer->data;
		for (int i = 0; i < 3; i++) {
			int shift = i == 0 ? 0 : 1;
			frame->linesize[i] = picture.stride >> shift;
			frame->data[i] = plane + (picture.y >> shift) * frame->linesize[i]
				+ (picture.x >> shift);
			plane += (picture.slice_height >> shift) * frame->linesize[i];
		}
		fPictures.push_back(frame);
		return B_OK;
	}

	void _TakePicture(AVFrame* frame, bool* _ready)
	{
		if (fPictures.empty())
			return;
		av_frame_move_ref(frame, fPictures.front());
		av_frame_free(&fPictures.front());
		fPictures.pop_front();
		*_ready = true;
	}

	void _DropPictures()
	{
		for (size_t i = 0; i < fPictures.size(); i++)
			av_frame_free(&fPictures[i]);
		fPictures.clear();
	}

private:
			int					fDevice;
			uint32				fInputSize;
			int					fLengthSize;
			std::vector<uint8_t> fParameterSets;
			std::vector<uint8_t> fUnit;
			bool				fStarted;
				// something was sent since the last flush
			bool				fEnding;
			int32				fAhead;
				// access units sent minus pictures fetched
			std::deque<AVFrame*> fPictures;
			AVBufferPool*		fPool;
			uint32				fPictureSize;
};


//	#pragma mark - the add-on's interface


uint32
renku_hw_video_abi_version(void)
{
	return RENKU_HW_VIDEO_ABI_VERSION(LIBAVUTIL_VERSION_MAJOR,
		sizeof(AVFrame));
}


void*
renku_hw_video_create(int codecId, int width, int height,
	const uint8_t* extradata, int extradataSize)
{
	if (codecId != AV_CODEC_ID_H264)
		return NULL;
	Bcm2711H264Decoder* decoder = new(std::nothrow) Bcm2711H264Decoder;
	if (decoder != NULL
		&& !decoder->Init(width, height, extradata, extradataSize)) {
		delete decoder;
		return NULL;
	}
	return decoder;
}


void
renku_hw_video_destroy(void* handle)
{
	delete (Bcm2711H264Decoder*)handle;
}


status_t
renku_hw_video_decode(void* handle, const uint8_t* data, size_t size,
	int64_t pts, bool wantBgra32, bool exportScanout, bool skipCpuCopy,
	AVFrame* outFrame, bool* outFrameReady, uint32* outScanoutToken,
	bool* outSkippedCpuCopy)
{
	*outFrameReady = false;
	*outScanoutToken = 0;
	*outSkippedCpuCopy = false;
	return ((Bcm2711H264Decoder*)handle)->Decode(data, size, pts, outFrame,
		outFrameReady);
}


status_t
renku_hw_video_flush(void* handle, bool wantBgra32, bool exportScanout,
	bool skipCpuCopy, AVFrame* outFrame, bool* outFrameReady,
	uint32* outScanoutToken, bool* outSkippedCpuCopy)
{
	*outFrameReady = false;
	*outScanoutToken = 0;
	*outSkippedCpuCopy = false;
	return ((Bcm2711H264Decoder*)handle)->Flush(outFrame, outFrameReady);
}


void
renku_hw_video_reset(void* handle)
{
	((Bcm2711H264Decoder*)handle)->Reset();
}


void
renku_hw_video_release_scanout(void* handle, uint32 token)
{
}


const char*
renku_hw_video_driver_name(const void* handle)
{
	return "bcm2711_h264";
}
