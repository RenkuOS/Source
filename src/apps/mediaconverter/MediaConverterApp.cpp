// Copyright 1999, Be Incorporated. All Rights Reserved.
// Copyright 2000-2004, Jun Suzuki. All Rights Reserved.
// Copyright 2007, Stephan Aßmus. All Rights Reserved.
// This file may be used under the terms of the Be Sample Code License.
#include "MediaConverterApp.h"

#include <inttypes.h>
#include <new>
#include <stdio.h>
#include <string.h>

#include <Alert.h>
#include <Catalog.h>
#include <fs_attr.h>
#include <Locale.h>
#include <MediaFile.h>
#include <MediaTrack.h>
#include <NumberFormat.h>
#include <Mime.h>
#include <Path.h>
#include <String.h>
#include <StringFormat.h>
#include <View.h>

#include "MediaConverterWindow.h"
#include "MediaEncoderWindow.h"
#include "MessageConstants.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "MediaConverter"


const char APP_SIGNATURE[] = "application/x-vnd.Haiku-MediaConverter";


static int32
progress_percent(bigtime_t time, bigtime_t start, bigtime_t stop)
{
	if (stop <= start)
		return 0;

	int64 percent = (time - start) * 100 / (stop - start);
	return (int32)max_c(0, min_c(100, percent));
}


MediaConverterApp::MediaConverterApp()
	:
	BApplication(APP_SIGNATURE),
	fWin(NULL),
	fConvertThreadID(-1),
	fConverting(false),
	fCancel(false),
	fDirectoryAlertShown(false),
	fMultiTrackAlertShown(false)
{
	// TODO: implement settings for window pos
	fWin = new MediaConverterWindow(BRect(50, 50, 520, 555));
}


MediaConverterApp::~MediaConverterApp()
{
	if (fConvertThreadID >= 0) {
		fCancel = true;
		status_t exitValue;
		wait_for_thread(fConvertThreadID, &exitValue);
	}
}


// #pragma mark -


void
MediaConverterApp::MessageReceived(BMessage *msg)
{
	switch (msg->what) {
		case FILE_LIST_CHANGE_MESSAGE:
			if (fWin->Lock()) {
				bool enable = fWin->CountSourceFiles() > 0;
				fWin->SetEnabled(enable, enable);
				fWin->Unlock();
			}
			break;

		case START_CONVERSION_MESSAGE:
			if (!fConverting)
				StartConverting();
			break;

		case CANCEL_CONVERSION_MESSAGE:
			fCancel = true;
			break;

		case CONVERSION_DONE_MESSAGE:
			fCancel = false;
			fConverting = false;
			BMessenger(fWin).SendMessage(msg);
			break;

		default:
			BApplication::MessageReceived(msg);
			break;
	}
}


void
MediaConverterApp::ReadyToRun()
{
	fWin->Show();
	fWin->PostMessage(INIT_FORMAT_MENUS);
}


void
MediaConverterApp::RefsReceived(BMessage* msg)
{
	entry_ref ref;
	int32 i = 0;
	BString errorFiles;
	int32 errors = 0;

	// from Open dialog or drag & drop

	while (msg->FindRef("refs", i++, &ref) == B_OK) {

		uint32 flags = 0; // B_MEDIA_FILE_NO_READ_AHEAD
		BMediaFile* file = new(std::nothrow) BMediaFile(&ref, flags);

		if (file == NULL || file->InitCheck() != B_OK) {
			errorFiles << ref.name << "\n";
			errors++;
			delete file;
			continue;
		}
		if (fWin->Lock()) {
			if (!fWin->AddSourceFile(file, ref))
				delete file;
			fWin->Unlock();
		}
	}

	if (errors) {
		BString alertText;
		static BStringFormat format(B_TRANSLATE("{0, plural, "
			"one{The file was not recognized as a supported media file:} "
			"other{# files were not recognized as supported media files:}}"));
		format.Format(alertText, errors);

		alertText << "\n" << errorFiles;
		BAlert* alert = new BAlert((errors > 1) ?
			B_TRANSLATE("Error loading files") :
			B_TRANSLATE("Error loading a file"),
			alertText.String(),	B_TRANSLATE("Continue"), NULL, NULL,
			B_WIDTH_AS_USUAL, B_STOP_ALERT);
		alert->Go();
	}
}


// #pragma mark -


bool
MediaConverterApp::IsConverting() const
{
	return fConverting;
}


void
MediaConverterApp::StartConverting()
{
	bool locked = fWin->Lock();

	if (locked && (fWin->CountSourceFiles() > 0)) {
		fConvertThreadID = spawn_thread(MediaConverterApp::_RunConvertEntry,
			"converter thread", B_LOW_PRIORITY, (void *)this);
		if (fConvertThreadID >= 0) {
			fConverting = true;
			fCancel = false;
			resume_thread(fConvertThreadID);
		}
	}

	if (locked) {
		fWin->Unlock();
	}
}


void
MediaConverterApp::SetStatusMessage(const char* message)
{
	if (fWin != NULL && fWin->Lock()) {
		fWin->SetStatusMessage(message);
		fWin->Unlock();
	}
}


// #pragma mark -

BEntry
MediaConverterApp::_CreateOutputFile(BDirectory directory,
	entry_ref* ref, media_file_format* outputFormat)
{
	// create output file name: the input's name with the format's extension
	BString baseName(ref->name);
	int32 extIndex = baseName.FindLast('.');
	if (extIndex > 0)
		baseName.Truncate(extIndex);

	BString extension;
	if (outputFormat->file_extension[0] != '\0')
		extension << "." << outputFormat->file_extension;

	BString name(baseName);
	name << extension;

	BEntry directoryEntry;
	directory.GetEntry(&directoryEntry);
	if (!directoryEntry.Exists()) {
		if (!fDirectoryAlertShown) {
			// once per run, it would be the same for every file
			fDirectoryAlertShown = true;
			BAlert* alert = new BAlert(B_TRANSLATE("Error"),
				B_TRANSLATE("Selected directory not found. "
					"Defaulting to /boot/home"),
				B_TRANSLATE("OK"));
			alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
			alert->Go(NULL);
		}
		directory.SetTo("/boot/home");
	}

	BEntry inEntry(ref);
	BEntry outEntry;

	if (inEntry.InitCheck() == B_OK) {
		// ensure that output name is unique; the number goes before the
		// extension, so the file keeps it
		for (int32 i = 1; directory.Contains(name.String()); i++) {
			name = baseName;
			name << " " << i << extension;
		}
		outEntry.SetTo(&directory, name.String());
	}

	return outEntry;
}


int32
MediaConverterApp::_RunConvertEntry(void* castToMediaConverterApp)
{
	MediaConverterApp* app = (MediaConverterApp*)castToMediaConverterApp;
	app->_RunConvert();
	return 0;
}


void
MediaConverterApp::_RunConvert()
{
	// The start and end times belong to the file that is selected
	entry_ref trimRef;
	bigtime_t trimStart = 0;
	bigtime_t trimEnd = 0;
	bool trim = false;
	int32 audioQuality = 75;
	int32 videoQuality = 75;

	if (fWin->Lock()) {
		trim = fWin->GetTrim(&trimRef, &trimStart, &trimEnd);
		audioQuality = fWin->AudioQuality();
		videoQuality = fWin->VideoQuality();
		fWin->Unlock();
	}

	fDirectoryAlertShown = false;
	fMultiTrackAlertShown = false;

	int32 srcIndex = 0;
	int32 failed = 0;

	while (!fCancel) {
		BMediaFile* inFile = NULL;
		entry_ref inRef;
		media_codec_info* audioCodec = NULL;
		media_codec_info* videoCodec = NULL;
		media_file_format* fileFormat = NULL;
		BDirectory directory;

		if (!fWin->Lock())
			break;
		status_t r = fWin->GetSourceFileAt(srcIndex, &inFile, &inRef);
		if (r == B_OK) {
			fWin->GetSelectedFormatInfo(&fileFormat, &audioCodec,
				&videoCodec);
			directory = fWin->OutputDirectory();
		}
		fWin->Unlock();

		if (r != B_OK) {
			// no more files
			break;
		}

		BEntry outEntry;
		if (fileFormat != NULL)
			outEntry = _CreateOutputFile(directory, &inRef, fileFormat);

		// display file name
		BPath path;
		BString name(inRef.name);
		if (outEntry.GetPath(&path) == B_OK)
			name = path.Leaf();

		BMediaFile* outFile = NULL;
		if (outEntry.InitCheck() == B_OK) {
			entry_ref outRef;
			outEntry.GetRef(&outRef);
			outFile = new(std::nothrow) BMediaFile(&outRef, fileFormat);
			if (outFile != NULL && outFile->InitCheck() != B_OK) {
				delete outFile;
				outFile = NULL;
			}
		}

		BString message(outFile != NULL
			? B_TRANSLATE("Output file '%filename' created")
			: B_TRANSLATE("Error creating '%filename'"));
		message.ReplaceAll("%filename", name);
		if (fWin->Lock()) {
			fWin->SetFileMessage(message.String());
			fWin->Unlock();
		}

		if (outFile != NULL) {
			bigtime_t start = 0;
			bigtime_t end = 0;
			if (trim && inRef == trimRef) {
				start = trimStart;
				end = trimEnd;
			}
			// _ConvertFile() deletes outFile
			r = _ConvertFile(inFile, outFile, audioCodec, videoCodec,
				audioQuality, videoQuality, start, end);
		} else
			r = B_ERROR;

		if (r == B_OK) {
			// set mime
			update_mime_info(path.Path(), false, false, false);
		} else if (outEntry.InitCheck() == B_OK) {
			// don't leave an incomplete file behind
			outEntry.Remove();
		}

		if (!fWin->Lock())
			break;
		if (r == B_OK) {
			fWin->RemoveSourceFile(srcIndex);
		} else {
			srcIndex++;
			if (r != B_CANCELED) {
				failed++;
				BString error(B_TRANSLATE("Error converting '%filename'"));
				error.ReplaceAll("%filename", inRef.name);
				fWin->SetStatusMessage(error.String());
			}
		}
		fWin->Unlock();
	}

	BMessage done(CONVERSION_DONE_MESSAGE);
	done.AddInt32("failed", failed);
	BMessenger(this).SendMessage(&done);
}


// #pragma mark -


status_t
MediaConverterApp::_ConvertFile(BMediaFile* inFile, BMediaFile* outFile,
	media_codec_info* audioCodec, media_codec_info* videoCodec,
	int32 audioQuality, int32 videoQuality,
	bigtime_t startDuration, bigtime_t endDuration)
{
	BMediaTrack* inVidTrack = NULL;
	BMediaTrack* inAudTrack = NULL;
	BMediaTrack* outVidTrack = NULL;
	BMediaTrack* outAudTrack = NULL;

	media_format inFormat;
	media_format outAudFormat;
	media_format outVidFormat;

	media_raw_audio_format* raf = NULL;
	media_raw_video_format* rvf = NULL;

	int32 width = -1;
	int32 height = -1;

	uint8* videoBuffer = NULL;
	uint8* audioBuffer = NULL;

	// gather the necessary format information and construct output tracks

	status_t ret = B_OK;
	bool multiTrack = false;

	BNumberFormat fNumberFormat;

	int32 tracks = inFile->CountTracks();
	for (int32 i = 0; i < tracks && (!outAudTrack || !outVidTrack); i++) {
		BMediaTrack* inTrack = inFile->TrackAt(i);
		inFormat.Clear();
		inTrack->EncodedFormat(&inFormat);
		if (inFormat.IsAudio() && (audioCodec != NULL)) {
			if (outAudTrack != NULL) {
				multiTrack = true;
				continue;
			}
			inAudTrack = inTrack;
			outAudFormat.Clear();
			outAudFormat.type = B_MEDIA_RAW_AUDIO;
			raf = &(outAudFormat.u.raw_audio);
			inTrack->DecodedFormat(&outAudFormat);

			audioBuffer = new uint8[raf->buffer_size];
//			audioFrameSize = (raf->format & media_raw_audio_format::B_AUDIO_SIZE_MASK)
//			audioFrameSize = (raf->format & 0xf) * raf->channel_count;
			outAudTrack = outFile->CreateTrack(&outAudFormat, audioCodec);

			// Negociate the format with the inTrack again in case the codec
			// made some changes to it...
			inTrack->DecodedFormat(&outAudFormat);

			if (outAudTrack != NULL) {
				if (outAudTrack->SetQuality(audioQuality / 100.0f) != B_OK
					&& fWin->Lock()) {
					fWin->SetAudioQualityLabel(
						B_TRANSLATE("Audio quality not supported"));
					fWin->Unlock();
				}
			} else {
				SetStatusMessage(B_TRANSLATE("Error creating track."));
				ret = B_ERROR;
				break;
			}

		} else if (inFormat.IsVideo() && (videoCodec != NULL)) {
			if (outVidTrack != NULL) {
				multiTrack = true;
				continue;
			}
			inVidTrack = inTrack;
			width = (int32)inFormat.Width();
			height = (int32)inFormat.Height();

			// construct desired decoded video format
			outVidFormat.Clear();
			outVidFormat.type = B_MEDIA_RAW_VIDEO;
			rvf = &(outVidFormat.u.raw_video);
			rvf->last_active = (uint32)(height - 1);
			rvf->orientation = B_VIDEO_TOP_LEFT_RIGHT;
			rvf->display.format = B_RGB32;
			rvf->display.bytes_per_row = 4 * width;
			rvf->display.line_width = width;
			rvf->display.line_count = height;

			inVidTrack->DecodedFormat(&outVidFormat);

			if (rvf->display.format == B_RGBA32) {
				printf("fixing color space (B_RGBA32 -> B_RGB32)");
				rvf->display.format = B_RGB32;
			}
			// Transfer the display aspect ratio.
			if (inFormat.type == B_MEDIA_ENCODED_VIDEO) {
				rvf->pixel_width_aspect
					= inFormat.u.encoded_video.output.pixel_width_aspect;
				rvf->pixel_height_aspect
					= inFormat.u.encoded_video.output.pixel_height_aspect;
			} else {
				rvf->pixel_width_aspect
					= inFormat.u.raw_video.pixel_width_aspect;
				rvf->pixel_height_aspect
					= inFormat.u.raw_video.pixel_height_aspect;
			}

			videoBuffer = new (std::nothrow) uint8[height
				* rvf->display.bytes_per_row];
			outVidTrack = outFile->CreateTrack(&outVidFormat, videoCodec);

			if (outVidTrack != NULL) {
				// DLM Added to use 3ivx Parameter View
				const char* videoQualitySupport = NULL;
				BView* encoderView = outVidTrack->GetParameterView();
				if (encoderView) {
					MediaEncoderWindow* encoderWin
						= new MediaEncoderWindow(BRect(50, 50, 520, 555),
							encoderView);
					encoderWin->Go();
						// blocks until the window is quit

					// The quality setting is ignored by the 3ivx encoder if the
					// view was displayed, but this method is the trigger to
					// read all the parameter settings
					outVidTrack->SetQuality(videoQuality / 100.0f);

					// We can now delete the encoderView created for us by the
					// encoder
					delete encoderView;
					encoderView = NULL;

					videoQualitySupport
						= B_TRANSLATE("Video using parameters form settings");
				} else if (outVidTrack->SetQuality(videoQuality / 100.0f)
					>= B_OK) {
					videoQualitySupport
						= B_TRANSLATE("Video quality not supported");
				}

				if (videoQualitySupport && fWin->Lock()) {
					fWin->SetVideoQualityLabel(videoQualitySupport);
					fWin->Unlock();
				}
			} else {
				SetStatusMessage(B_TRANSLATE("Error creating video."));
				ret = B_ERROR;
				break;
			}
		} else {
			//  didn't do anything with the track
			SetStatusMessage(
				B_TRANSLATE("Input file not recognized as Audio or Video"));
			inFile->ReleaseTrack(inTrack);
		}
	}

	if (!outVidTrack && !outAudTrack) {
		printf("MediaConverterApp::_ConvertFile() - no tracks found!\n");
		ret = B_ERROR;
	}

	if (multiTrack && !fMultiTrackAlertShown) {
		// once per run, not for every file of a batch
		fMultiTrackAlertShown = true;
		BAlert* alert = new BAlert(B_TRANSLATE("Multi-track file detected"),
		B_TRANSLATE("The file has multiple audio or video tracks, only the first one of each will "
			"be converted."),
		B_TRANSLATE("Understood"), NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go(NULL);
			// don't stop the conversion until the user clicks it
	}

	if (fCancel) {
		// don't have any video or audio tracks here, or cancelled
		printf("MediaConverterApp::_ConvertFile()"
				" - user canceled before transcoding\n");
		ret = B_CANCELED;
	}

	if (ret == B_OK)
		ret = outFile->CommitHeader();

	if (ret < B_OK) {
		if (inVidTrack != NULL)
			inFile->ReleaseTrack(inVidTrack);
		if (inAudTrack != NULL)
			inFile->ReleaseTrack(inAudTrack);
		delete[] audioBuffer;
		delete[] videoBuffer;
		delete outFile;
		return ret;
	}

	// this is where you would call outFile->AddCopyright(...)

	int64 framesRead;
	media_header mh;
	int32 lastPercent, currPercent;
	BString status;

	if (endDuration != 0 && endDuration <= startDuration) {
		// not a valid range: convert the whole file
		startDuration = 0;
		endDuration = 0;
	}

	// read video from source and write to destination, if necessary
	if (outVidTrack != NULL) {
		lastPercent = -1;
		bigtime_t stop = endDuration > 0 ? endDuration : inVidTrack->Duration();
		// This goes to the key frame before the start time. The frames up to
		// the start time are decoded, but not written. Seek also for a start
		// time of 0: the track may have been read already.
		bigtime_t seekTime = startDuration;
		inVidTrack->SeekToTime(&seekTime);

		// Read until the end of the track: CountFrames() is only an
		// estimate for some formats.
		for (int64 i = 0; !fCancel; i += framesRead) {
			ret = inVidTrack->ReadFrames(videoBuffer, &framesRead, &mh);
			if (ret == B_LAST_BUFFER_ERROR) {
				ret = B_OK;
				break;
			}
			if (ret != B_OK) {
				fprintf(stderr, "Error reading video frame %" B_PRId64 ": %s\n", i, strerror(ret));
				status.SetToFormat(B_TRANSLATE("Error read video frame %" B_PRId64), i);
				SetStatusMessage(status.String());

				break;
			}
			if (endDuration > 0 && mh.start_time >= endDuration)
				break;
			if (mh.start_time < startDuration)
				continue;

			if ((ret = outVidTrack->WriteFrames(videoBuffer, framesRead,
					mh.u.encoded_video.field_flags)) != B_OK) {
				fprintf(stderr, "Error writing video frame %" B_PRId64 ": %s\n", i, strerror(ret));
				status.SetToFormat(B_TRANSLATE("Error writing video frame %" B_PRId64), i);
				SetStatusMessage(status.String());

				break;
			}
			currPercent = progress_percent(mh.start_time, startDuration, stop);
			if (currPercent > lastPercent) {
				lastPercent = currPercent;
				BString data;
				double percentValue = (double)currPercent;

				if (fNumberFormat.FormatPercent(data, percentValue / 100) != B_OK) {
					data.SetToFormat("%" B_PRId32 "%%", currPercent);
				}

				status.SetToFormat(B_TRANSLATE("Writing video track: %s complete"), data.String());
				SetStatusMessage(status.String());
			}
		}
		outVidTrack->Flush();
		inFile->ReleaseTrack(inVidTrack);
	}

	// the audio track must not hide an error of the video track
	status_t videoResult = ret;

	// read audio from source and write to destination, if necessary
	if (outAudTrack != NULL) {
		lastPercent = -1;
		bigtime_t stop = endDuration > 0 ? endDuration : inAudTrack->Duration();
		bigtime_t seekTime = startDuration;
		inAudTrack->SeekToTime(&seekTime);

		// To cut at the start and end times inside a buffer
		size_t frameSize = (raf->format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK) * raf->channel_count;
		double framesPerMicrosecond = raf->frame_rate / 1000000.0;

		for (int64 i = 0; !fCancel; i += framesRead) {
			ret = inAudTrack->ReadFrames(audioBuffer, &framesRead, &mh);
			if (ret == B_LAST_BUFFER_ERROR) {
				ret = B_OK;
				break;
			}
			if (ret != B_OK) {
				fprintf(stderr, "Error reading audio frames: %s\n", strerror(ret));
				status.SetToFormat(B_TRANSLATE("Error read audio frame %" B_PRId64), i);
				SetStatusMessage(status.String());

				break;
			}
			if (endDuration > 0 && mh.start_time >= endDuration)
				break;

			int64 first = 0;
			int64 count = framesRead;
			if (mh.start_time < startDuration) {
				first = (int64)((startDuration - mh.start_time)
					* framesPerMicrosecond);
			}
			if (endDuration > 0) {
				int64 last = (int64)((endDuration - mh.start_time)
					* framesPerMicrosecond);
				if (last < count)
					count = last;
			}
			if (first >= count)
				continue;

			if ((ret = outAudTrack->WriteFrames(audioBuffer + first * frameSize,
				count - first)) != B_OK) {
				fprintf(stderr, "Error writing audio frames: %s\n",	strerror(ret));
				status.SetToFormat(B_TRANSLATE("Error writing audio frame %" B_PRId64), i);
				SetStatusMessage(status.String());

				break;
			}
			currPercent = progress_percent(mh.start_time, startDuration, stop);
			if (currPercent > lastPercent) {
				lastPercent = currPercent;
				BString data;
				double percentValue = (double)currPercent;

				if (fNumberFormat.FormatPercent(data, percentValue / 100) != B_OK) {
					data.SetToFormat("%" B_PRId32 "%%", currPercent);
				}

				status.SetToFormat(B_TRANSLATE("Writing audio track: %s complete"), data.String());
				SetStatusMessage(status.String());
			}
		}
		outAudTrack->Flush();
		inFile->ReleaseTrack(inAudTrack);

	}

	status_t closeResult = outFile->CloseFile();
	delete outFile;

	delete[] videoBuffer;
	delete[] audioBuffer;

	if (ret == B_OK)
		ret = closeResult;
	if (videoResult != B_OK)
		ret = videoResult;
	if (ret == B_OK && fCancel) {
		// the file is incomplete
		ret = B_CANCELED;
	}

	return ret;
}


// #pragma mark -


int
main(int, char **)
{
	MediaConverterApp app;
	app.Run();

	return 0;
}
