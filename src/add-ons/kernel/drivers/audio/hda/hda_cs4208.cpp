/*
 * Copyright 2026, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The Cirrus Logic CS4208 in the 12" MacBooks: MacBook10,1 (2017, subsystem
	106b:6600) and MacBook8,1 (2015, subsystem 106b:6400).

	The headphone jack is an ordinary analog output. The speakers are not:
	their amplifiers are fed by the digital converter 0x0a through pin 0x1d,
	with four channels at 44.1 kHz, and are switched on by a GPIO.

	In the MacBook8,1, the firmware sets up the amplifiers and the codec's
	clock at power on. A link reset, or setting up the codec's inputs, upsets
	that clock, and the speakers stay silent until the next power on. So the
	controller keeps the link (HDA_QUIRK_KEEP_LINK), and only the widgets
	needed for playback are touched. Recording is not supported there.

	The values here come from the leifliddy/macbook12-audio-driver and
	thomas-shirley/macbook8.1-speaker-driver projects, which traced them from
	macOS and the firmware. Both are GPL; only facts were taken from them, no
	code. There is no public datasheet that we know of.
*/


#include "hda_cs4208.h"

#include <lock.h>
#include <util/AutoLock.h>

#include "hda_codec_defs.h"
#include "hda_controller_defs.h"


#define CIRRUS_VENDOR_ID				0x1013
#define CS4208_PRODUCT_ID				0x4208
#define APPLE_MB10_1_SUBSYSTEM			0x106b6600
#define APPLE_MB8_1_SUBSYSTEM			0x106b6400

#define CS4208_NODE_HEADPHONES			0x02
#define CS4208_NODE_SPEAKERS			0x0a
#define CS4208_PIN_HEADPHONES			0x10
#define CS4208_PIN_SPEAKERS				0x1d
#define CS4208_NODE_VENDOR				0x24

#define CS4208_VID_TDM_CHANNELS			0x7f000

#define CS4208_SPEAKER_CHANNELS			4
#define CS4208_HEADPHONE_CHANNELS		2
#define CS4208_DIGITAL_CONTROL1			0x11	// enabled, non-copyright
#define CS4208_DIGITAL_CONTROL2			0x01	// category

#define CS4208_GPIO_DIRECTION			0x31
#define CS4208_GPIO_ENABLE				0x37
#define CS4208_GPIO_SPEAKERS_ON			0x01

// MacBook8,1. GPIO 4 and 5 power the amplifiers; the firmware turned them on.
#define MB8_GPIO_WAKE					0x01
#define MB8_GPIO_DIRECTION				0x01
#define MB8_GPIO_ENABLE					0x09
#define MB8_TDM_ENABLE					1
#define MB8_COEF_CLOCK_STATUS			0x1f
#define MB8_CLOCK_FAULT					0x400


// The vendor coefficients as the firmware leaves them, clock running
static const struct {
	uint8	index;
	uint16	value;
} kMacBook8Coefficients[] = {
	{0x00, 0x00c4}, {0x02, 0x003a}, {0x03, 0x0baa}, {0x04, 0x0c04},
	{0x05, 0x1000}, {0x06, 0x9f9f}, {0x07, 0x9f9f}, {0x08, 0x1f1f},
	{0x09, 0x1f1f}, {0x0a, 0x1f1f}, {0x0b, 0x1f1f}, {0x0c, 0x9f9f},
	{0x0d, 0x9f9f}, {0x0e, 0x9f9f}, {0x0f, 0x9f9f}, {0x10, 0x1f1f},
	{0x11, 0x1f1f}, {0x12, 0x1f1f}, {0x13, 0x1f1f}, {0x18, 0x0400},
	{0x19, 0x0088}, {0x1a, 0x00f3}, {0x1b, 0x0002}, {0x1c, 0x0103},
	{0x1d, 0x0bdf}, {0x1e, 0x016d}, {0x22, 0x0080}, {0x25, 0x0001},
	{0x33, 0x0821}, {0x34, 0x3b21}, {0x36, 0x0034},
	// behind a test mode
	{0x40, 0x9999}, {0x50, 0x00cb}, {0x40, 0x0000}
};

// The machine has one such codec. The lock protects the two below, and keeps
// the jack from switching outputs while playback starts or stops.
static mutex sLock = MUTEX_INITIALIZER("hda cs4208");
static bool sHeadphones = false;
static bool sPlaying = false;


static void
send_verb(hda_codec* codec, uint32 nodeID, uint32 verbID, uint32 payload)
{
	corb_t verb = MAKE_VERB(codec->addr, nodeID, verbID, payload);
	if (hda_send_verbs(codec, &verb, NULL, 1) != B_OK) {
		dprintf("hda: cs4208: verb %#" B_PRIx32 " failed on widget %" B_PRIu32
			"\n", verbID | payload, nodeID);
	}
}


static void
set_amplifiers(hda_audio_group* audioGroup, bool on)
{
	hda_codec* codec = audioGroup->codec;
	uint32 nodeID = audioGroup->widget.node_id;

	send_verb(codec, nodeID, VID_SET_GPIO_DIR, CS4208_GPIO_DIRECTION);
	send_verb(codec, nodeID, VID_SET_GPIO_DATA,
		on ? CS4208_GPIO_SPEAKERS_ON : 0);
	send_verb(codec, nodeID, VID_SET_GPIO_EN, CS4208_GPIO_ENABLE);
}


/*!	Returns the format for the converter \a node to read a playback stream of
	the format \a streamFormat with.

	The analog converter plays nothing of a stream with 4 channels. As every
	frame holds the same stereo sample twice, it can read the stream as stereo
	with twice the rate. The data on the link is the same in both cases, so the
	stream itself keeps its format.
*/
static uint16
converter_format(uint32 node, uint16 streamFormat)
{
	if (node != CS4208_NODE_HEADPHONES
		|| (streamFormat & 0xf) != CS4208_SPEAKER_CHANNELS - 1) {
		return streamFormat;
	}

	return (streamFormat & ~0xf) | (1 << FORMAT_MULTIPLY_RATE_SHIFT)
		| (CS4208_HEADPHONE_CHANNELS - 1);
}


static uint32
get_verb(hda_codec* codec, uint32 nodeID, uint32 verbID)
{
	uint32 response = 0;
	if (hda_verb_read(codec, nodeID, verbID, &response) != B_OK) {
		dprintf("hda: cs4208: verb %#" B_PRIx32 " failed on widget %" B_PRIu32
			"\n", verbID, nodeID);
	}
	return response;
}


static uint32
read_coefficient(hda_codec* codec, uint32 index)
{
	send_verb(codec, CS4208_NODE_VENDOR, VID_SET_COEFFICIENT_INDEX, index);
	return get_verb(codec, CS4208_NODE_VENDOR, VID_GET_PROCESSING_COEFFICIENT);
}


static void
write_coefficient(hda_codec* codec, uint32 index, uint32 value)
{
	send_verb(codec, CS4208_NODE_VENDOR, VID_SET_COEFFICIENT_INDEX, index);
	send_verb(codec, CS4208_NODE_VENDOR, VID_SET_PROCESSING_COEFFICIENT,
		value);
}


static void
report_clock(hda_codec* codec, const char* when)
{
	uint32 status = read_coefficient(codec, MB8_COEF_CLOCK_STATUS);
	dprintf("hda: cs4208: %s: clock status %#" B_PRIx32 "%s\n", when, status,
		(status & MB8_CLOCK_FAULT) != 0
			? ", the speakers stay silent until the next power on" : "");
}


static void
enable_macbook10_speakers(hda_audio_group* audioGroup)
{
	hda_codec* codec = audioGroup->codec;

	send_verb(codec, audioGroup->widget.node_id, VID_SET_POWER_STATE, 0);
	send_verb(codec, CS4208_NODE_SPEAKERS, VID_SET_POWER_STATE, 0);
	send_verb(codec, CS4208_NODE_SPEAKERS, VID_SET_CONVERTER_CHANNEL_COUNT,
		CS4208_SPEAKER_CHANNELS - 1);
	send_verb(codec, CS4208_NODE_SPEAKERS, VID_SET_DIGITAL_CONVERTER_CONTROL2,
		CS4208_DIGITAL_CONTROL2);
	send_verb(codec, CS4208_NODE_SPEAKERS, VID_SET_DIGITAL_CONVERTER_CONTROL1,
		CS4208_DIGITAL_CONTROL1);
	send_verb(codec, CS4208_NODE_VENDOR, VID_SET_PROCESSING_STATE, 1);
	send_verb(codec, CS4208_NODE_SPEAKERS, CS4208_VID_TDM_CHANNELS,
		CS4208_SPEAKER_CHANNELS - 1);
}


/*!	Connects the playback stream to the speakers or the headphones. It must
	never be on both converters: the speakers would be silent. Called with
	sLock held.
*/
static void
connect_playback(hda_audio_group* audioGroup)
{
	hda_codec* codec = audioGroup->codec;
	hda_stream* stream = audioGroup->playback_stream;
	uint32 groupNode = audioGroup->widget.node_id;

	uint32 node = sHeadphones ? CS4208_NODE_HEADPHONES : CS4208_NODE_SPEAKERS;
	uint32 otherNode
		= sHeadphones ? CS4208_NODE_SPEAKERS : CS4208_NODE_HEADPHONES;
	uint16 format = converter_format(node,
		stream->Read16(HDAC_STREAM_FORMAT));

	send_verb(codec, otherNode, VID_SET_CONVERTER_STREAM_CHANNEL, 0);

	if (!hda_cs4208_is_macbook8(codec)) {
		send_verb(codec, node, VID_SET_CONVERTER_FORMAT, format);
		send_verb(codec, node, VID_SET_CONVERTER_STREAM_CHANNEL,
			stream->id << 4);
		if (!sHeadphones)
			enable_macbook10_speakers(audioGroup);
		set_amplifiers(audioGroup, !sHeadphones);
		return;
	}

	send_verb(codec, groupNode, VID_SET_GPIO_DATA,
		sHeadphones ? 0 : CS4208_GPIO_SPEAKERS_ON);

	send_verb(codec, node, VID_SET_POWER_STATE, 0);
	if (!sHeadphones) {
		uint32 control = get_verb(codec, node,
			VID_GET_DIGITAL_CONVERTER_CONTROL) & 0xff;
		if ((control & DIGITAL_CONVERTER_ENABLE) == 0) {
			send_verb(codec, node, VID_SET_DIGITAL_CONVERTER_CONTROL1,
				control | DIGITAL_CONVERTER_ENABLE);
		}
	}

	send_verb(codec, node, VID_SET_CONVERTER_STREAM_CHANNEL, stream->id << 4);
	if (get_verb(codec, node, VID_GET_CONVERTER_FORMAT) != format)
		send_verb(codec, node, VID_SET_CONVERTER_FORMAT, format);

	if (!sHeadphones) {
		send_verb(codec, node, VID_SET_CONVERTER_CHANNEL_COUNT,
			CS4208_SPEAKER_CHANNELS - 1);
		send_verb(codec, CS4208_PIN_SPEAKERS, VID_SET_PIN_WIDGET_CONTROL,
			PIN_ENABLE_OUTPUT);
		send_verb(codec, CS4208_NODE_VENDOR, CS4208_VID_TDM_CHANNELS,
			MB8_TDM_ENABLE);
	}
}


bool
hda_cs4208_is_macbook8(hda_codec* codec)
{
	return codec != NULL && codec->vendor_id == CIRRUS_VENDOR_ID
		&& codec->product_id == CS4208_PRODUCT_ID
		&& codec->subsystem_id == APPLE_MB8_1_SUBSYSTEM;
}


bool
hda_cs4208_has_digital_speakers(hda_codec* codec)
{
	return codec != NULL && codec->vendor_id == CIRRUS_VENDOR_ID
		&& codec->product_id == CS4208_PRODUCT_ID
		&& (codec->subsystem_id == APPLE_MB10_1_SUBSYSTEM
			|| codec->subsystem_id == APPLE_MB8_1_SUBSYSTEM);
}


bool
hda_cs4208_use_playback_widget(hda_codec* codec, uint32 nodeID)
{
	if (!hda_cs4208_has_digital_speakers(codec))
		return true;

	if (hda_cs4208_is_macbook8(codec)) {
		// The headphones are set up in hda_cs4208_init().
		return nodeID == CS4208_NODE_SPEAKERS || nodeID == CS4208_PIN_SPEAKERS;
	}

	return nodeID == CS4208_NODE_HEADPHONES || nodeID == CS4208_PIN_HEADPHONES
		|| nodeID == CS4208_NODE_SPEAKERS || nodeID == CS4208_PIN_SPEAKERS;
}


/*!	Whether \a nodeID may be set up to report a jack. */
bool
hda_cs4208_use_jack_widget(hda_codec* codec, uint32 nodeID)
{
	return !hda_cs4208_is_macbook8(codec) || nodeID == CS4208_PIN_HEADPHONES;
}


/*!	Called before the audio group \a audioGroupNode is looked at. */
void
hda_cs4208_init(hda_codec* codec, uint32 audioGroupNode)
{
	if (!hda_cs4208_is_macbook8(codec))
		return;

	report_clock(codec, "from the firmware");

	send_verb(codec, audioGroupNode, VID_SET_POWER_STATE, 0);
	send_verb(codec, CS4208_NODE_VENDOR, VID_SET_PROCESSING_STATE, 1);

	write_coefficient(codec, 0x22, 0x0080);
	write_coefficient(codec, 0x2a, 0x0000);
	write_coefficient(codec, 0x03, read_coefficient(codec, 0x03) & 0x0fff);
	write_coefficient(codec, 0x01, read_coefficient(codec, 0x01) & 0xfc00);
	for (size_t i = 0; i < B_COUNT_OF(kMacBook8Coefficients); i++) {
		write_coefficient(codec, kMacBook8Coefficients[i].index,
			kMacBook8Coefficients[i].value);
	}

	send_verb(codec, audioGroupNode, VID_SET_GPIOWAKE_EN, MB8_GPIO_WAKE);
	send_verb(codec, audioGroupNode, VID_SET_GPIO_DIR, MB8_GPIO_DIRECTION);
	send_verb(codec, audioGroupNode, VID_SET_GPIO_EN, MB8_GPIO_ENABLE);
	send_verb(codec, CS4208_NODE_VENDOR, CS4208_VID_TDM_CHANNELS,
		MB8_TDM_ENABLE);

	// Headphones, at 0 dB. The firmware leaves the pin powered down.
	send_verb(codec, CS4208_NODE_HEADPHONES, VID_SET_POWER_STATE, 0);
	send_verb(codec, CS4208_NODE_HEADPHONES, VID_SET_AMPLIFIER_GAIN_MUTE,
		AMP_SET_OUTPUT | AMP_SET_LEFT_CHANNEL | AMP_SET_RIGHT_CHANNEL | 0x7f);
	send_verb(codec, CS4208_PIN_HEADPHONES, VID_SET_AMPLIFIER_GAIN_MUTE,
		AMP_SET_OUTPUT | AMP_SET_LEFT_CHANNEL | AMP_SET_RIGHT_CHANNEL | 0x42);
	send_verb(codec, CS4208_PIN_HEADPHONES, VID_SET_POWER_STATE, 0);
	send_verb(codec, CS4208_PIN_HEADPHONES, VID_SET_PIN_WIDGET_CONTROL,
		PIN_ENABLE_HEAD_PHONE | PIN_ENABLE_OUTPUT);

	send_verb(codec, CS4208_PIN_SPEAKERS, VID_SET_CONNECTION_SELECT, 0);

	report_clock(codec, "set up");
}


/*!	Reads the headphone jack, and moves a running playback stream to the output
	to use.
*/
void
hda_cs4208_check_headphones(hda_audio_group* audioGroup)
{
	MutexLocker locker(sLock);

	bool present = (get_verb(audioGroup->codec, CS4208_PIN_HEADPHONES,
		VID_GET_PINSENSE) & PIN_SENSE_PRESENCE_DETECT) != 0;
	if (present == sHeadphones)
		return;

	dprintf("hda: cs4208: headphones %s\n",
		present ? "plugged in" : "unplugged");
	sHeadphones = present;
	if (sPlaying)
		connect_playback(audioGroup);
}


/*!	Called before the playback stream starts. The converter in use gets its
	format and stream here, not in hda_stream_setup_buffers().
*/
void
hda_cs4208_playback_start(hda_audio_group* audioGroup)
{
	hda_codec* codec = audioGroup->codec;
	if (!hda_cs4208_has_digital_speakers(codec))
		return;

	MutexLocker locker(sLock);
	connect_playback(audioGroup);
	sPlaying = true;
	if (hda_cs4208_is_macbook8(codec))
		report_clock(codec, "playing");
}


void
hda_cs4208_playback_stop(hda_audio_group* audioGroup)
{
	hda_codec* codec = audioGroup->codec;
	if (!hda_cs4208_has_digital_speakers(codec))
		return;

	MutexLocker locker(sLock);
	sPlaying = false;
	send_verb(codec, CS4208_NODE_SPEAKERS, VID_SET_CONVERTER_STREAM_CHANNEL, 0);
	send_verb(codec, CS4208_NODE_HEADPHONES, VID_SET_CONVERTER_STREAM_CHANNEL,
		0);
	if (!hda_cs4208_is_macbook8(codec))
		set_amplifiers(audioGroup, false);
}
