/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "A2dpStream.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <Autolock.h>
#include <bluetooth/L2CAP/btL2CAP.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
}


#define TRACE(x...) syslog(LOG_INFO, "bluetooth audio: " x)


static const uint16 kPsmAvdtp = 0x0019;

enum {
	kDiscover = 0x01,
	kGetCapabilities = 0x02,
	kSetConfiguration = 0x03,
	kOpen = 0x06,
	kStart = 0x07,
	kClose = 0x08,
	kSuspend = 0x09,
};

enum {
	kCommand = 0,
	kAccept = 2,
	kReject = 3,
};

static const uint8 kCategoryMediaTransport = 0x01;
static const uint8 kCategoryMediaCodec = 0x07;
static const uint8 kCodecSbc = 0x00;
static const uint8 kErrorNotSupported = 0x19;
static const uint8 kOurSeid = 1;
static const uint8 kMaxBitpool = 53;
	// the "high quality" of the A2DP specification
static const size_t kRtpHeader = 12;
static const size_t kMediaHeader = kRtpHeader + 1;


A2dpStream::A2dpStream(const bdaddr_t& address)
	:
	fAddress(address),
	fSocketLock("a2dp sockets"),
	fSignaling(-1),
	fMedia(-1),
	fConnecting(-1),
	fAborted(0),
	fSeid(0),
	fLabel(0),
	fSampleRate(0),
	fContext(NULL),
	fFrame(NULL),
	fPacket(NULL),
	fFrameSamples(0),
	fFilled(0),
	fPacketLimit(sizeof(fBuffer)),
	fUsed(kMediaHeader),
	fFrames(0),
	fSequence(0),
	fTimestamp(0)
{
}


A2dpStream::~A2dpStream()
{
	Close();
}


/*!	For another thread: makes Open(), Close() and Write() return soon,
	rather than wait for the device (up to 10 s for a channel, 5 s for each
	AVDTP answer), and fail from then on. It can itself wait up to 5 s for
	an open channel to be disconnected.
*/
void
A2dpStream::Abort()
{
	atomic_set(&fAborted, 1);

	BAutolock _(fSocketLock);
	if (fConnecting >= 0)
		shutdown(fConnecting, SHUT_RDWR);
	if (fSignaling >= 0)
		shutdown(fSignaling, SHUT_RDWR);
	if (fMedia >= 0)
		shutdown(fMedia, SHUT_RDWR);
}


int
A2dpStream::_Connect(uint16 psm)
{
	int s = socket(PF_BLUETOOTH, SOCK_SEQPACKET, BLUETOOTH_PROTO_L2CAP);
	if (s < 0)
		return -1;

	timeval timeout = { 10, 0 };
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

	{
		BAutolock _(fSocketLock);
		if (atomic_get(&fAborted) != 0) {
			close(s);
			errno = B_CANCELED;
			return -1;
		}
		fConnecting = s;
	}

	sockaddr_l2cap a;
	memset(&a, 0, sizeof(a));
	a.l2cap_len = sizeof(a);
	a.l2cap_family = AF_BLUETOOTH;
	a.l2cap_psm = psm;
	a.l2cap_bdaddr = fAddress;
	int result = connect(s, (sockaddr*)&a, sizeof(a));
	int error = errno;

	BAutolock _(fSocketLock);
	fConnecting = -1;
	if (result < 0 || atomic_get(&fAborted) != 0) {
		close(s);
		errno = result < 0 ? error : B_CANCELED;
		return -1;
	}

	timeval receive = { 5, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &receive, sizeof(receive));
	return s;
}


void
A2dpStream::_CloseSockets()
{
	BAutolock _(fSocketLock);
	if (fMedia >= 0)
		close(fMedia);
	if (fSignaling >= 0)
		close(fSignaling);
	fMedia = -1;
	fSignaling = -1;
}


/*!	Whether the SBC capabilities \a caps of a sink take what we send at
	\a frequency: 16 blocks, 8 subbands and the loudness allocation are what
	the encoder does.
*/
static bool
sbc_usable(const uint8* caps, uint8 frequency)
{
	bool joint = (caps[0] & 0x01) != 0;
	uint8 bitpool = caps[3] < kMaxBitpool ? caps[3] : kMaxBitpool;
	return (caps[0] & frequency) != 0 && (joint || (caps[0] & 0x02) != 0)
		&& (caps[1] & 0x15) == 0x15 && bitpool >= caps[2];
}


status_t
A2dpStream::Open(uint32 sampleRate)
{
	Close();

	uint8 frequency;
	if (sampleRate == 44100)
		frequency = 0x20;
	else if (sampleRate == 48000)
		frequency = 0x10;
	else
		return B_BAD_VALUE;

	int channel = _Connect(kPsmAvdtp);
	if (channel < 0) {
		status_t status = errno;
		TRACE("signaling channel: %s\n", strerror(status));
		return status;
	}
	{
		// under the lock, or Abort() can miss the socket
		BAutolock _(fSocketLock);
		fSignaling = channel;
	}
	if (atomic_get(&fAborted) != 0) {
		// aborted before the socket was seen: nobody shut it down
		Close();
		return B_CANCELED;
	}

	uint8 reply[512];
	ssize_t length = _Request(kDiscover, NULL, 0, reply, sizeof(reply));

	// the first free audio sink endpoint that takes SBC as we send it
	uint8 caps[4] = { 0 };
	bool sbcSink = false;
	fSeid = 0;
	for (ssize_t i = 0; i + 1 < length && fSeid == 0; i += 2) {
		uint8 seid = reply[i] >> 2;
		bool inUse = (reply[i] & 0x02) != 0;
		bool audio = (reply[i + 1] >> 4) == 0;
		bool sink = (reply[i + 1] & 0x08) != 0;
		if (!audio || !sink || inUse)
			continue;

		uint8 parameter = seid << 2;
		uint8 capabilities[256];
		ssize_t capLength = _Request(kGetCapabilities, &parameter, 1,
			capabilities, sizeof(capabilities));
		for (ssize_t c = 0; c + 1 < capLength; c += 2 + capabilities[c + 1]) {
			const uint8* data = capabilities + c + 2;
			if (capabilities[c] == kCategoryMediaCodec
				&& capabilities[c + 1] >= 6 && c + 8 <= capLength
				&& data[1] == kCodecSbc) {
				sbcSink = true;
				if (sbc_usable(data + 2, frequency)) {
					memcpy(caps, data + 2, sizeof(caps));
					fSeid = seid;
				}
			}
		}
	}
	if (fSeid == 0) {
		Close();
		if (sbcSink) {
			TRACE("the sink takes no SBC configuration we have\n");
			return B_NOT_SUPPORTED;
		}
		// in use (by a phone), or busy
		TRACE("no free SBC sink endpoint\n");
		return B_ERROR;
	}

	bool joint = (caps[0] & 0x01) != 0;
	uint8 bitpool = caps[3] < kMaxBitpool ? caps[3] : kMaxBitpool;

	fSampleRate = sampleRate;
	status_t status = _SetUpEncoder(joint, bitpool);
	if (status != B_OK) {
		Close();
		return status;
	}

	uint8 configuration[] = { (uint8)(fSeid << 2), kOurSeid << 2,
		kCategoryMediaTransport, 0,
		kCategoryMediaCodec, 6, 0x00, kCodecSbc,
		(uint8)(frequency | (joint ? 0x01 : 0x02)), 0x10 | 0x04 | 0x01,
		caps[2], bitpool };
	uint8 parameter = fSeid << 2;
	if (_Request(kSetConfiguration, configuration, sizeof(configuration),
			reply, sizeof(reply)) < 0
		|| _Request(kOpen, &parameter, 1, reply, sizeof(reply)) < 0) {
		Close();
		return B_ERROR;
	}

	channel = _Connect(kPsmAvdtp);
	if (channel < 0) {
		status = errno;
		TRACE("media channel: %s\n", strerror(status));
		Close();
		return status;
	}
	{
		// under the lock, or Abort() can miss the socket
		BAutolock _(fSocketLock);
		fMedia = channel;
	}
	if (atomic_get(&fAborted) != 0) {
		Close();
		return B_CANCELED;
	}

	if (_Request(kStart, &parameter, 1, reply, sizeof(reply)) < 0) {
		Close();
		return B_ERROR;
	}

	TRACE("streaming %s at %u Hz, bitpool %u\n",
		joint ? "joint stereo" : "stereo", (unsigned)sampleRate, bitpool);
	fPacketLimit = sizeof(fBuffer);
	fUsed = kMediaHeader;
	fFrames = 0;
	fFilled = 0;
	return B_OK;
}


void
A2dpStream::Close()
{
	if (fSignaling >= 0 && fSeid != 0 && atomic_get(&fAborted) == 0) {
		uint8 parameter = fSeid << 2;
		uint8 reply[16];
		if (fMedia >= 0)
			_Request(kSuspend, &parameter, 1, reply, sizeof(reply));
		_Request(kClose, &parameter, 1, reply, sizeof(reply));
	}
	_CloseSockets();
	fSeid = 0;

	if (fContext != NULL)
		avcodec_free_context(&fContext);
	if (fFrame != NULL)
		av_frame_free(&fFrame);
	if (fPacket != NULL)
		av_packet_free(&fPacket);
}


status_t
A2dpStream::Write(const int16* samples, size_t frames)
{
	if (!IsOpen())
		return B_NO_INIT;
	if (atomic_get(&fAborted) != 0)
		return B_CANCELED;

	while (frames > 0) {
		// the encoder can still hold the last frame's buffer
		if (fFilled == 0 && av_frame_make_writable(fFrame) < 0)
			return B_NO_MEMORY;
		size_t count = fFrameSamples - fFilled;
		if (count > frames)
			count = frames;
		memcpy((int16*)fFrame->data[0] + 2 * fFilled, samples,
			count * 2 * sizeof(int16));
		fFilled += count;
		samples += 2 * count;
		frames -= count;

		if (fFilled == fFrameSamples) {
			status_t status = _Encode(false);
			if (status != B_OK)
				return status;
			fFilled = 0;
		}
	}
	return B_OK;
}


/*!	Sends a command and waits for its answer. Commands from the sink in the
	meantime are refused. Returns the length of the parameters of the
	answer copied to \a reply (at most \a replySize), or -1.
*/
ssize_t
A2dpStream::_Request(uint8 signal, const uint8* parameters, size_t length,
	uint8* reply, size_t replySize)
{
	if (atomic_get(&fAborted) != 0)
		return -1;

	uint8 label = fLabel++ & 0x0f;
	uint8 packet[2 + 64];
	if (length > sizeof(packet) - 2)
		return -1;
	packet[0] = label << 4 | kCommand;
	packet[1] = signal;
	memcpy(packet + 2, parameters, length);
	if (send(fSignaling, packet, 2 + length, 0) < 0) {
		TRACE("signal 0x%02x: %s\n", signal, strerror(errno));
		return -1;
	}

	uint8 buffer[1024];
	while (true) {
		ssize_t got = recv(fSignaling, buffer, sizeof(buffer), 0);
		if (got <= 0) {
			// 0: the channel was closed
			TRACE("signal 0x%02x, no answer: %s\n", signal,
				got < 0 ? strerror(errno) : "channel closed");
			return -1;
		}
		if (got < 2)
			continue;

		uint8 type = buffer[0] & 0x03;
		if (type == kCommand) {
			uint8 rejection[3] = { (uint8)((buffer[0] & 0xf0) | kReject),
				(uint8)(buffer[1] & 0x3f), kErrorNotSupported };
			send(fSignaling, rejection, sizeof(rejection), 0);
			continue;
		}
		if ((buffer[0] >> 4) != label || (buffer[1] & 0x3f) != signal)
			continue;
		if (type != kAccept) {
			TRACE("signal 0x%02x refused, error 0x%02x\n", signal,
				got > 2 ? buffer[got - 1] : 0);
			return -1;
		}
		size_t copy = (size_t)(got - 2) < replySize ? got - 2 : replySize;
		memcpy(reply, buffer + 2, copy);
		return copy;
	}
}


status_t
A2dpStream::_SetUpEncoder(bool joint, uint8 bitpool)
{
	const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_SBC);
	if (codec == NULL)
		return B_NOT_SUPPORTED;
	fContext = avcodec_alloc_context3(codec);
	fFrame = av_frame_alloc();
	fPacket = av_packet_alloc();
	if (fContext == NULL || fFrame == NULL || fPacket == NULL)
		return B_NO_MEMORY;

	fContext->sample_rate = fSampleRate;
	fContext->sample_fmt = AV_SAMPLE_FMT_S16;
	av_channel_layout_default(&fContext->ch_layout, 2);
	// the encoder takes joint stereo below 180 kbit/s
	fContext->bit_rate = joint ? 170000 : 300000;
	fContext->global_quality = bitpool * FF_QP2LAMBDA;
	if (avcodec_open2(fContext, codec, NULL) < 0)
		return B_ERROR;

	fFrameSamples = fContext->frame_size;
	fFrame->nb_samples = fFrameSamples;
	fFrame->format = AV_SAMPLE_FMT_S16;
	fFrame->sample_rate = fSampleRate;
	av_channel_layout_copy(&fFrame->ch_layout, &fContext->ch_layout);
	if (av_frame_get_buffer(fFrame, 0) < 0)
		return B_NO_MEMORY;
	return B_OK;
}


status_t
A2dpStream::_Encode(bool flush)
{
	if (avcodec_send_frame(fContext, flush ? NULL : fFrame) < 0)
		return B_ERROR;

	while (avcodec_receive_packet(fContext, fPacket) == 0) {
		if (fUsed + fPacket->size > fPacketLimit || fFrames == 15) {
			status_t status = _SendPacket();
			if (status != B_OK) {
				av_packet_unref(fPacket);
				return status;
			}
		}
		memcpy(fBuffer + fUsed, fPacket->data, fPacket->size);
		fUsed += fPacket->size;
		fFrames++;
		av_packet_unref(fPacket);
	}
	return B_OK;
}


status_t
A2dpStream::_SendPacket()
{
	// RTP: version 2, dynamic payload type, then the number of SBC frames
	fBuffer[0] = 0x80;
	fBuffer[1] = 96;
	fBuffer[2] = fSequence >> 8;
	fBuffer[3] = fSequence;
	fBuffer[4] = fTimestamp >> 24;
	fBuffer[5] = fTimestamp >> 16;
	fBuffer[6] = fTimestamp >> 8;
	fBuffer[7] = fTimestamp;
	fBuffer[8] = 0;
	fBuffer[9] = 0;
	fBuffer[10] = 0;
	fBuffer[11] = 1;
	fBuffer[12] = fFrames;

	ssize_t sent = send(fMedia, fBuffer, fUsed, 0);
	status_t status = sent < 0 ? errno : B_OK;
	size_t used = fUsed;
	int frames = fFrames;
	fSequence++;
	fTimestamp += fFrames * fFrameSamples;
	fUsed = kMediaHeader;
	fFrames = 0;

	if (status == EMSGSIZE && frames > 1) {
		// The sink set a smaller MTU for the media channel, which L2CAP
		// does not tell: one frame less from now on. This packet is lost.
		fPacketLimit = used - (used - kMediaHeader) / frames;
		TRACE("media packets of at most %" B_PRIuSIZE " bytes\n", fPacketLimit);
		return B_OK;
	}
	if (status == EMSGSIZE) {
		TRACE("the media channel takes no packet of one frame\n");
		return B_NOT_SUPPORTED;
	}
	if (status != B_OK)
		TRACE("media: %s\n", strerror(status));
	return status;
}
