/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "BluetoothAudioNode.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

#include <Autolock.h>
#include <Buffer.h>
#include <Messenger.h>
#include <TimeSource.h>

#include <bluetoothserver_p.h>

#include "A2dpStream.h"


#define TRACE(x...) syslog(LOG_INFO, "bluetooth audio: " x)


static const uint32 kSampleRate = 44100;
static const size_t kBufferFrames = 512;
	// 11.6 ms: four SBC frames
static const size_t kRingFrames = kSampleRate / 2;
	// what waits while the device connects; older sound is dropped
static const size_t kMaxQueuedFrames = kSampleRate / 10;
	// once connected, the latency we keep at most
static const bigtime_t kIdleTimeout = 5000000;
	// silence after which the device is let go
static const bigtime_t kRetryDelay = 3000000;
	// between attempts to connect it
static const bigtime_t kUnsupportedDelay = 60000000;
	// for a device that takes no stream we can send
static const bigtime_t kLinkDelay = 1000000;
	// for the server to set up the link to it
static const bigtime_t kLatency = 20000;


BluetoothAudioNode::BluetoothAudioNode(BMediaAddOn* addOn, int32 internalID,
	const char* name, const bdaddr_t& address)
	:
	BMediaNode(name),
	BBufferConsumer(B_MEDIA_RAW_AUDIO),
	BTimeSource(),
	BMediaEventLooper(),
	fAddOn(addOn),
	fInternalID(internalID),
	fAddress(address),
	fStream(new A2dpStream(address)),
	fLock("bluetooth audio ring"),
	fRing(new int16[2 * kRingFrames]),
	fRingFrames(kRingFrames),
	fRingRead(0),
	fRingCount(0),
	fDataSem(create_sem(0, "bluetooth audio data")),
	fThread(-1),
	fClockThread(-1),
	fLastSound(0),
	fQuit(false),
	fTimeLock("bluetooth audio time"),
	fTimeRunning(false),
	fPerformanceBase(0),
	fRealBase(0)
{
	AddNodeKind(B_PHYSICAL_OUTPUT);

	fInput.destination.port = ControlPort();
	fInput.destination.id = 0;
	fInput.source = media_source::null;
	GetFormat(&fInput.format);
	strlcpy(fInput.name, "Bluetooth audio", sizeof(fInput.name));
}


BluetoothAudioNode::~BluetoothAudioNode()
{
	Quit();

	fQuit = true;
	release_sem(fDataSem);
	// the streaming thread may be waiting for the device
	fStream->Abort();
	status_t result;
	if (fThread >= 0)
		wait_for_thread(fThread, &result);
	if (fClockThread >= 0)
		wait_for_thread(fClockThread, &result);
	delete_sem(fDataSem);
	delete[] fRing;
	delete fStream;
}


BMediaAddOn*
BluetoothAudioNode::AddOn(int32* internalID) const
{
	*internalID = fInternalID;
	return fAddOn;
}


status_t
BluetoothAudioNode::HandleMessage(int32 message, const void* data, size_t size)
{
	if (BBufferConsumer::HandleMessage(message, data, size) == B_OK
		|| BTimeSource::HandleMessage(message, data, size) == B_OK
		|| BMediaEventLooper::HandleMessage(message, data, size) == B_OK) {
		return B_OK;
	}
	return BMediaNode::HandleMessage(message, data, size);
}


void
BluetoothAudioNode::GetFormat(media_format* format)
{
	format->type = B_MEDIA_RAW_AUDIO;
	format->u.raw_audio = media_raw_audio_format::wildcard;
	format->u.raw_audio.frame_rate = kSampleRate;
	format->u.raw_audio.channel_count = 2;
	format->u.raw_audio.format = media_raw_audio_format::B_AUDIO_SHORT;
	format->u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;
	format->u.raw_audio.buffer_size = kBufferFrames * 2 * sizeof(int16);
}


void
BluetoothAudioNode::NodeRegistered()
{
	SetPriority(B_URGENT_PRIORITY);
	SetEventLatency(kLatency);
	Run();

	fThread = spawn_thread(_StreamThread, "bluetooth audio stream",
		B_URGENT_PRIORITY, this);
	if (fThread >= 0)
		resume_thread(fThread);
	fClockThread = spawn_thread(_ClockThread, "bluetooth audio clock",
		B_URGENT_PRIORITY, this);
	if (fClockThread >= 0)
		resume_thread(fClockThread);
}


status_t
BluetoothAudioNode::AcceptFormat(const media_destination& destination,
	media_format* format)
{
	if (destination != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	if (format->type == B_MEDIA_NO_TYPE)
		format->type = B_MEDIA_RAW_AUDIO;
	if (format->type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	media_raw_audio_format& audio = format->u.raw_audio;
	const media_raw_audio_format& wildcard = media_raw_audio_format::wildcard;
	if (audio.frame_rate == wildcard.frame_rate)
		audio.frame_rate = kSampleRate;
	if (audio.channel_count == wildcard.channel_count)
		audio.channel_count = 2;
	if (audio.format == wildcard.format)
		audio.format = media_raw_audio_format::B_AUDIO_SHORT;
	if (audio.byte_order == wildcard.byte_order)
		audio.byte_order = B_MEDIA_HOST_ENDIAN;
	if (audio.buffer_size == wildcard.buffer_size) {
		audio.buffer_size = kBufferFrames * audio.channel_count
			* (audio.format & media_raw_audio_format::B_AUDIO_SIZE_MASK);
	}

	if (audio.frame_rate != kSampleRate || audio.channel_count != 2
		|| audio.byte_order != B_MEDIA_HOST_ENDIAN
		|| (audio.format != media_raw_audio_format::B_AUDIO_SHORT
			&& audio.format != media_raw_audio_format::B_AUDIO_FLOAT)) {
		return B_MEDIA_BAD_FORMAT;
	}
	return B_OK;
}


status_t
BluetoothAudioNode::GetNextInput(int32* cookie, media_input* input)
{
	if (*cookie != 0)
		return B_BAD_INDEX;
	*input = fInput;
	*cookie = 1;
	return B_OK;
}


void
BluetoothAudioNode::DisposeInputCookie(int32 cookie)
{
}


void
BluetoothAudioNode::BufferReceived(BBuffer* buffer)
{
	if (buffer->Header()->destination != fInput.destination.id) {
		buffer->Recycle();
		return;
	}

	media_timed_event event(buffer->Header()->start_time,
		BTimedEventQueue::B_HANDLE_BUFFER, buffer,
		BTimedEventQueue::B_RECYCLE_BUFFER);
	if (EventQueue()->AddEvent(event) != B_OK)
		buffer->Recycle();
}


void
BluetoothAudioNode::ProducerDataStatus(const media_destination& destination,
	int32 status, bigtime_t performanceTime)
{
}


status_t
BluetoothAudioNode::GetLatencyFor(const media_destination& destination,
	bigtime_t* latency, media_node_id* timeSource)
{
	if (destination != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	*latency = EventLatency() + SchedulingLatency();
	*timeSource = TimeSource()->ID();
	return B_OK;
}


status_t
BluetoothAudioNode::Connected(const media_source& producer,
	const media_destination& where, const media_format& format,
	media_input* input)
{
	if (where != fInput.destination)
		return B_MEDIA_BAD_DESTINATION;
	fInput.source = producer;
	fInput.format = format;
	*input = fInput;
	return B_OK;
}


void
BluetoothAudioNode::Disconnected(const media_source& producer,
	const media_destination& where)
{
	if (where == fInput.destination && producer == fInput.source) {
		fInput.source = media_source::null;
		GetFormat(&fInput.format);
	}
}


status_t
BluetoothAudioNode::FormatChanged(const media_source& producer,
	const media_destination& consumer, int32 changeTag,
	const media_format& format)
{
	return B_MEDIA_BAD_FORMAT;
}


status_t
BluetoothAudioNode::TimeSourceOp(const time_source_op_info& op, void* _reserved)
{
	BAutolock _(fTimeLock);
	bigtime_t now = system_time();
	switch (op.op) {
		case B_TIMESOURCE_START:
			if (!fTimeRunning) {
				fPerformanceBase = op.performance_time;
				fRealBase = op.real_time < now ? op.real_time : now;
				fTimeRunning = true;
			}
			break;

		case B_TIMESOURCE_STOP:
		case B_TIMESOURCE_STOP_IMMEDIATELY:
			if (fTimeRunning) {
				fPerformanceBase += now - fRealBase;
				fRealBase = now;
				fTimeRunning = false;
			}
			break;

		case B_TIMESOURCE_SEEK:
			fPerformanceBase = op.performance_time;
			fRealBase = op.real_time;
			BroadcastTimeWarp(op.real_time, op.performance_time);
			break;

		default:
			break;
	}
	_PublishTime();
	return B_OK;
}


void
BluetoothAudioNode::SetRunMode(run_mode mode)
{
	BMediaEventLooper::SetRunMode(mode);
}


void
BluetoothAudioNode::_PublishTime()
{
	// a stopped clock is not published: PublishTime() takes no drift of 0
	BAutolock _(fTimeLock);
	if (fTimeRunning) {
		bigtime_t now = system_time();
		PublishTime(fPerformanceBase + now - fRealBase, now, 1.0f);
	}
}


void
BluetoothAudioNode::HandleEvent(const media_timed_event* event,
	bigtime_t lateness, bool realTimeEvent)
{
	switch (event->type) {
		case BTimedEventQueue::B_HANDLE_BUFFER:
		{
			// nobody starts a physical output: the mixer sends it buffers
			// once it runs (DefaultManager)
			BBuffer* buffer = (BBuffer*)event->pointer;
			_Queue(buffer);
			buffer->Recycle();
			break;
		}

		default:
			break;
	}
}


void
BluetoothAudioNode::_Queue(BBuffer* buffer)
{
	bool isFloat
		= fInput.format.u.raw_audio.format == media_raw_audio_format::B_AUDIO_FLOAT;
	size_t frameSize = 2 * (isFloat ? sizeof(float) : sizeof(int16));
	size_t frames = buffer->SizeUsed() / frameSize;
	if (frames == 0)
		return;

	bool sound = false;
	BAutolock _(fLock);
	for (size_t i = 0; i < frames; i++) {
		if (fRingCount == fRingFrames) {
			// nobody takes it: the oldest goes
			fRingRead = (fRingRead + 1) % fRingFrames;
			fRingCount--;
		}
		size_t at = (fRingRead + fRingCount) % fRingFrames;
		for (int channel = 0; channel < 2; channel++) {
			int16 value;
			if (isFloat) {
				float sample = ((const float*)buffer->Data())[2 * i + channel];
				if (sample > 1.0f)
					sample = 1.0f;
				else if (sample < -1.0f)
					sample = -1.0f;
				value = (int16)(sample * 32767);
			} else
				value = ((const int16*)buffer->Data())[2 * i + channel];
			fRing[2 * at + channel] = value;
			sound |= value != 0;
		}
		fRingCount++;
	}
	if (sound)
		atomic_set64(&fLastSound, system_time());
	release_sem_etc(fDataSem, 1, B_DO_NOT_RESCHEDULE);
}


status_t
BluetoothAudioNode::_ClockThread(void* self)
{
	BluetoothAudioNode* node = (BluetoothAudioNode*)self;
	// a clock that was not published for a second is a stale one
	while (!node->fQuit) {
		node->_PublishTime();
		snooze(100000);
	}
	return B_OK;
}


void
BluetoothAudioNode::_RequestLink()
{
	// L2CAP needs a link to the device, and does not set one up; the server
	// does, if the device is paired and not being connected already
	BMessage request(BT_MSG_CONNECT_PAIRED_DEVICE);
	request.AddData("bdaddr", B_ANY_TYPE, &fAddress, sizeof(bdaddr_t));
	BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&request, (BHandler*)NULL, 0);
}


status_t
BluetoothAudioNode::_StreamThread(void* self)
{
	((BluetoothAudioNode*)self)->_Stream();
	return B_OK;
}


void
BluetoothAudioNode::_Stream()
{
	A2dpStream& stream = *fStream;
	bigtime_t nextAttempt = 0;
	int16 chunk[2 * kBufferFrames];

	while (!fQuit) {
		status_t status = acquire_sem_etc(fDataSem, 1, B_RELATIVE_TIMEOUT,
			500000);
		if (fQuit)
			break;

		// the mixer sends silence when nothing plays
		bool silent = system_time() - atomic_get64(&fLastSound) > kIdleTimeout;
		if (stream.IsOpen() && silent) {
			TRACE("silence, letting the device go\n");
			stream.Close();
		}
		if (status == B_TIMED_OUT)
			continue;

		if (!stream.IsOpen()) {
			if (!silent && system_time() >= nextAttempt) {
				status_t result = stream.Open(kSampleRate);
				if (result == ENETUNREACH || result == EHOSTUNREACH) {
					// no link to the device: L2CAP routes by the links
					_RequestLink();
					nextAttempt = system_time() + kLinkDelay;
				} else if (result == B_NOT_SUPPORTED) {
					// it takes no stream we can send: connecting it often
					// would only wake it up again and again
					TRACE("the device cannot play our stream\n");
					nextAttempt = system_time() + kUnsupportedDelay;
				} else if (result != B_OK)
					nextAttempt = system_time() + kRetryDelay;
			}

			// what came while connecting is old now, and without a
			// device it has nowhere to go
			BAutolock _(fLock);
			size_t keep = stream.IsOpen() ? kMaxQueuedFrames : kBufferFrames;
			while (fRingCount > keep) {
				fRingRead = (fRingRead + 1) % fRingFrames;
				fRingCount--;
			}
			if (!stream.IsOpen())
				continue;
		}

		while (!fQuit) {
			size_t frames;
			{
				BAutolock _(fLock);
				// A sink that pushes back on the media channel, or plays
				// slower than sound comes in, grows the backlog: keep the
				// latency bounded while streaming too.
				while (fRingCount > kMaxQueuedFrames) {
					fRingRead = (fRingRead + 1) % fRingFrames;
					fRingCount--;
				}
				frames = fRingCount < kBufferFrames ? fRingCount : kBufferFrames;
				for (size_t i = 0; i < frames; i++) {
					size_t at = (fRingRead + i) % fRingFrames;
					chunk[2 * i] = fRing[2 * at];
					chunk[2 * i + 1] = fRing[2 * at + 1];
				}
				fRingRead = (fRingRead + frames) % fRingFrames;
				fRingCount -= frames;
			}
			if (frames == 0)
				break;
			status_t result = stream.Write(chunk, frames);
			if (result != B_OK) {
				TRACE("stream lost\n");
				stream.Close();
				nextAttempt = system_time() + (result == B_NOT_SUPPORTED
					? kUnsupportedDelay : kRetryDelay);
				break;
			}
		}
	}

	stream.Close();
}
