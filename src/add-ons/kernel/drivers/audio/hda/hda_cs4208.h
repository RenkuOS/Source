/*
 * Copyright 2026, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef HDA_CS4208_H
#define HDA_CS4208_H


#include "driver.h"


//!	Support for the Cirrus Logic CS4208 as the 12" MacBook uses it, with
//	speaker amplifiers on one of its digital outputs.

bool		hda_cs4208_has_digital_speakers(hda_codec* codec);
bool		hda_cs4208_is_macbook8(hda_codec* codec);
bool		hda_cs4208_use_playback_widget(hda_codec* codec, uint32 nodeID);
bool		hda_cs4208_use_jack_widget(hda_codec* codec, uint32 nodeID);

void		hda_cs4208_init(hda_codec* codec, uint32 audioGroupNode);
void		hda_cs4208_check_headphones(hda_audio_group* audioGroup);

void		hda_cs4208_playback_start(hda_audio_group* audioGroup);
void		hda_cs4208_playback_stop(hda_audio_group* audioGroup);


#endif	// HDA_CS4208_H
