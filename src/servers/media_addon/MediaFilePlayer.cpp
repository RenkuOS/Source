/*
 * Copyright (c) 2004, Marcus Overhagen <marcus@overhagen.de>. All rights reserved.
 * Copyright (c) 2007, Jérôme Duval. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "MediaFilePlayer.h"

#include <Application.h>
#include <MediaFiles.h>
#include <Message.h>
#include <ObjectList.h>

#include <MediaSounds.h>

#include <stdlib.h>
#include <string.h>

static const size_t kDefaultMediaPlayerBufferSize = 4096;
static const size_t kMaxMediaPlayerBufferSize = 256 * 1024;


BObjectList<MediaFilePlayer> list;


MediaFilePlayer*
FindMediaFilePlayer(MediaFilePlayer* player, void* media_name)
{
	if (strcmp(player->Name(), (const char*)media_name) == 0)
		return player;
	return NULL;
}


void
PlayMediaFile(const char* media_type, const char* media_name)
{
	entry_ref ref;
	if (BMediaFiles().GetRefFor(media_type, media_name, &ref) != B_OK
		|| !BEntry(&ref).Exists())
		return;

	MediaFilePlayer* player = list.EachElement(FindMediaFilePlayer,
		(void*)media_name);

	if (player != NULL) {
		if (*(player->Ref()) == ref) {
			player->Restart();
			return;
		}

		list.RemoveItem(player);
		delete player;
		player = NULL;
	}

	if (player == NULL) {
		player = new MediaFilePlayer(media_type, media_name, &ref);
		if (player->InitCheck() == B_OK)
			list.AddItem(player);
		else
			delete player;
	}
}


void
StopIdleMediaFile(const char* media_name)
{
	if (media_name == NULL)
		return;

	MediaFilePlayer* player = list.EachElement(FindMediaFilePlayer,
		(void*)media_name);
	if (player != NULL && !player->IsPlaying())
		player->Stop();
}



MediaFilePlayer::MediaFilePlayer(const char* media_type,
	const char* media_name, entry_ref* ref)
	:
	fName(media_name),
	fInitCheck(B_ERROR),
	fRef(*ref),
	fSoundPlayer(NULL),
	fPlayTrack(NULL),
	fStopPosted(0)
{
	fPlayFile = new BMediaFile(&fRef);
	fInitCheck = fPlayFile->InitCheck();
	if (fInitCheck != B_OK)
		return;

	fPlayFormat.Clear();

	for (int i=0; i < fPlayFile->CountTracks(); i++) {
		BMediaTrack* track = fPlayFile->TrackAt(i);
		if (track == NULL)
			continue;
		fPlayFormat.type = B_MEDIA_RAW_AUDIO;
		fPlayFormat.u.raw_audio.buffer_size = kDefaultMediaPlayerBufferSize;
		if ((track->DecodedFormat(&fPlayFormat) == B_OK)
			&& (fPlayFormat.type == B_MEDIA_RAW_AUDIO)) {
			const media_raw_audio_format& raw = fPlayFormat.u.raw_audio;
			size_t sampleSize = raw.format
				& media_raw_audio_format::B_AUDIO_SIZE_MASK;
			if (raw.frame_rate > 0 && raw.channel_count > 0 && sampleSize > 0
				&& raw.buffer_size > 0
				&& raw.buffer_size <= kMaxMediaPlayerBufferSize) {
				fPlayTrack = track;
				break;
			}
		}
		fPlayFile->ReleaseTrack(track);
	}

	if (fPlayTrack == NULL) {
		fInitCheck = B_BAD_VALUE;
		return;
	}

	fSoundPlayer = new BSoundPlayer(&fPlayFormat.u.raw_audio,
		media_name, PlayFunction, NULL, this);

	fInitCheck = fSoundPlayer->InitCheck();
	if (fInitCheck != B_OK)
		return;

	if (fSoundPlayer->Format().buffer_size
			< fPlayFormat.u.raw_audio.buffer_size) {
		fInitCheck = B_BAD_VALUE;
		return;
	}

	fSoundPlayer->SetHasData(true);
	fSoundPlayer->Start();
}


MediaFilePlayer::~MediaFilePlayer()
{
	delete fSoundPlayer;
	delete fPlayFile;
}


status_t
MediaFilePlayer::InitCheck()
{
	return fInitCheck;
}


const char*
MediaFilePlayer::Name()
{
	return fName;
}


const entry_ref*
MediaFilePlayer::Ref()
{
	return &fRef;
}


bool
MediaFilePlayer::IsPlaying()
{
	return (fSoundPlayer != NULL && fSoundPlayer->HasData());
}

void
MediaFilePlayer::Restart()
{
	fSoundPlayer->Stop();
	int64 frame = 0;
	fPlayTrack->SeekToFrame(&frame);
	atomic_set(&fStopPosted, 0);
	fSoundPlayer->SetHasData(true);
	fSoundPlayer->Start();
}


void
MediaFilePlayer::Stop()
{
	fSoundPlayer->Stop();
}


void
MediaFilePlayer::PlayFunction(void* cookie, void* buffer,
	size_t size, const media_raw_audio_format& format)
{
	MediaFilePlayer* player = (MediaFilePlayer*)cookie;
	uint8 silence = format.format == media_raw_audio_format::B_AUDIO_UCHAR
		? 0x80 : 0;

	int64 frames = 0;
	status_t status = size >= player->fPlayFormat.u.raw_audio.buffer_size
		? player->fPlayTrack->ReadFrames(buffer, &frames)
		: B_BUFFER_OVERFLOW;

	if (status != B_OK || frames <= 0) {
		memset(buffer, silence, size);
		player->fSoundPlayer->SetHasData(false);
		if (atomic_test_and_set(&player->fStopPosted, 1, 0) == 0
			&& be_app != NULL) {
			BMessage stopMsg(kMsgStopIdleMediaPlayer);
			if (stopMsg.AddString(MEDIA_NAME_KEY, player->fName) == B_OK)
				be_app->PostMessage(&stopMsg);
		}
		return;
	}

	size_t sampleSize = format.format
		& media_raw_audio_format::B_AUDIO_SIZE_MASK;
	if (sampleSize > 0 && format.channel_count > 0
		&& format.channel_count <= size / sampleSize) {
		size_t frameSize = sampleSize * format.channel_count;
		if ((uint64)frames <= size / frameSize) {
			size_t bytesRead = (size_t)frames * frameSize;
			if (bytesRead < size)
				memset((uint8*)buffer + bytesRead, silence, size - bytesRead);
		}
	}
}
