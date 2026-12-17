/*
 * Copyright 2009-2010, Stephan Amßus <superstippi@gmx.de>
 * Copyright 2018, Dario Casalinuovo
 * All rights reserved. Distributed under the terms of the MIT license.
 */


#include "AVCodecEncoder.h"

#include <new>

#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Roster.h>

extern "C" {
	#include "rational.h"
}

#include "EncoderTable.h"
#include "gfx_util.h"


#undef TRACE
//#define TRACE_AV_CODEC_ENCODER
#ifdef TRACE_AV_CODEC_ENCODER
#	define TRACE	printf
#	define TRACE_IO(a...)
#else
#	define TRACE(a...)
#	define TRACE_IO(a...)
#endif


static const size_t kDefaultChunkBufferSize = 2 * 1024 * 1024;


AVCodecEncoder::AVCodecEncoder(uint32 codecID, int bitRateScale)
	:
	Encoder(),
	fBitRateScale(bitRateScale),
	fCodecID((CodecID)codecID),
	fCodec(NULL),
	fCodecContext(NULL),
	fCodecInitStatus(CODEC_INIT_NEEDED),
	fFrame(av_frame_alloc()),
	fSwsContext(NULL),
	fSwrContext(NULL),
	fFramesWritten(0),
	fFlushed(false)
{
	TRACE("AVCodecEncoder::AVCodecEncoder()\n");
	_Init();
}


void
AVCodecEncoder::_Init()
{
	fChunkBuffer = new(std::nothrow) uint8[kDefaultChunkBufferSize];
	if (fCodecID > 0) {
		fCodec = avcodec_find_encoder(fCodecID);
		TRACE("  found AVCodec for %u: %p\n", fCodecID, fCodec);
	}

#if LIBAVCODEC_VERSION_MAJOR >= 60
	fAudioFifo = av_fifo_alloc2(0, 1, AV_FIFO_FLAG_AUTO_GROW);
#else
	fAudioFifo = av_fifo_alloc(0);
#endif

	// Initial parameters, so we know if the user changed them
	fEncodeParameters.avg_field_size = 0;
	fEncodeParameters.max_field_size = 0;
	fEncodeParameters.quality = 1.0f;
}


AVCodecEncoder::~AVCodecEncoder()
{
	TRACE("AVCodecEncoder::~AVCodecEncoder()\n");

	if (fSwsContext != NULL)
		sws_freeContext(fSwsContext);
	swr_free(&fSwrContext);

#if LIBAVCODEC_VERSION_MAJOR >= 60
	av_fifo_freep2(&fAudioFifo);
#else
	av_fifo_free(fAudioFifo);
#endif

	if (fFrame != NULL) {
		av_frame_free(&fFrame);
	}

	if (fCodecContext != NULL) {
		avcodec_close(fCodecContext);
		avcodec_free_context(&fCodecContext);
	}

	delete[] fChunkBuffer;
}


status_t
AVCodecEncoder::AcceptedFormat(const media_format* proposedInputFormat,
	media_format* _acceptedInputFormat)
{
	TRACE("AVCodecEncoder::AcceptedFormat(%p, %p)\n", proposedInputFormat,
		_acceptedInputFormat);

	if (proposedInputFormat == NULL)
		return B_BAD_VALUE;

	if (_acceptedInputFormat != NULL) {
		*_acceptedInputFormat = *proposedInputFormat;
	}

	return B_OK;
}


status_t
AVCodecEncoder::SetUp(const media_format* inputFormat)
{
	TRACE("AVCodecEncoder::SetUp()\n");

	if (inputFormat == NULL)
		return B_BAD_VALUE;

	// Codec IDs for raw-formats may need to be figured out here.
	if (fCodec == NULL && fCodecID == AV_CODEC_ID_NONE) {
		fCodecID = raw_audio_codec_id_for(*inputFormat);
		if (fCodecID != AV_CODEC_ID_NONE)
			fCodec = avcodec_find_encoder(fCodecID);
	}
	if (fCodec == NULL) {
		TRACE("  encoder not found!\n");
		return B_NO_INIT;
	}

	fInputFormat = *inputFormat;
	fFramesWritten = 0;

	return _Setup();
}


status_t
AVCodecEncoder::GetEncodeParameters(encode_parameters* parameters) const
{
	TRACE("AVCodecEncoder::GetEncodeParameters(%p)\n", parameters);

// TODO: Implement maintaining an automatically calculated bit_rate versus
// a user specified (via SetEncodeParameters()) bit_rate. At this point, the
// fCodecContext->bit_rate may not yet have been specified (_Setup() was never
// called yet). So it cannot work like the code below, but in any case, it's
// showing how to convert between the values (albeit untested).
//	int avgBytesPerSecond = fCodecContext->bit_rate / 8;
//	int maxBytesPerSecond = (fCodecContext->bit_rate
//		+ fCodecContext->bit_rate_tolerance) / 8;
//
//	if (fInputFormat.type == B_MEDIA_RAW_AUDIO) {
//		fEncodeParameters.avg_field_size = (int32)(avgBytesPerSecond
//			/ fInputFormat.u.raw_audio.frame_rate);
//		fEncodeParameters.max_field_size = (int32)(maxBytesPerSecond
//			/ fInputFormat.u.raw_audio.frame_rate);
//	} else if (fInputFormat.type == B_MEDIA_RAW_VIDEO) {
//		fEncodeParameters.avg_field_size = (int32)(avgBytesPerSecond
//			/ fInputFormat.u.raw_video.field_rate);
//		fEncodeParameters.max_field_size = (int32)(maxBytesPerSecond
//			/ fInputFormat.u.raw_video.field_rate);
//	}

	parameters->quality = fEncodeParameters.quality;

	return B_OK;
}


status_t
AVCodecEncoder::SetEncodeParameters(encode_parameters* parameters)
{
	TRACE("AVCodecEncoder::SetEncodeParameters(%p)\n", parameters);

	if (fFramesWritten > 0)
		return B_NOT_SUPPORTED;

	fEncodeParameters.quality = parameters->quality;
	TRACE("  quality: %.5f\n", parameters->quality);
	if (fEncodeParameters.quality == 0.0f) {
		TRACE("  using default quality (1.0)\n");
		fEncodeParameters.quality = 1.0f;
	}

// TODO: Auto-bit_rate versus user supplied. See above.
//	int avgBytesPerSecond = 0;
//	int maxBytesPerSecond = 0;
//
//	if (fInputFormat.type == B_MEDIA_RAW_AUDIO) {
//		avgBytesPerSecond = (int)(parameters->avg_field_size
//			* fInputFormat.u.raw_audio.frame_rate);
//		maxBytesPerSecond = (int)(parameters->max_field_size
//			* fInputFormat.u.raw_audio.frame_rate);
//	} else if (fInputFormat.type == B_MEDIA_RAW_VIDEO) {
//		avgBytesPerSecond = (int)(parameters->avg_field_size
//			* fInputFormat.u.raw_video.field_rate);
//		maxBytesPerSecond = (int)(parameters->max_field_size
//			* fInputFormat.u.raw_video.field_rate);
//	}
//
//	if (maxBytesPerSecond < avgBytesPerSecond)
//		maxBytesPerSecond = avgBytesPerSecond;
//
//	// Reset these, so we can tell the difference between uninitialized
//	// and initialized...
//	if (avgBytesPerSecond > 0) {
//		fCodecContext->bit_rate = avgBytesPerSecond * 8;
//		fCodecContext->bit_rate_tolerance = (maxBytesPerSecond
//			- avgBytesPerSecond) * 8;
//		fBitRateControlledByUser = true;
//	}

	return _Setup();
}


status_t
AVCodecEncoder::Encode(const void* buffer, int64 frameCount,
	media_encode_info* info)
{
	TRACE("AVCodecEncoder::Encode(%p, %" B_PRId64 ", %p)\n", buffer, frameCount, info);

	if (!_OpenCodecIfNeeded())
		return B_NO_INIT;

	// A drained codec takes no more frames
	if (fFlushed)
		return B_NOT_ALLOWED;

	if (fInputFormat.type == B_MEDIA_RAW_AUDIO)
		return _EncodeAudio(buffer, frameCount, info);
	else if (fInputFormat.type == B_MEDIA_RAW_VIDEO)
		return _EncodeVideo(buffer, frameCount, info);
	else
		return B_NO_INIT;
}


status_t
AVCodecEncoder::Flush()
{
	TRACE("AVCodecEncoder::Flush()\n");

	// Video encoders are not drained yet: those in the encoder table do not
	// hold frames back as they are set up here.
	if (fFlushed || fInputFormat.type != B_MEDIA_RAW_AUDIO
		|| fCodecInitStatus != CODEC_INIT_DONE) {
		return B_OK;
	}
	fFlushed = true;

	media_encode_info info;

	// Encode the samples left in the FIFO, less than one codec frame, as a
	// last short frame. FFmpeg pads it for codecs that need full frames.
	if (fCodecContext->frame_size > 1) {
		size_t inputFrameSize = (fInputFormat.u.raw_audio.format
				& media_raw_audio_format::B_AUDIO_SIZE_MASK)
			* fInputFormat.u.raw_audio.channel_count;
#if LIBAVCODEC_VERSION_MAJOR >= 60
		size_t left = av_fifo_can_read(fAudioFifo);
#else
		size_t left = av_fifo_size(fAudioFifo);
#endif
		int64 frameCount = left / inputFrameSize;
		if (frameCount > 0) {
			size_t bufferSize = frameCount * inputFrameSize;
			uint8* buffer = new(std::nothrow) uint8[bufferSize];
			if (buffer == NULL)
				return B_NO_MEMORY;
#if LIBAVCODEC_VERSION_MAJOR >= 60
			av_fifo_read(fAudioFifo, buffer, bufferSize);
#else
			av_fifo_generic_read(fAudioFifo, buffer, bufferSize, NULL);
#endif
			status_t status = _EncodeAudio(buffer, bufferSize, frameCount,
				&info);
			delete[] buffer;
			if (status != B_OK)
				return status;
		}
	}

	// Drain the codec: write every packet it still holds.
	if (avcodec_send_frame(fCodecContext, NULL) < 0)
		return B_ERROR;

	AVPacket* packet = av_packet_alloc();
	if (packet == NULL)
		return B_NO_MEMORY;

	status_t status = B_OK;
	int result;
	while ((result = avcodec_receive_packet(fCodecContext, packet)) == 0) {
		if (packet->size == 0) {
			// FLAC ends with a packet that only carries side data (its
			// final STREAMINFO), timed at the end of the stream; the writer
			// takes no side data, and muxers like AVI refuse its time stamp.
			av_packet_unref(packet);
			continue;
		}
		info.start_time = packet->pts;
		info.flags = (packet->flags & AV_PKT_FLAG_KEY) != 0
			? B_MEDIA_KEY_FRAME : 0;
		status = WriteChunk(packet->data, packet->size, &info);
		av_packet_unref(packet);
		if (status != B_OK)
			break;
	}
	av_packet_free(&packet);

	if (status == B_OK && result != AVERROR_EOF)
		status = B_ERROR;
	return status;
}


// #pragma mark -


static int
get_channel_count(AVCodecContext* context)
{
#if LIBAVCODEC_VERSION_MAJOR >= 60
	return context->ch_layout.nb_channels;
#else
	return context->channels;
#endif
}


static void
set_channel_count(AVCodecContext* context, int count)
{
#if LIBAVCODEC_VERSION_MAJOR >= 60
	context->ch_layout.nb_channels = count;
#else
	context->channels = count;
#endif
}


//! Returns whether \a codec takes audio at \a sampleRate.
static bool
codec_takes_sample_rate(const AVCodec* codec, int sampleRate)
{
	const int* rates = NULL;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
	const void* configs = NULL;
	int count = 0;
	if (avcodec_get_supported_config(NULL, codec, AV_CODEC_CONFIG_SAMPLE_RATE,
			0, &configs, &count) >= 0) {
		rates = (const int*)configs;
	}
#else
	rates = codec->supported_samplerates;
#endif
	// Codecs that do not list their rates take any
	if (rates == NULL)
		return true;

	for (int i = 0; rates[i] != 0; i++) {
		if (rates[i] == sampleRate)
			return true;
	}
	return false;
}


status_t
AVCodecEncoder::_Setup()
{
	TRACE("AVCodecEncoder::_Setup\n");

	int rawBitRate;

	if (fCodecContext != NULL) {
		avcodec_close(fCodecContext);
		avcodec_free_context(&fCodecContext);
	}

	if (fSwsContext != NULL) {
		sws_freeContext(fSwsContext);
		fSwsContext = NULL;
	}
	swr_free(&fSwrContext);

	fCodecContext = avcodec_alloc_context3(fCodec);
	if (fCodecContext == NULL)
		return B_NO_INIT;
	// A new context, which has to be opened again
	fCodecInitStatus = CODEC_INIT_NEEDED;
	fFlushed = false;

	if (fInputFormat.type == B_MEDIA_RAW_VIDEO) {
		TRACE("  B_MEDIA_RAW_VIDEO\n");

		// Check input parameters
		AVPixelFormat pixFmt = colorspace_to_pixfmt(
			fInputFormat.u.raw_video.display.format);
		if (pixFmt == AV_PIX_FMT_NONE) {
			TRACE("Invalid input colorspace\n");
			return B_BAD_DATA;
		}

		// frame rate
		fCodecContext->time_base = (AVRational){1, (int)fInputFormat.u.raw_video.field_rate};
		fCodecContext->framerate = (AVRational){(int)fInputFormat.u.raw_video.field_rate, 1};
		
		// video size
		fCodecContext->width = fInputFormat.u.raw_video.display.line_width;
		fCodecContext->height = fInputFormat.u.raw_video.display.line_count;
		fCodecContext->gop_size = 12;

		// Let the encoders that can (MPEG-1/2/4, MJPEG, DV) split each frame
		// into slices encoded on all CPUs; FFmpeg's default is one thread.
		// Not frame threading: it holds frames back, and video encoders are
		// not drained at the end of the stream.
		system_info info;
		get_system_info(&info);
		fCodecContext->thread_count = info.cpu_count;
		fCodecContext->thread_type = FF_THREAD_SLICE;

		// TODO: Fix pixel format or setup conversion method...
		const enum AVPixelFormat* pixelFormats = NULL;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
		// AVCodec::pix_fmts is deprecated from FFmpeg 7.1
		int pixelFormatCount = 0;
		if (avcodec_get_supported_config(fCodecContext, fCodec,
				AV_CODEC_CONFIG_PIX_FORMAT, 0, (const void**)&pixelFormats,
				&pixelFormatCount) < 0 || pixelFormatCount == 0) {
			pixelFormats = NULL;
		}
#else
		pixelFormats = fCodec->pix_fmts;
#endif
		if (pixelFormats != NULL) {
			for (int i = 0; pixelFormats[i] != AV_PIX_FMT_NONE; i++) {
				// Use the last supported pixel format, which we hope is the
				// one with the best quality.
				fCodecContext->pix_fmt = pixelFormats[i];
			}
		}

		// TODO: Setup rate control:
//		fCodecContext->rate_emu = 0;
//		fCodecContext->rc_eq = NULL;
//		fCodecContext->rc_max_rate = 0;
//		fCodecContext->rc_min_rate = 0;
		// TODO: Try to calculate a good bit rate...
		rawBitRate = (int)(fCodecContext->width * fCodecContext->height * 2
			* fInputFormat.u.raw_video.field_rate) * 8;

		// Pixel aspect ratio
		fCodecContext->sample_aspect_ratio.num
			= fInputFormat.u.raw_video.pixel_width_aspect;
		fCodecContext->sample_aspect_ratio.den
			= fInputFormat.u.raw_video.pixel_height_aspect;
		if (fCodecContext->sample_aspect_ratio.num == 0
			|| fCodecContext->sample_aspect_ratio.den == 0) {
			av_reduce(&fCodecContext->sample_aspect_ratio.num,
				&fCodecContext->sample_aspect_ratio.den, fCodecContext->width,
				fCodecContext->height, 255);
		}

		// TODO: This should already happen in AcceptFormat()
		if (fInputFormat.u.raw_video.display.bytes_per_row == 0) {
			fInputFormat.u.raw_video.display.bytes_per_row
				= fCodecContext->width * 4;
		}

		fFrame->pts = 0;

		fSwsContext = sws_getContext(fCodecContext->width,
			fCodecContext->height, pixFmt,
			fCodecContext->width, fCodecContext->height,
			fCodecContext->pix_fmt, SWS_FAST_BILINEAR, NULL, NULL, NULL);

	} else if (fInputFormat.type == B_MEDIA_RAW_AUDIO) {
		TRACE("  B_MEDIA_RAW_AUDIO\n");
		// frame rate
		fCodecContext->sample_rate = (int)fInputFormat.u.raw_audio.frame_rate;
		// The samples are not resampled: refuse a rate the codec does not take
		// (libmp3lame goes up to 48 kHz) now, rather than when the codec is
		// opened at the first frame.
		if (fCodec != NULL
			&& !codec_takes_sample_rate(fCodec, fCodecContext->sample_rate)) {
			fprintf(stderr, "AVCodecEncoder: %s does not take audio at %d Hz\n",
				fCodec->name, fCodecContext->sample_rate);
			return B_MEDIA_BAD_FORMAT;
		}
		// channels
		set_channel_count(fCodecContext, fInputFormat.u.raw_audio.channel_count);
		// raw bitrate
		rawBitRate = fCodecContext->sample_rate * get_channel_count(fCodecContext)
			* (fInputFormat.u.raw_audio.format & media_raw_audio_format::B_AUDIO_SIZE_MASK) * 8;
		// sample format
		AVSampleFormat inputSampleFormat;
		switch (fInputFormat.u.raw_audio.format) {
			case media_raw_audio_format::B_AUDIO_FLOAT:
				inputSampleFormat = AV_SAMPLE_FMT_FLT;
				break;
			case media_raw_audio_format::B_AUDIO_DOUBLE:
				inputSampleFormat = AV_SAMPLE_FMT_DBL;
				break;
			case media_raw_audio_format::B_AUDIO_INT:
				inputSampleFormat = AV_SAMPLE_FMT_S32;
				break;
			case media_raw_audio_format::B_AUDIO_SHORT:
				inputSampleFormat = AV_SAMPLE_FMT_S16;
				break;
			case media_raw_audio_format::B_AUDIO_UCHAR:
				inputSampleFormat = AV_SAMPLE_FMT_U8;
				break;

			case media_raw_audio_format::B_AUDIO_CHAR:
			default:
				return B_MEDIA_BAD_FORMAT;
				break;
		}
		fCodecContext->sample_fmt = encoder_sample_format(fCodec,
			inputSampleFormat);
#if LIBAVCODEC_VERSION_MAJOR >= 60
		if (fInputFormat.u.raw_audio.channel_mask == 0) {
			// guess the channel mask...
			av_channel_layout_default(&fCodecContext->ch_layout,
				fInputFormat.u.raw_audio.channel_count);
		} else {
			// The bits match 1:1 for media_multi_channels and FFmpeg defines.
			av_channel_layout_from_mask(&fCodecContext->ch_layout,
				fInputFormat.u.raw_audio.channel_mask);
		}
#else
		if (fInputFormat.u.raw_audio.channel_mask == 0) {
			// guess the channel mask...
			switch (fInputFormat.u.raw_audio.channel_count) {
				default:
				case 2:
					fCodecContext->channel_layout = AV_CH_LAYOUT_STEREO;
					break;
				case 1:
					fCodecContext->channel_layout = AV_CH_LAYOUT_MONO;
					break;
				case 3:
					fCodecContext->channel_layout = AV_CH_LAYOUT_SURROUND;
					break;
				case 4:
					fCodecContext->channel_layout = AV_CH_LAYOUT_QUAD;
					break;
				case 5:
					fCodecContext->channel_layout = AV_CH_LAYOUT_5POINT0;
					break;
				case 6:
					fCodecContext->channel_layout = AV_CH_LAYOUT_5POINT1;
					break;
				case 8:
					fCodecContext->channel_layout = AV_CH_LAYOUT_7POINT1;
					break;
				case 10:
					fCodecContext->channel_layout = AV_CH_LAYOUT_7POINT1_WIDE;
					break;
			}
		} else {
			// The bits match 1:1 for media_multi_channels and FFmpeg defines.
			fCodecContext->channel_layout = fInputFormat.u.raw_audio.channel_mask;
		}
#endif

		if (fCodecContext->sample_fmt != inputSampleFormat) {
			// The codec does not take the samples as they come (AAC and
			// AC-3, for example, only take planar ones): convert them.
			if (swr_alloc_set_opts2(&fSwrContext, &fCodecContext->ch_layout,
					fCodecContext->sample_fmt, fCodecContext->sample_rate,
					&fCodecContext->ch_layout, inputSampleFormat,
					fCodecContext->sample_rate, 0, NULL) < 0
				|| swr_init(fSwrContext) < 0) {
				swr_free(&fSwrContext);
				return B_NO_INIT;
			}
		}
	} else {
		TRACE("  UNSUPPORTED MEDIA TYPE!\n");
		return B_NOT_SUPPORTED;
	}

	// TODO: Support letting the user overwrite this via
	// SetEncodeParameters(). See comments there...
	int wantedBitRate = (int)(rawBitRate / fBitRateScale * fEncodeParameters.quality);
	if (wantedBitRate == 0)
		wantedBitRate = (int)(rawBitRate / fBitRateScale);

	fCodecContext->bit_rate = wantedBitRate;

	if (fInputFormat.type == B_MEDIA_RAW_AUDIO) {
		// Some audio encoders support certain bitrates only. Use the
		// closest match to the wantedBitRate.
		const int kBitRates[] = {
			32000, 40000, 48000, 56000, 64000, 80000, 96000, 112000, 128000,
			160000, 192000, 224000, 256000, 320000, 384000, 448000, 512000,
			576000, 640000
		};
		int diff = wantedBitRate;
		for (unsigned int i = 0; i < sizeof(kBitRates) / sizeof(int); i++) {
			int currentDiff = abs(wantedBitRate - kBitRates[i]);
			if (currentDiff < diff) {
				fCodecContext->bit_rate = kBitRates[i];
				diff = currentDiff;
			} else
				break;
		}
	}

	TRACE("  rawBitRate: %d, wantedBitRate: %d (%.1f), context bitrate: %" PRId64 "\n",
		rawBitRate, wantedBitRate, fEncodeParameters.quality, fCodecContext->bit_rate);

	// Add some known fixes from the FFmpeg API example:
	if (fCodecContext->codec_id == AV_CODEC_ID_MPEG2VIDEO) {
		// Just for testing, we also add B frames */
		fCodecContext->max_b_frames = 2;
	} else if (fCodecContext->codec_id == AV_CODEC_ID_MPEG1VIDEO) {
		// Needed to avoid using macroblocks in which some coeffs overflow.
		// This does not happen with normal video, it just happens here as
		// the motion of the chroma plane does not match the luma plane.
		fCodecContext->mb_decision = 2;
	}

	// Open the codec now: some file formats store the codec's header data
	// (FLAC STREAMINFO, AAC AudioSpecificConfig, the Vorbis and Theora
	// headers) in their header, which the writer writes before the first
	// Encode(). A parameter change runs this again and passes the new data.
	// If the codec cannot be opened, Encode() fails, as before.
	if (_OpenCodecIfNeeded()) {
		if (fCodecContext->extradata_size > 0) {
			WriteTrackInfo(kCodecHeaderTrackInfo, fCodecContext->extradata,
				fCodecContext->extradata_size);
		}
		// Some file formats derive an audio stream's time base from it, and
		// it is not fixed for every codec (FLAC).
		if (fInputFormat.type == B_MEDIA_RAW_AUDIO
			&& fCodecContext->frame_size > 0) {
			WriteTrackInfo(kCodecFrameSizeTrackInfo,
				&fCodecContext->frame_size,
				sizeof(fCodecContext->frame_size));
		}
	}
	return B_OK;
}


bool
AVCodecEncoder::_OpenCodecIfNeeded()
{
	if (fCodecInitStatus == CODEC_INIT_DONE)
		return true;

	if (fCodecInitStatus == CODEC_INIT_FAILED)
		return false;

	fCodecContext->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;

	// Some codecs need this to be set before open. A codec context opened
	// before (the parameters changed) left its buffers in the frame; the
	// video frame counter (pts) set by _Setup() stays.
	int64_t pts = fFrame->pts;
	av_frame_unref(fFrame);
	fFrame->pts = pts;
	fFrame->format = fCodecContext->pix_fmt;
	fFrame->width = fCodecContext->width;
	fFrame->height = fCodecContext->height;
	av_frame_get_buffer(fFrame, 0);

	// Open the codec
	int result = avcodec_open2(fCodecContext, fCodec, NULL);
	if (result >= 0)
		fCodecInitStatus = CODEC_INIT_DONE;
	else
		fCodecInitStatus = CODEC_INIT_FAILED;

	TRACE("  avcodec_open(%p, %p): %d\n", fCodecContext, fCodec, result);

	return fCodecInitStatus == CODEC_INIT_DONE;

}


status_t
AVCodecEncoder::_EncodeAudio(const void* _buffer, int64 frameCount,
	media_encode_info* info)
{
	TRACE("AVCodecEncoder::_EncodeAudio(%p, %" B_PRId64 ", %p)\n", _buffer, frameCount, info);

	if (fChunkBuffer == NULL)
		return B_NO_MEMORY;

	status_t ret = B_OK;

	const uint8* buffer = reinterpret_cast<const uint8*>(_buffer);

	size_t inputSampleSize = fInputFormat.u.raw_audio.format
		& media_raw_audio_format::B_AUDIO_SIZE_MASK;
	size_t inputFrameSize = inputSampleSize
		* fInputFormat.u.raw_audio.channel_count;

	size_t bufferSize = frameCount * inputFrameSize;
	bufferSize = min_c(bufferSize, kDefaultChunkBufferSize);

	if (fCodecContext->frame_size > 1) {
		// Encoded audio. Things work differently from raw audio. We need
		// the fAudioFifo to pipe data.
#if LIBAVCODEC_VERSION_MAJOR >= 60
		av_fifo_write(fAudioFifo, const_cast<uint8*>(buffer), bufferSize);
#else
		if (av_fifo_realloc2(fAudioFifo, av_fifo_size(fAudioFifo) + bufferSize) < 0) {
			TRACE("  av_fifo_realloc2() failed\n");
			return B_NO_MEMORY;
		}
		av_fifo_generic_write(fAudioFifo, const_cast<uint8*>(buffer), bufferSize, NULL);
#endif

		size_t frameBytes = fCodecContext->frame_size * inputFrameSize;
		uint8* tempBuffer = new(std::nothrow) uint8[frameBytes];
		if (tempBuffer == NULL)
			return B_NO_MEMORY;

		// Encode as many chunks as can be read from the FIFO.
#if LIBAVCODEC_VERSION_MAJOR >= 60
		while (av_fifo_can_read(fAudioFifo) >= frameBytes) {
			av_fifo_read(fAudioFifo, tempBuffer, frameBytes);
#else
		while (av_fifo_size(fAudioFifo) >= (int32)frameBytes) {
			av_fifo_generic_read(fAudioFifo, tempBuffer, frameBytes, NULL);
#endif

			ret = _EncodeAudio(tempBuffer, frameBytes, fCodecContext->frame_size,
				info);
			if (ret != B_OK)
				break;
		}

		delete[] tempBuffer;
	} else {
		// Raw audio. The number of bytes returned from avcodec_encode_audio()
		// is always the same as the number of input bytes.
		return _EncodeAudio(buffer, bufferSize, frameCount,
			info);
	}

	return ret;
}


status_t
AVCodecEncoder::_EncodeAudio(const uint8* buffer, size_t bufferSize,
	int64 frameCount, media_encode_info* info)
{
	// Encode one audio chunk/frame.
	AVPacket* packet = av_packet_alloc();
	if (packet == NULL)
		return B_NO_MEMORY;

	// By leaving these NULL, we let the encoder allocate memory as it needs.
	// This way we don't risk iving a too small buffer.
	packet->data = NULL;
	packet->size = 0;

	int gotPacket = 0;
	int result;
	if (buffer != NULL) {
		av_frame_unref(fFrame);

		// av_frame_unref() also cleared the sample format and the channel
		// layout. The frame does not own the samples, so
		// avcodec_send_frame() copies them, and it needs both to allocate
		// the copy: without them every frame failed with EINVAL.
		fFrame->format = fCodecContext->sample_fmt;
		fFrame->sample_rate = fCodecContext->sample_rate;
#if LIBAVCODEC_VERSION_MAJOR >= 60
		if (av_channel_layout_copy(&fFrame->ch_layout,
				&fCodecContext->ch_layout) < 0) {
			av_packet_free(&packet);
			return B_NO_MEMORY;
		}
#else
		fFrame->channel_layout = fCodecContext->channel_layout;
		fFrame->channels = fCodecContext->channels;
#endif
		fFrame->nb_samples = frameCount;

		int count;
		if (fSwrContext != NULL) {
			// Convert the samples into a buffer of the frame's own.
			count = av_frame_get_buffer(fFrame, 0);
			if (count == 0) {
				count = swr_convert(fSwrContext, fFrame->extended_data,
					frameCount, &buffer, frameCount);
				if (count != frameCount)
					count = -1;
			}
		} else {
			count = avcodec_fill_audio_frame(fFrame,
				get_channel_count(fCodecContext), fCodecContext->sample_fmt,
				(const uint8_t*)buffer, bufferSize, 1);
		}

		if (count < 0) {
			TRACE("  avcodec_encode_audio() failed filling data: %d\n", count);
			av_packet_free(&packet);
			return B_ERROR;
		}

		/* Set the presentation time of the frame */
		fFrame->pts = (bigtime_t)(fFramesWritten * 1000000LL
			/ fInputFormat.u.raw_audio.frame_rate);
		fFramesWritten += fFrame->nb_samples;

		result = avcodec_send_frame(fCodecContext, fFrame);
		gotPacket = avcodec_receive_packet(fCodecContext, packet) == 0;
	} else {
		// If called with NULL, ask the encoder to flush any buffers it may
		// have pending.
		result = avcodec_receive_packet(fCodecContext, packet);
		gotPacket = (result == 0);
	}

	if (buffer && fFrame->extended_data != fFrame->data)
		av_freep(&fFrame->extended_data);

	if (result != 0) {
		TRACE("  avcodec_encode_audio() failed: %d\n", result);
		av_packet_free(&packet);
		return B_ERROR;
	}

	if (gotPacket) {
		// Setup media_encode_info, most important is the time stamp.
		info->start_time = packet->pts;

		if (packet->flags & AV_PKT_FLAG_KEY)
			info->flags = B_MEDIA_KEY_FRAME;
		else
			info->flags = 0;

		// We got a packet out of the encoder, write it to the output stream
		status_t status = WriteChunk(packet->data, packet->size, info);
		if (status != B_OK) {
			TRACE("  error writing chunk: %s\n", strerror(status));
			av_packet_free(&packet);
			return status;
		}
	}

	av_packet_free(&packet);
	return B_OK;
}


status_t
AVCodecEncoder::_EncodeVideo(const void* buffer, int64 frameCount,
	media_encode_info* info)
{
	TRACE_IO("AVCodecEncoder::_EncodeVideo(%p, %lld, %p)\n", buffer, frameCount,
		info);

	if (fChunkBuffer == NULL)
		return B_NO_MEMORY;

	AVPacket* pkt = av_packet_alloc();
	if (pkt == NULL)
		return B_NO_MEMORY;

	status_t encodeStatus = B_OK;
	while (frameCount > 0) {
		int bpr = fInputFormat.u.raw_video.display.bytes_per_row;
		size_t bufferSize = fInputFormat.u.raw_video.display.line_count * bpr;

		// Run the pixel format conversion
		const uint8_t* buf8 = (const uint8_t*)buffer;
		sws_scale(fSwsContext, &buf8, &bpr, 0,
			fInputFormat.u.raw_video.display.line_count, fFrame->data,
			fFrame->linesize);

		encodeStatus = _EncodeVideoFrame(fFrame, pkt, info);
		if (encodeStatus != B_OK)
			break;

		// Skip to the next frame (but usually, there is only one to encode
		// for video).
		frameCount--;
		fFramesWritten++;
		buffer = (const void*)((const uint8*)buffer + bufferSize);
	}

	// TODO: we should pass a NULL AVFrame and enter "draining" mode, then flush buffers
	// when we have finished and there is no more data. We cannot do that here, though, since
	// 1. It's not efficient
	// 2. It's incorrect, since many codecs need the "next" frame to be able to do optimization.
	// if we drain the codec, they cannot work with the "next" frame.
	//_EncodeVideoFrame(NULL, pkt, info);
	//avcodec_flush_buffers(fCodecContext);
	av_packet_free(&pkt);
	return encodeStatus;
}


status_t
AVCodecEncoder::_EncodeVideoFrame(AVFrame* frame, AVPacket* pkt, media_encode_info* info)
{
	// Encode one video chunk/frame.
	int result = avcodec_send_frame(fCodecContext, frame);
	if (result < 0) {
		TRACE("  avcodec_send_frame() failed: %d\n", result);
		return B_ERROR;
	}

	// Increase the frame pts as in the ffmpeg sample code
	if (frame != NULL)
		frame->pts++;
	
	status_t status = B_OK;
	while (result == 0) {
		result = avcodec_receive_packet(fCodecContext, pkt);
		if (result == 0) {
			TRACE("  avcodec_receive_packet: received one packet\n");
			// Maybe we need to use this PTS to calculate start_time:
			if (pkt->pts != AV_NOPTS_VALUE) {
				TRACE("  codec frame PTS: %" B_PRId64 " (codec time_base: %d/%d)\n",
					pkt->pts, fCodecContext->time_base.num,
					fCodecContext->time_base.den);
			} else {
				TRACE("  codec frame PTS: N/A (codec time_base: %d/%d)\n",
					fCodecContext->time_base.num, fCodecContext->time_base.den);
			}
	
			// Setup media_encode_info, most important is the time stamp.
			info->start_time = (bigtime_t)(fFramesWritten * 1000000LL
				/ fInputFormat.u.raw_video.field_rate);
	
			info->flags = 0;
			if (pkt->flags & AV_PKT_FLAG_KEY)
				info->flags |= B_MEDIA_KEY_FRAME;
	
			// Write the chunk
			status = WriteChunk(pkt->data, pkt->size, info);
			if (status != B_OK) {
				TRACE("  error writing chunk: %s\n", strerror(status));
				break;
			}
		}	
		av_packet_unref(pkt);
	}

	TRACE("   _EncodeVideoFrame(): returning...\n");

	if (status != B_OK)
		return status;

	// decoder wants more input
	if (result == AVERROR(EAGAIN))
		return B_OK;

	return B_ERROR;
}

