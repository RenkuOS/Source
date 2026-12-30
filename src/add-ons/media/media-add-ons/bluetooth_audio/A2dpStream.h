/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef A2DP_STREAM_H
#define A2DP_STREAM_H


#include <Locker.h>
#include <SupportDefs.h>
#include <bluetooth/bluetooth.h>


struct AVCodecContext;
struct AVFrame;
struct AVPacket;


/*!	An A2DP stream to one sink: AVDTP signaling and media transport over
	L2CAP, SBC from libavcodec. Stereo 16 bit PCM goes in.
*/
class A2dpStream {
public:
								A2dpStream(const bdaddr_t& address);
								~A2dpStream();

			status_t			Open(uint32 sampleRate);
			void				Close();
			bool				IsOpen() const { return fMedia >= 0; }

			//! Interleaved stereo frames.
			status_t			Write(const int16* samples, size_t frames);

			void				Abort();

			uint32				SampleRate() const { return fSampleRate; }

private:
			int					_Connect(uint16 psm);
			void				_CloseSockets();
			ssize_t				_Request(uint8 signal, const uint8* parameters,
									size_t length, uint8* reply,
									size_t replySize);
			status_t			_SetUpEncoder(bool joint, uint8 bitpool);
			status_t			_Encode(bool flush);
			status_t			_SendPacket();

			bdaddr_t			fAddress;
			BLocker				fSocketLock;
				// for Abort(): fSignaling, fMedia, fConnecting
			int					fSignaling;
			int					fMedia;
			int					fConnecting;
				// a socket in connect()
			int32				fAborted;
			uint8				fSeid;
			uint8				fLabel;
			uint32				fSampleRate;

			AVCodecContext*		fContext;
			AVFrame*			fFrame;
			AVPacket*			fPacket;
			int					fFrameSamples;
			int					fFilled;
				// samples per channel in fFrame

			uint8				fBuffer[672];
				// the default L2CAP MTU
			size_t				fPacketLimit;
				// a sink can set a smaller one
			size_t				fUsed;
			int					fFrames;
			uint16				fSequence;
			uint32				fTimestamp;
};


#endif // A2DP_STREAM_H
