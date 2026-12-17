/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef _FACETIMEHD_PRODUCER_H
#define _FACETIMEHD_PRODUCER_H


#include <BufferProducer.h>
#include <Controllable.h>
#include <Locker.h>
#include <MediaEventLooper.h>
#include <OS.h>

#include <facetimehd.h>


class BBufferGroup;


class FaceTimeHDProducer :
	public virtual BMediaEventLooper,
	public virtual BBufferProducer,
	public virtual BControllable {
public:
							FaceTimeHDProducer(BMediaAddOn* addOn,
								const char* name, int32 internalID,
								const char* devicePath);
	virtual					~FaceTimeHDProducer();

			status_t		InitCheck() const { return fInitStatus; }

	/* BMediaNode */
	virtual	BMediaAddOn*	AddOn(int32* outInternalID) const;
	virtual	status_t		HandleMessage(int32 message, const void* data,
								size_t size);

protected:
	/* BMediaEventLooper */
	virtual	void			NodeRegistered();
	virtual	void			HandleEvent(const media_timed_event* event,
								bigtime_t lateness,
								bool realTimeEvent = false);

	/* BBufferProducer */
	virtual	status_t		FormatSuggestionRequested(media_type type,
								int32 quality, media_format* format);
	virtual	status_t		FormatProposal(const media_source& output,
								media_format* format);
	virtual	status_t		FormatChangeRequested(const media_source& source,
								const media_destination& destination,
								media_format* ioFormat, int32* _deprecated_);
	virtual	status_t		GetNextOutput(int32* cookie,
								media_output* outOutput);
	virtual	status_t		DisposeOutputCookie(int32 cookie);
	virtual	status_t		SetBufferGroup(const media_source& forSource,
								BBufferGroup* group);
	virtual	status_t		GetLatency(bigtime_t* outLatency);
	virtual	status_t		PrepareToConnect(const media_source& what,
								const media_destination& where,
								media_format* format,
								media_source* outSource, char* outName);
	virtual	void			Connect(status_t error,
								const media_source& source,
								const media_destination& destination,
								const media_format& format, char* ioName);
	virtual	void			Disconnect(const media_source& what,
								const media_destination& where);
	virtual	void			LateNoticeReceived(const media_source& what,
								bigtime_t howMuch, bigtime_t performanceTime);
	virtual	void			EnableOutput(const media_source& what,
								bool enabled, int32* _deprecated_);
	virtual	status_t		SetPlayRate(int32 numer, int32 denom);
	virtual	void			AdditionalBufferRequested(
								const media_source& source,
								media_buffer_id prevBuffer,
								bigtime_t prevTime,
								const media_seek_tag* prevTag);
	virtual	void			LatencyChanged(const media_source& source,
								const media_destination& destination,
								bigtime_t newLatency, uint32 flags);

	/* BControllable */
	virtual	status_t		GetParameterValue(int32 id, bigtime_t* lastChange,
								void* value, size_t* size);
	virtual	void			SetParameterValue(int32 id, bigtime_t when,
								const void* value, size_t size);

private:
			void			_BuildParameterWeb();
			void			_HandleStart(bigtime_t performanceTime);
			void			_HandleStop();
	static	int32			_CaptureThreadEntry(void* arg);
			int32			_CaptureLoop();
			status_t		_ApplyFormat(uint32 width, uint32 height,
								float fieldRate);

			status_t		fInitStatus;
			BMediaAddOn*	fAddOn;
			int32			fInternalID;
			int				fDeviceFD;

			BLocker			fLock;
			BBufferGroup*	fBufferGroup;
			bool			fOwnBufferGroup;

			media_output	fOutput;
			media_raw_video_format fConnectedFormat;
			uint32			fMaxWidth;
			uint32			fMaxHeight;
			uint32			fActiveWidth;
			uint32			fActiveHeight;
			uint32			fRawFrameSize;
			bigtime_t		fInternalLatency;

			bool			fConnected;
			bool			fEnabled;
			volatile bool	fRunning;
			volatile bool	fStopCapture;
			thread_id		fCaptureThread;

			float			fBrightness;
			float			fContrast;
			float			fSaturation;
			float			fHue;
			int32			fAutoWhiteBalance;
			bigtime_t		fLastParamChange;
};


#endif /* _FACETIMEHD_PRODUCER_H */
