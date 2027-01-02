/*
 * Copyright 2003-2016 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Marcus Overhagen
 * 	Dario Casalinuovo
 */


#include "MixerCore.h"

#include <string.h>

#include <Buffer.h>
#include <BufferGroup.h>
#include <BufferProducer.h>
#include <MediaNode.h>
#include <RealtimeAlloc.h>
#include <StopWatch.h>
#include <TimeSource.h>

#include "AudioMixer.h"
#include "Interpolate.h"
#include "MixerInput.h"
#include "MixerOutput.h"
#include "MixerUtils.h"
#include "Resampler.h"
#include "RtList.h"


#define DOUBLE_RATE_MIXING 	0

#if DEBUG > 1
#	define ASSERT_LOCKED()	if (fLocker->IsLocked()) {} \
	else debugger("core not locked, meltdown occurred")
#else
#	define ASSERT_LOCKED()	((void)0)
#endif

/*!	Mixer channels are identified by a type number, each type number corresponds
	to the one of the channel masks of enum media_multi_channels.

	The mixer buffer uses either the same frame rate and same count of frames as
	the output buffer, or the double frame rate and frame count.

	All mixer input ring buffers must be an exact multiple of the mixer buffer
	size, so that we do not get any buffer wrap around during reading from the
	input buffers.
	The mixer input is told by constructor (or after a format change by
	SetMixBufferFormat() of the current mixer buffer propertys, and must
	allocate a buffer that is an exact multiple,
*/


struct chan_info {
	const char 	*base;
	uint32		sample_offset;
	float		gain;
};


MixerCore::MixerCore(AudioMixer *node)
	:
	fLocker(new BLocker("mixer core lock")),
	fInputs(new BList),
	fOutputs(new BList),
	fOutput(0),
	fNextInputID(1),
	fNextOutputID(1),
	fRunning(false),
	fStarted(false),
	fMixBufferFrameRate(0),
	fMixBufferFrameCount(0),
	fDoubleRateMixing(DOUBLE_RATE_MIXING),
	fDownstreamLatency(1),
	fSettings(new MixerSettings),
	fNode(node),
	fTimeSource(0),
	fMixThread(-1),
	fMixThreadWaitSem(-1),
	fOutputGain(1.0)
{
}


MixerCore::~MixerCore()
{
	delete fSettings;

	delete fLocker;
	delete fInputs;

	for (int32 i = fOutputs->CountItems() - 1; i >= 0; i--)
		delete (MixerOutput*)fOutputs->ItemAtFast(i);
	delete fOutputs;

	ASSERT(fMixThreadWaitSem == -1);
	ASSERT(fMixThread == -1);

	if (fTimeSource)
		fTimeSource->Release();
}


MixerSettings *
MixerCore::Settings()
{
	return fSettings;
}


void
MixerCore::UpdateResamplingAlgorithm()
{
	ASSERT_LOCKED();

	for (int32 i = fOutputs->CountItems() - 1; i >= 0; i--)
		((MixerOutput*)fOutputs->ItemAtFast(i))->UpdateResamplers();

	for (int32 i = fInputs->CountItems() - 1; i >= 0; i--) {
		MixerInput* input
			= reinterpret_cast<MixerInput*>(fInputs->ItemAtFast(i));
		input->UpdateResamplingAlgorithm();
	}
}


void
MixerCore::SetOutputAttenuation(float gain)
{
	ASSERT_LOCKED();
	fOutputGain = gain;
}


MixerInput*
MixerCore::AddInput(const media_input& input)
{
	ASSERT_LOCKED();
	MixerInput* in = new MixerInput(this, input, fMixBufferFrameRate,
		fMixBufferFrameCount);
	fInputs->AddItem(in);
	return in;
}


MixerOutput*
MixerCore::AddOutput(const media_output& output)
{
	ASSERT_LOCKED();
	MixerOutput* out = new MixerOutput(this, output);

	if (fOutput != NULL) {
		fOutputs->AddItem(out);
		out->UpdateResamplers();
		out->SetMixBufferFrameCount(fMixBufferFrameCount);
		return out;
	}

	// The first output comes first in the list, so that it is the first
	// connected output the node reports.
	fOutputs->AddItem(out, 0);
	fOutput = out;
	// the output format might have been adjusted inside MixerOutput
	_ApplyOutputFormat();

	// it is disabled until connected, so the mix thread does not start yet
	ASSERT(!fRunning);
	return out;
}


bool
MixerCore::RemoveInput(int32 inputID)
{
	ASSERT_LOCKED();
	MixerInput *input;
	for (int i = 0; (input = Input(i)) != 0; i++) {
		if (input->ID() == inputID) {
			fInputs->RemoveItem(i);
			delete input;
			return true;
		}
	}
	return false;
}


bool
MixerCore::RemoveOutput(const media_source& source)
{
	ASSERT_LOCKED();
	MixerOutput* output = FindOutput(source);
	if (output == NULL)
		return false;

	if (output == fOutput) {
		// The other outputs follow this one's timing, so they stay silent
		// until another first output connects. While others are connected,
		// the node detaches the first output instead (DetachFirstOutput()).
		if (fRunning)
			_StopMixThread();
		fOutput = NULL;
	}

	fOutputs->RemoveItem(output);
	delete output;
	return true;
}


void
MixerCore::DetachFirstOutput()
{
	ASSERT_LOCKED();
	ASSERT(fOutput != NULL);

	// With no buffer group, _CanMixTo() leaves it out of every cycle; the
	// caller deletes the group.
	fOutput->MediaOutput().destination = media_destination::null;
	fOutput->SetBufferGroup(NULL);
}


bool
MixerCore::FirstOutputDetached()
{
	ASSERT_LOCKED();
	return fOutput != NULL
		&& fOutput->MediaOutput().destination == media_destination::null;
}


void
MixerCore::ReplaceFirstOutput(MixerOutput* output)
{
	ASSERT_LOCKED();
	ASSERT(FirstOutputDetached());
	ASSERT(output != fOutput);

	if (fRunning)
		_StopMixThread();

	// The master gain and mute stay as they were, so the level the user set
	// does not jump when the new first output has another channel count.
	MixerOutput* old = fOutput;
	int oldCount = old->GetOutputChannelCount();
	int count = output->GetOutputChannelCount();
	float mean = 0;
	for (int i = 0; i < oldCount; i++)
		mean += old->GetOutputChannelGain(i);
	if (oldCount > 0)
		mean /= oldCount;
	for (int i = 0; i < count; i++) {
		output->SetOutputChannelGain(i,
			count == oldCount ? old->GetOutputChannelGain(i) : mean);
	}
	output->SetMuted(old->IsMuted());

	fOutputs->RemoveItem(old);
	delete old;
	fOutputs->RemoveItem(output);
	fOutputs->AddItem(output, 0);
	fOutput = output;
	_ApplyOutputFormat();

	// the mix thread starts again with EnableOutput()
}


int32
MixerCore::CreateInputID()
{
	ASSERT_LOCKED();
	return fNextInputID++;
}


int32
MixerCore::CreateOutputID()
{
	ASSERT_LOCKED();
	return fNextOutputID++;
}


MixerInput *
MixerCore::Input(int i)
{
	ASSERT_LOCKED();
	return (MixerInput *)fInputs->ItemAt(i);
}


MixerOutput *
MixerCore::Output()
{
	ASSERT_LOCKED();
	return fOutput;
}


int32
MixerCore::CountOutputs()
{
	ASSERT_LOCKED();
	return fOutputs->CountItems();
}


MixerOutput*
MixerCore::OutputAt(int32 index)
{
	ASSERT_LOCKED();
	return (MixerOutput*)fOutputs->ItemAt(index);
}


MixerOutput*
MixerCore::FindOutput(const media_source& source)
{
	ASSERT_LOCKED();
	for (int32 i = 0; MixerOutput* output = OutputAt(i); i++) {
		if (output->MediaOutput().source == source)
			return output;
	}
	return NULL;
}


void
MixerCore::BufferReceived(BBuffer *buffer, bigtime_t lateness)
{
	ASSERT_LOCKED();
	if (!fRunning)
		return;

	MixerInput *input;
	int32 id = buffer->Header()->destination;
	for (int i = 0; (input = Input(i)) != 0; i++) {
		if (input->ID() == id) {
			input->BufferReceived(buffer);
			return;
		}
	}
	ERROR("MixerCore::BufferReceived: received buffer for unknown id %ld\n",
		id);
}


void
MixerCore::InputFormatChanged(int32 inputID,
	const media_multi_audio_format &format)
{
	ASSERT_LOCKED();
	ERROR("MixerCore::InputFormatChanged not handled\n");
}


void
MixerCore::OutputFormatChanged(const media_multi_audio_format &format)
{
	ASSERT_LOCKED();

	if (fRunning)
		_StopMixThread();

	fOutput->ChangeFormat(format);
	_ApplyOutputFormat();

	if (fStarted && fOutput->IsEnabled())
		_StartMixThread();
}


void
MixerCore::SetTimingInfo(BTimeSource *ts, bigtime_t downstream_latency)
{
	ASSERT_LOCKED();

	if (fTimeSource != ts) {
		if (fTimeSource != NULL)
			fTimeSource->Release();
		if (ts != NULL)
			fTimeSource = dynamic_cast<BTimeSource *>(ts->Acquire());
		else
			fTimeSource = NULL;
	}

	fDownstreamLatency = downstream_latency;

	TRACE("MixerCore::SetTimingInfo, now = %lld, downstream latency %lld\n",
		ts != NULL ? fTimeSource->Now() : 0, fDownstreamLatency);
}


void
MixerCore::EnableOutput(MixerOutput* output, bool enabled)
{
	ASSERT_LOCKED();
	TRACE("MixerCore::EnableOutput %d\n", enabled);
	output->SetEnabled(enabled);

	// only the first output starts and stops the mix thread
	if (output != fOutput)
		return;

	if (fRunning && !enabled)
		_StopMixThread();

	if (!fRunning && fStarted && enabled)
		_StartMixThread();
}


uint32
MixerCore::OutputChannelCount()
{
	return (fOutput) ? fOutput->GetOutputChannelCount() : 0;
}


bool
MixerCore::Start()
{
	ASSERT_LOCKED();
	TRACE("MixerCore::Start\n");
	if (fStarted)
		return false;

	fStarted = true;

	ASSERT(!fRunning);

	// only start the mix thread if we have an output
	if (fOutput != NULL && fOutput->IsEnabled())
		_StartMixThread();

	return true;
}


bool
MixerCore::Stop()
{
	ASSERT_LOCKED();
	TRACE("MixerCore::Stop\n");
	if (!fStarted)
		return false;

	if (fRunning)
		_StopMixThread();

	fStarted = false;
	return true;
}


/*static*/ bigtime_t
MixerCore::MixAheadTime(const media_multi_audio_format& format)
{
	return max((bigtime_t)3600, bigtime_t(0.4 * buffer_duration(format)));
}


void
MixerCore::_StartMixThread()
{
	ASSERT(fOutput != NULL);
	ASSERT(fOutput->IsEnabled());
	ASSERT(!fRunning);

	fRunning = true;
	fMixThreadWaitSem = create_sem(0, "mix thread wait");
	fMixThread = spawn_thread(_MixThreadEntry, "Yeah baby, very shagadelic",
		120, this);
	resume_thread(fMixThread);
}


void
MixerCore::_StopMixThread()
{
	ASSERT(fRunning);
	ASSERT(fMixThread > 0);
	ASSERT(fMixThreadWaitSem > 0);

	fRunning = false;
	status_t unused;
	delete_sem(fMixThreadWaitSem);
	wait_for_thread(fMixThread, &unused);

	fMixThread = -1;
	fMixThreadWaitSem = -1;
}


// #pragma mark - private


void
MixerCore::_ApplyOutputFormat()
{
	ASSERT_LOCKED();

	const media_multi_audio_format& format
		= fOutput->MediaOutput().format.u.raw_audio;

	fMixBufferFrameRate = (int32)(0.5 + format.frame_rate);
	fMixBufferFrameCount = frames_per_buffer(format);
	if (fDoubleRateMixing) {
		fMixBufferFrameRate *= 2;
		fMixBufferFrameCount *= 2;
	}

	// Every output mixes at the first output's rate and buffer length
	for (int32 i = 0; MixerOutput* output = OutputAt(i); i++) {
		output->UpdateResamplers();
		output->SetMixBufferFrameCount(fMixBufferFrameCount);
	}

	TRACE("MixerCore::OutputFormatChanged:\n");
	TRACE("  fMixBufferFrameRate %ld\n", fMixBufferFrameRate);
	TRACE("  fMixBufferFrameCount %ld\n", fMixBufferFrameCount);

	MixerInput *input;
	for (int i = 0; (input = Input(i)); i++)
		input->SetMixBufferFormat(fMixBufferFrameRate, fMixBufferFrameCount);
}


/*!	An output other than the first only receives the mix while it is enabled,
	runs on the first output's time source, and has its frame rate and buffer
	length, since all outputs are mixed and sent in the same cycle.
*/
bool
MixerCore::_CanMixTo(MixerOutput* output)
{
	if (output->BufferGroup() == NULL)
		return false;
	if (output == fOutput)
		return true;

	const media_multi_audio_format& first
		= fOutput->MediaOutput().format.u.raw_audio;
	const media_multi_audio_format& format
		= output->MediaOutput().format.u.raw_audio;
	return output->IsEnabled() && output->SharesClock()
		&& format.frame_rate == first.frame_rate
		&& frames_per_buffer(format) == frames_per_buffer(first);
}


/*!	The master gain of the first output applies to every output, on top of
	each other output's own gain: channel by channel when both have as many
	channels, otherwise as the mean of the master channels.
*/
float
MixerCore::_OutputChannelGain(MixerOutput* output, int channel)
{
	float gain = output->GetOutputChannelGain(channel);
	if (output == fOutput)
		return gain;

	int masterCount = fOutput->GetOutputChannelCount();
	if (masterCount == output->GetOutputChannelCount())
		return gain * fOutput->GetOutputChannelGain(channel);

	float master = 0;
	for (int i = 0; i < masterCount; i++)
		master += fOutput->GetOutputChannelGain(i);
	return masterCount > 0 ? gain * master / masterCount : gain;
}


void
MixerCore::_MixOutput(MixerOutput* output, RtList<chan_info>* inputChanInfos,
	bool silent, bigtime_t eventTime, bigtime_t bufferRequestTimeout,
	uint64 bufferIndex)
{
	const media_multi_audio_format& format
		= output->MediaOutput().format.u.raw_audio;
	int channelCount = output->GetOutputChannelCount();
	float* mixBuffer = output->MixBuffer();

	// Request the buffer first, so that no time goes into mixing for an
	// output that has none free.
	BBuffer* buffer = output->BufferGroup()->RequestBuffer(format.buffer_size,
		bufferRequestTimeout);
	if (buffer == NULL) {
		ERROR("MixerCore: RequestBuffer failed for buffer %lld\n",
			bufferIndex);
		return;
	}

	if (!silent) {
		// mix all data from all inputs into the mix buffer
		memset(mixBuffer, 0,
			channelCount * fMixBufferFrameCount * sizeof(float));
		for (int channel = 0; channel < channelCount; channel++) {
			int sourceCount = output->GetOutputChannelSourceCount(channel);
			for (int i = 0; i < sourceCount; i++) {
				int type;
				float sourceGain;
				output->GetOutputChannelSourceInfoAt(channel, i, &type,
					&sourceGain);
				if (type < 0 || type >= MAX_CHANNEL_TYPES)
					continue;
				int count = inputChanInfos[type].CountItems();
				for (int j = 0; j < count; j++) {
					chan_info* info = inputChanInfos[type].ItemAt(j);
					PRINT(5, "_MixThread:   base %p, sample-offset %2d, "
						"gain %.3f\n", info->base, info->sample_offset,
						info->gain * sourceGain);
					// This looks slightly ugly, but the current GCC will
					// generate the fastest code this way.
					// fMixBufferFrameCount is always > 0.
					uint32 dstSampleOffset = channelCount * sizeof(float);
					uint32 srcSampleOffset = info->sample_offset;
					char* dst = (char*)&mixBuffer[channel];
					char* src = (char*)info->base;
					float gain = info->gain * sourceGain;
					int k = fMixBufferFrameCount;
					do {
						*(float*)dst += *(const float*)src * gain;
						dst += dstSampleOffset;
						src += srcSampleOffset;
					} while (--k);
				}
			}
		}
	}

	if (silent) {
		int middle = 0;
		if (format.format == media_raw_audio_format::B_AUDIO_UCHAR)
			middle = 128;
		memset(buffer->Data(), middle, format.buffer_size);
	} else {
		// copy data from mix buffer into output buffer
		for (int i = 0; i < channelCount; i++) {
			output->ChannelResampler(i)->Resample(
				reinterpret_cast<char*>(mixBuffer) + i * sizeof(float),
				channelCount * sizeof(float), fMixBufferFrameCount,
				reinterpret_cast<char*>(buffer->Data())
					+ (i * bytes_per_sample(format)),
				bytes_per_frame(format), frames_per_buffer(format),
				fOutputGain * _OutputChannelGain(output, i));
		}
		PRINT(4, "send buffer, inframes %ld, outframes %ld\n",
			fMixBufferFrameCount, frames_per_buffer(format));
	}

	// fill in the buffer header
	media_header* hdr = buffer->Header();
	hdr->type = B_MEDIA_RAW_AUDIO;
	hdr->size_used = format.buffer_size;
	hdr->time_source = fTimeSource->ID();
	hdr->start_time = eventTime;

	// swap byte order if necessary
	if (!silent)
		output->AdjustByteOrder(buffer);

	// send the buffer
	if (fNode->SendBuffer(buffer, output) != B_OK) {
		ERROR("MixerCore: SendBuffer failed for buffer %lld\n", bufferIndex);
		buffer->Recycle();
	}
}


int32
MixerCore::_MixThreadEntry(void* arg)
{
	static_cast<MixerCore*>(arg)->_MixThread();
	return 0;
}


void
MixerCore::_MixThread()
{
	if (!Lock())
		return;
	{
		// Delay starting the mixer until we have a valid time source.
		bigtime_t performanceTime, realTime;
		float drift;
		while (fTimeSource->GetTime(&performanceTime, &realTime, &drift) != B_OK
				|| performanceTime <= 0 || realTime <= 0
				|| (realTime + 1 * 1000 * 1000) <= system_time()) {
			TRACE("MixerCore: delaying _MixThread start, timesource is at %" B_PRIdBIGTIME "\n",
				performanceTime);
			Unlock();
			snooze(5000);
			while (!LockWithTimeout(10000)) {
				if (!fRunning)
					return;
			}
		}
	}
	Unlock();

	const bigtime_t start = fTimeSource->Now();

	bigtime_t eventLatency = MixAheadTime(
		fOutput->MediaOutput().format.u.raw_audio);

	// TODO: when the format changes while running, everything is wrong!
	bigtime_t bufferRequestTimeout = buffer_duration(
		fOutput->MediaOutput().format.u.raw_audio) / 2;

	TRACE("MixerCore: starting _MixThread at %lld with latency %lld and "
		"downstream latency %lld, bufferRequestTimeout %lld\n", start,
		eventLatency, fDownstreamLatency, bufferRequestTimeout);

	// We must read from the input buffer at a position (pos) that is always
	// a multiple of fMixBufferFrameCount.
	int64 temp = frames_for_duration(fMixBufferFrameRate, start);
	const int64 frameBase = ((temp / fMixBufferFrameCount) + 1)
		* fMixBufferFrameCount;
	const bigtime_t timeBase = duration_for_frames(fMixBufferFrameRate, frameBase);

	TRACE("MixerCore: starting _MixThread, start %lld, timeBase %lld, "
		"frameBase %lld\n", start, timeBase, frameBase);

	ASSERT(fMixBufferFrameCount > 0);

	typedef RtList<chan_info> chan_info_list;
	chan_info_list inputChanInfos[MAX_CHANNEL_TYPES];

	int64 framePos = 0;
	uint64 bufferIndex = 0;
	bigtime_t eventTime = 0, nextRun = B_INFINITE_TIMEOUT;
	while (fRunning) {
		if (nextRun == B_INFINITE_TIMEOUT) {
			eventTime = timeBase + bigtime_t((1000000LL * framePos)
				/ fMixBufferFrameRate);
			nextRun = fTimeSource->RealTimeFor(eventTime, 0)
				- eventLatency - fDownstreamLatency;
		}

		status_t status = acquire_sem_etc(fMixThreadWaitSem, 1,
			B_ABSOLUTE_TIMEOUT, nextRun);
		if (status != B_TIMED_OUT) {
			if (status == B_OK || status == B_INTERRUPTED)
				continue;
			return;
		}
		nextRun = B_INFINITE_TIMEOUT;

		if (!LockWithTimeout(10000)) {
			ERROR("MixerCore: LockWithTimeout failed\n");
			continue;
		}

		// With no inputs, or the master output muted, there is nothing to
		// mix; every output just gets an empty buffer.
		bool silent = fInputs->IsEmpty() || fOutput->IsMuted();

		int64 currentFramePos;
		currentFramePos = frameBase + framePos;

		ASSERT(currentFramePos % fMixBufferFrameCount == 0);

		PRINT(4, "create new buffer event at %lld, reading input frames at "
			"%lld\n", eventTime, currentFramePos);

		// Init the channel information for each MixerInput.
		for (int i = 0; MixerInput* input = Input(i); i++) {
			if (silent)
				break;
			int count = input->GetMixerChannelCount();
			for (int channel = 0; channel < count; channel++) {
				int type;
				const float* base;
				uint32 sampleOffset;
				float gain;
				if (!input->GetMixerChannelInfo(channel, currentFramePos,
						eventTime, &base, &sampleOffset, &type, &gain)) {
					continue;
				}
				if (type < 0 || type >= MAX_CHANNEL_TYPES)
					continue;
				chan_info* info = inputChanInfos[type].Create();
				info->base = (const char*)base;
				info->sample_offset = sampleOffset;
				info->gain = gain;
			}
		}

		// Only the first output may wait for a buffer. Waiting for the
		// others would hold up the next cycle while the core is locked, so
		// an output whose consumer still holds all of its buffers misses
		// this one instead of making every output late.
		for (int32 i = 0; MixerOutput* output = OutputAt(i); i++) {
			if (!_CanMixTo(output))
				continue;
			_MixOutput(output, inputChanInfos, silent || output->IsMuted(),
				eventTime, output == fOutput ? bufferRequestTimeout : 0,
				bufferIndex);
		}

		for (int i = 0; MixerInput* input = Input(i); i++)
			input->ClearPlayedFrames(currentFramePos);

		// make all lists empty
		for (int i = 0; i < MAX_CHANNEL_TYPES; i++)
			inputChanInfos[i].MakeEmpty();

		bufferIndex++;
		framePos += fMixBufferFrameCount;

		Unlock();
	}
}
