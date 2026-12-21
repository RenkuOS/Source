/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef BLUETOOTH_AUDIO_NODE_H
#define BLUETOOTH_AUDIO_NODE_H


#include <BufferConsumer.h>
#include <Locker.h>
#include <MediaEventLooper.h>
#include <String.h>
#include <TimeSource.h>
#include <bluetooth/bluetooth.h>


class A2dpStream;


/*!	An audio output that plays on a Bluetooth speaker or headphones. The
	buffers go to a ring; a thread of its own connects the device when sound
	comes, streams it, and lets the device go after a while of silence.
*/
class BluetoothAudioNode : public BBufferConsumer, public BTimeSource,
	public BMediaEventLooper {
public:
								BluetoothAudioNode(BMediaAddOn* addOn,
									int32 internalID, const char* name,
									const bdaddr_t& address);
	virtual						~BluetoothAudioNode();

	// BMediaNode
	virtual	BMediaAddOn*		AddOn(int32* internalID) const;
	virtual	status_t			HandleMessage(int32 message, const void* data,
									size_t size);

	static	void				GetFormat(media_format* format);

protected:
	virtual	void				NodeRegistered();

	// BBufferConsumer
	virtual	status_t			AcceptFormat(const media_destination& destination,
									media_format* format);
	virtual	status_t			GetNextInput(int32* cookie, media_input* input);
	virtual	void				DisposeInputCookie(int32 cookie);
	virtual	void				BufferReceived(BBuffer* buffer);
	virtual	void				ProducerDataStatus(
									const media_destination& destination,
									int32 status, bigtime_t performanceTime);
	virtual	status_t			GetLatencyFor(const media_destination& destination,
									bigtime_t* latency,
									media_node_id* timeSource);
	virtual	status_t			Connected(const media_source& producer,
									const media_destination& where,
									const media_format& format,
									media_input* input);
	virtual	void				Disconnected(const media_source& producer,
									const media_destination& where);
	virtual	status_t			FormatChanged(const media_source& producer,
									const media_destination& consumer,
									int32 changeTag, const media_format& format);

	// BTimeSource: a clock of its own, as the mixer runs on the clock of
	// the output (DefaultManager)
	virtual	status_t			TimeSourceOp(const time_source_op_info& op,
									void* _reserved);
	virtual	void				SetRunMode(run_mode mode);

	// BMediaEventLooper
	virtual	void				HandleEvent(const media_timed_event* event,
									bigtime_t lateness,
									bool realTimeEvent = false);

private:
			void				_Queue(BBuffer* buffer);
			void				_PublishTime();
	static	status_t			_ClockThread(void* self);
	static	status_t			_StreamThread(void* self);
			void				_Stream();
			void				_RequestLink();

			BMediaAddOn*		fAddOn;
			int32				fInternalID;
			bdaddr_t			fAddress;
			A2dpStream*			fStream;
				// used by the streaming thread only, but Abort()
			media_input			fInput;

			// stereo frames from the mixer to the streaming thread
			BLocker				fLock;
			int16*				fRing;
			size_t				fRingFrames;
			size_t				fRingRead;
			size_t				fRingCount;
			sem_id				fDataSem;
			thread_id			fThread;
			thread_id			fClockThread;
			bigtime_t			fLastSound;
				// the last buffer that was not silence; read and written
				// by different threads with atomic_{get,set}64()
	volatile bool				fQuit;

			BLocker				fTimeLock;
			bool				fTimeRunning;
			bigtime_t			fPerformanceBase;
			bigtime_t			fRealBase;
};


#endif // BLUETOOTH_AUDIO_NODE_H
