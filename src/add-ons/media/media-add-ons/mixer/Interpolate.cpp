/*
 * Copyright 2010-2014 Haiku, inc.
 * Distributed under the terms of the MIT Licence.
 *
 * Author: Adrien Destugues <pulkomandy@pulkomandy.tk>
 */


#include "Interpolate.h"

#include <cmath>

#include <MediaDefs.h>

#include "MixerDebug.h"


/*! Resampling class doing linear interpolation.
*/


template<typename inType, typename outType, int gnum, int gden,
	int inMiddle, int outMiddle, int32 min, int32 max> static void
kernel(Resampler* object, const void *_src, int32 srcSampleOffset,
	int32 srcSampleCount, void *_dest, int32 destSampleOffset,
	int32 destSampleCount, float _gain)
{
	const char * src = (const char *)_src;
	char * dest = (char *)_dest;
	int32 count = destSampleCount;
	float gain = _gain * gnum / gden;

	if (srcSampleCount == destSampleCount) {
		// optimized case for no resampling
		while (count--) {
			float tmp = ((*(const inType*)src) - inMiddle) * gain + outMiddle;
			if (tmp <= min)
				*(outType *)dest = min;
			else if (tmp >= max)
				*(outType *)dest = max;
			else
				*(outType *)dest = (outType)tmp;
			src += srcSampleOffset;
			dest += destSampleOffset;
		}
		return;
	}

	// This used to advance a float position by srcSampleCount /
	// destSampleCount per output sample and rely on it reaching exactly
	// srcSampleCount at the end. Rounding often left it one source sample
	// short, so the next call started a sample out of step: a click. The
	// mixer splits every incoming buffer where it wraps its ring, and with the
	// arbitrary counts of the pieces 874 of 1915 calls ended short (44.1 to 96
	// kHz, simulated in float32); a loopback of a 44.1 kHz sine on the FA-101
	// at 96 kHz had ~10 clicks a second (2026-11-06). Now each output sample's
	// source position is computed from its index, so a call always consumes
	// exactly srcSampleCount samples, and the last one carries over.
	//
	// Output k is at source position p = k * srcSampleCount /
	// destSampleCount, between the sample before src[j] (fOldSample for j = 0)
	// and src[j], j = floor(p): the old kernel's timing, one sample late.
	const float oldSample = ((Interpolate*)object)->fOldSample;
	const double step = double(srcSampleCount) / double(destSampleCount);

	#define SAMPLE(index) (*(const inType*)(src + (index) * srcSampleOffset))

	for (int32 k = 0; k < count; k++) {
		float before = oldSample;
		float current = oldSample;
		float fraction = 0.0f;
		if (srcSampleCount > 0) {
			// MixerInput can split off a piece with no source samples at
			// all (in_frames1 = 0); it holds the last sample.
			double position = k * step;
			int32 j = (int32)position;
			if (j >= srcSampleCount)
				j = srcSampleCount - 1;
			fraction = float(position - j);
			before = j == 0 ? oldSample : (float)SAMPLE(j - 1);
			current = (float)SAMPLE(j);
		}

		float tmp = (gain * (before + (current - before) * fraction - inMiddle)
			+ outMiddle);
		if (tmp <= min)
			*(outType *)dest = min;
		else if (tmp >= max)
			*(outType *)dest = max;
		else
			*(outType *)dest = (outType)tmp;

		dest += destSampleOffset;
	}

	if (srcSampleCount > 0)
		((Interpolate*)object)->fOldSample = (float)SAMPLE(srcSampleCount - 1);

	#undef SAMPLE
}


Interpolate::Interpolate(uint32 src_format, uint32 dst_format)
	:
	Resampler(),
	fOldSample(0)
{
	if (src_format == media_raw_audio_format::B_AUDIO_UCHAR)
		fOldSample = 128;

	if (dst_format == media_raw_audio_format::B_AUDIO_FLOAT) {
		switch (src_format) {
			case media_raw_audio_format::B_AUDIO_FLOAT:
				fFunc = &kernel<float, float, 1, 1, 0, 0, -1, 1>;
				return;
			case media_raw_audio_format::B_AUDIO_INT:
				fFunc = &kernel<int32, float, 1, INT32_MAX, 0, 0, -1, 1>;
				return;
			case media_raw_audio_format::B_AUDIO_SHORT:
				fFunc = &kernel<int16, float, 1, INT16_MAX, 0, 0, -1, 1>;
				return;
			case media_raw_audio_format::B_AUDIO_CHAR:
				fFunc = &kernel<int8, float, 1, INT8_MAX, 0, 0, -1, 1>;
				return;
			case media_raw_audio_format::B_AUDIO_UCHAR:
				fFunc = &kernel<uint8, float, 2, UINT8_MAX, 128, 0, -1, 1>;
				return;
			default:
				ERROR("Resampler::Resampler: unknown source format 0x%x\n",
					src_format);
				return;
		}
	}

	if (src_format == media_raw_audio_format::B_AUDIO_FLOAT) {
		switch (dst_format) {
			// float=>float already handled above
			case media_raw_audio_format::B_AUDIO_INT:
				fFunc = &kernel<float, int32, INT32_MAX, 1, 0, 0,
					INT32_MIN, INT32_MAX>;
				return;
			case media_raw_audio_format::B_AUDIO_SHORT:
				fFunc = &kernel<float, int16, INT16_MAX, 1, 0, 0,
					INT16_MIN, INT16_MAX>;
				return;
			case media_raw_audio_format::B_AUDIO_CHAR:
				fFunc = &kernel<float, int8, INT8_MAX, 1, 0, 0,
					INT8_MIN, INT8_MAX>;
				return;
			case media_raw_audio_format::B_AUDIO_UCHAR:
				fFunc = &kernel<float, uint8, UINT8_MAX, 2, 0, 128,
					0, UINT8_MAX>;
				return;
			default:
				ERROR("Resampler::Resampler: unknown destination format 0x%x\n",
					dst_format);
				return;
		}
	}

	ERROR("Resampler::Resampler: source or destination format must be "
		"B_AUDIO_FLOAT\n");
}


