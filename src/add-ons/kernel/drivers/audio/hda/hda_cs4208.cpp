/*
 * Copyright 2026, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	The Cirrus Logic CS4208 in the 12" MacBook (MacBook10,1, subsystem
	106b:6600).

	The headphone jack is an ordinary analog output. The speakers are not:
	their amplifiers are fed by the digital converter 0x0a through pin 0x1d,
	with four channels at 44.1 kHz, and are switched on by a GPIO.

	The values here come from the leifliddy/macbook12-audio-driver project,
	which traced them from macOS. It is GPL; only facts were taken from it,
	no code. There is no public datasheet that we know of.
*/


#include "hda_cs4208.h"

#include "hda_codec_defs.h"


#define CIRRUS_VENDOR_ID				0x1013
#define CS4208_PRODUCT_ID				0x4208
#define APPLE_MB10_1_SUBSYSTEM			0x106b6600

#define CS4208_NODE_HEADPHONES			0x02
#define CS4208_NODE_SPEAKERS			0x0a
#define CS4208_PIN_HEADPHONES			0x10
#define CS4208_PIN_SPEAKERS				0x1d
#define CS4208_NODE_VENDOR				0x24

#define CS4208_VID_TDM_CHANNELS			0x7f000

#define CS4208_SPEAKER_CHANNELS			4
#define CS4208_DIGITAL_CONTROL1			0x11	// enabled, non-copyright
#define CS4208_DIGITAL_CONTROL2			0x01	// category

#define CS4208_GPIO_DIRECTION			0x31
#define CS4208_GPIO_ENABLE				0x37
#define CS4208_GPIO_SPEAKERS_ON			0x01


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


bool
hda_cs4208_has_digital_speakers(hda_codec* codec)
{
	return codec != NULL && codec->vendor_id == CIRRUS_VENDOR_ID
		&& codec->product_id == CS4208_PRODUCT_ID
		&& codec->subsystem_id == APPLE_MB10_1_SUBSYSTEM;
}


bool
hda_cs4208_use_playback_widget(hda_codec* codec, uint32 nodeID)
{
	if (!hda_cs4208_has_digital_speakers(codec))
		return true;

	return nodeID == CS4208_NODE_HEADPHONES || nodeID == CS4208_PIN_HEADPHONES
		|| nodeID == CS4208_NODE_SPEAKERS || nodeID == CS4208_PIN_SPEAKERS;
}


/*!	Called once the converters have their format and stream. Whether the
	speaker pin is enabled is up to the headphone detection.
*/
void
hda_cs4208_playback_start(hda_audio_group* audioGroup)
{
	hda_codec* codec = audioGroup->codec;
	if (!hda_cs4208_has_digital_speakers(codec))
		return;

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

	set_amplifiers(audioGroup, true);
}


void
hda_cs4208_playback_stop(hda_audio_group* audioGroup)
{
	if (hda_cs4208_has_digital_speakers(audioGroup->codec))
		set_amplifiers(audioGroup, false);
}
