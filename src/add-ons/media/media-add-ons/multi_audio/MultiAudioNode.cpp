/*
 * Copyright (c) 2002, 2003 Jerome Duval (jerome.duval@free.fr)
 * Distributed under the terms of the MIT License.
 */


//! Media add-on for drivers that use the multi audio interface


#include "MultiAudioNode.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Autolock.h>
#include <Buffer.h>
#include <BufferGroup.h>
#include <Catalog.h>
#include <ParameterWeb.h>
#include <String.h>

#include <Referenceable.h>

#include "MultiAudioUtility.h"
#ifdef DEBUG
#	define PRINTING
#endif
#include "debug.h"
#include "Resampler.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "MultiAudio"

#define PARAMETER_ID_INPUT_FREQUENCY	1
#define PARAMETER_ID_OUTPUT_FREQUENCY	2
#define PARAMETER_ID_BUFFER_FRAMES		3

// The buffer lengths offered besides the driver's default, in frames. Shorter
// buffers mean less latency and more wake-ups; the driver rounds a request to
// what its hardware can do. One step between each doubling up to 512, three
// from there. These are the lengths asked for: a driver that answers
// B_MULTI_GET_BUFFER_FRAMES (usb_audio) has the menu show what
// it runs for each instead. usb_audio rounds a high-speed request down to
// whole milliseconds, at least one (48 frames at 48 kHz: 64 runs 48, 640
// runs 624), and caps it so its transfers fit the host controller's
// schedule: 1152 frames at 48 kHz, its default (Stream::_HighSpeedPackets()).
static const uint32 kBufferFrameChoices[] = {64, 128, 192, 256, 384, 512,
	640, 768, 896, 1024, 1280, 1536, 1792, 2048};

// Only these drivers get the choice: they round a request to a length their
// hardware runs. hda passes any length straight to the controller. On an
// Intel HDA controller with an ALC663 codec at 192 kHz, 128 frames (0.67 ms)
// stopped its interrupts, so the node waited for the next buffer forever, and
// 256 frames (1.33 ms) played distorted with 2 or 4 buffers, while 512
// frames at 192 kHz and every length from 128 frames at 48 kHz (2.7 ms)
// played cleanly, changed live too. Every other driver keeps its own default,
// as before.
static const char* const kBufferFramesDrivers[] = {"/dev/audio/hmulti/usb/"};


// How long \a frames last at \a rate, for the buffer size menu: "24 ms" for a
// whole number of milliseconds, which is what usb_audio runs, else to a
// tenth ("1.5 ms").
static BString
buffer_duration(uint32 frames, float rate)
{
	double ms = frames * 1000.0 / rate;
	double whole = floor(ms + 0.5);
	BString text;
	if (fabs(ms - whole) < 0.001)
		text.SetToFormat(B_TRANSLATE("%.0f ms"), whole);
	else
		text.SetToFormat(B_TRANSLATE("%.1f ms"), ms);
	return text;
}


// "; capture 768" when capture runs \a record frames per buffer and not the
// \a playback frames of the item; empty when they are the same, or the
// device does not record or cannot say.
static BString
capture_note(uint32 record, uint32 playback)
{
	BString text;
	if (record != 0 && record != playback)
		text.SetToFormat(B_TRANSLATE("; capture %" B_PRIu32), record);
	return text;
}


static bool
offers_buffer_frames(const char* path)
{
	for (size_t i = 0; i < B_COUNT_OF(kBufferFramesDrivers); i++) {
		size_t length = strlen(kBufferFramesDrivers[i]);
		if (strncmp(path, kBufferFramesDrivers[i], length) == 0)
			return true;
	}
	return false;
}

// Depth of the per-input buffer queue (see node_input). Sized to absorb the
// burstiest arrival cadence observed (~3 buffers at once) with one to spare.
static const int32 kInputQueueDepth = 4;


// Bytes in one device record buffer for a capture output of this format.
// Each output carries only its own channels, so this must use the output's
// channel count: sizing it for the whole device (all input channels) made a
// 2-channel output of a 4-channel device advertise twice the frames it fills,
// and the unfilled half was delivered as silence.
static size_t
record_buffer_bytes(uint32 frames, const media_format& format)
{
	return frames * (format.u.raw_audio.format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK)
		* format.u.raw_audio.channel_count;
}


// The same for a playback input: a producer sends its own channels only. The
// node used to give every input the length of a stereo buffer, so a mono
// input asked for twice the frames a buffer plays, and every buffer a mono
// producer sent was refused as the wrong size.
static size_t
playback_buffer_bytes(uint32 frames, const media_format& format)
{
	return record_buffer_bytes(frames, format);
}


// The left channel of every stereo pair. A channel of a stereo bus with one of
// these starts a bus port of its own (a stereo pair); any other joins the bus
// before it. Only B_CHANNEL_LEFT used to count, so a quad device labelled
// front L/R + rear L/R, both stereo buses (the Hercules DJ Console RMX, USB
// channel config 0x33), became one 4-channel bus: the system mixer played its
// stereo into both pairs, and the rear pair could not be chosen as an output.
static const uint32 kStereoPairLeft = B_CHANNEL_LEFT | B_CHANNEL_REARLEFT
	| B_CHANNEL_FRONT_LEFT_CENTER | B_CHANNEL_SIDE_LEFT
	| B_CHANNEL_TOP_FRONT_LEFT | B_CHANNEL_TOP_BACK_LEFT;


// This represents a hardware output.
class node_input {
public:
	node_input(media_input& input, media_format preferredFormat);
	~node_input();

	int32				fChannelId;
	int32				fPort;
		// index in fInputPorts
	bool				fClock;
		// this jack's exchanges drive the time source, connected or not
	media_input			fInput;
	media_format 		fPreferredFormat;
	media_format		fFormat;

	volatile uint32		fBufferCycle;
	int32				fOldBufferCycle;
	// Buffer queue between the (asynchronous) arrival path and the
	// (hardware-paced) exchange beat. A single slot forces a phase race:
	// producers that deliver buffers in bursts (~3 buffers after ~30 ms gaps)
	// or right on the beat boundary lose one arrival and zero-fill one beat
	// per overflow/underflow pair, a stable cycle that silences up to ~25% of
	// all buffers. A queue deep enough to absorb the bursts plays any arrival
	// cadence with the correct average rate cleanly. The beat empties it into
	// fRing at every exchange, so it adds no latency: when a buffer plays is
	// set by its start time alone.
	// Single producer (arrival path writes fQueueTail), single consumer (the
	// exchange beat writes fQueueHead); atomic_set/get order the accesses.
	BBuffer*			fQueue[kInputQueueDepth];
	int32				fQueueHead;
	int32				fQueueTail;
	Resampler			*fResampler;

	// Playback ring, in the device's sample format, fFormat's channels
	// interleaved. Frame f of the performance timeline lives at f % fRingFrames
	// (a power of two). The exchange beat writes the queued buffers into it
	// at their start times and plays each slot from it; nothing else touches
	// it while the output thread runs.
	uint8*				fRing;
	uint32				fRingFrames;
	int64				fNextWriteFrame;
		// where the last buffer written ended; -1 when there is none
	int64				fLoopOffset;
		// for our own capture played back here: how many frames later than
		// recorded it plays (see _WriteToRing()); -1 until the first buffer
};


// This represents a hardware input.
class node_output {
public:
	node_output(media_output& output, media_format preferredFormat);
	~node_output();

	int32				fChannelId;
	int32				fPort;
		// index in fOutputPorts
	media_output		fOutput;
	media_format 		fPreferredFormat;

	BBufferGroup*		fBufferGroup;
	bool 				fOutputEnabled;
	uint64 				fSamplesSent;
	volatile uint32 	fBufferCycle;
	int32				fOldBufferCycle;
	Resampler*			fResampler;
	int64				fRecordEnd;
		// device frame count at the end of the last record buffer sent

	// Recorded buffers on their way to the record sender thread. The output
	// thread resamples each one in here and moves on; the sender gets a
	// BBuffer and sends it. BBufferGroup::RequestBuffer() takes the Media
	// Kit's SharedBufferList lock, shared by every team and taken with no
	// timeout: called from the output thread it blocked for up to 1.4 s
	// under load (HaikuBox, 2026-11-20), and playback stopped with it.
	static const int32	kStageSlots = 16;
	static const size_t	kStageSlotSize = 32768;
	uint8*				fStage;
	bigtime_t			fStageTime[kStageSlots];
	int32				fStageHead;		// slots filled (output thread)
	int32				fStageTail;		// slots sent (sender thread)
	int32				fStageDrops;	// slots lost: the ring was full
};


struct FrameRateChangeCookie : public BReferenceable {
	float	oldFrameRate;
	uint32	id;
	uint32	oldBufferFrames;	// for PARAMETER_ID_BUFFER_FRAMES
};


struct sample_rate_info {
	uint32		multiAudioRate;
	const char*	name;
};


static const sample_rate_info kSampleRateInfos[] = {
	{B_SR_8000,		"8000"},
	{B_SR_11025,	"11025"},
	{B_SR_12000,	"12000"},
	{B_SR_16000,	"16000"},
	{B_SR_22050,	"22050"},
	{B_SR_24000,	"24000"},
	{B_SR_32000,	"32000"},
	{B_SR_44100,	"44100"},
	{B_SR_48000,	"48000"},
	{B_SR_64000,	"64000"},
	{B_SR_88200,	"88200"},
	{B_SR_96000,	"96000"},
	{B_SR_176400,	"176400"},
	{B_SR_192000,	"192000"},
	{B_SR_384000,	"384000"},
	{B_SR_1536000,	"1536000"},
	{}
};


const char* kMultiControlString[] = {
	"NAME IS ATTACHED",
	B_TRANSLATE("Output"), B_TRANSLATE("Input"), B_TRANSLATE("Setup"),
	B_TRANSLATE("Tone control"), B_TRANSLATE("Extended Setup"),
	B_TRANSLATE("Enhanced Setup"), B_TRANSLATE("Master"), B_TRANSLATE("Beep"),
	B_TRANSLATE("Phone"), B_TRANSLATE("Mic"), B_TRANSLATE("Line"),
	B_TRANSLATE("CD"), B_TRANSLATE("Video"), B_TRANSLATE("Aux"),
	B_TRANSLATE("Wave"), B_TRANSLATE("Gain"), B_TRANSLATE("Level"),
	B_TRANSLATE("Volume"), B_TRANSLATE("Mute"), B_TRANSLATE("Enable"),
	B_TRANSLATE("Stereo mix"), B_TRANSLATE("Mono mix"),
	B_TRANSLATE("Output stereo mix"), B_TRANSLATE("Output mono mix"),
	B_TRANSLATE("Output bass"), B_TRANSLATE("Output treble"),
	B_TRANSLATE("Output 3D center"), B_TRANSLATE("Output 3D depth"),
	B_TRANSLATE("Headphones"), B_TRANSLATE("SPDIF")
};


//	#pragma mark -


node_input::node_input(media_input& input, media_format preferredFormat)
{
	CALLED();
	fInput = input;
	fPreferredFormat = preferredFormat;
	fChannelId = 0;
	fPort = -1;
	fClock = false;
	fBufferCycle = 1;
	fOldBufferCycle = -1;
	for (int32 i = 0; i < kInputQueueDepth; i++)
		fQueue[i] = NULL;
	fQueueHead = 0;
	fQueueTail = 0;
	fResampler = NULL;
	fRing = NULL;
	fRingFrames = 0;
	fNextWriteFrame = -1;
	fLoopOffset = -1;
}


node_input::~node_input()
{
	CALLED();
	free(fRing);
	delete fResampler;
}


//	#pragma mark -


node_output::node_output(media_output& output, media_format preferredFormat)
	:
	fBufferGroup(NULL),
	fOutputEnabled(true)
{
	CALLED();
	fOutput = output;
	fPreferredFormat = preferredFormat;
	fChannelId = 0;
	fPort = -1;
	fSamplesSent = 0;
	fBufferCycle = 1;
	fOldBufferCycle = -1;
	fResampler = NULL;
	fRecordEnd = -1;
	fStage = (uint8*)malloc(kStageSlots * kStageSlotSize);
	fStageHead = 0;
	fStageTail = 0;
	fStageDrops = 0;
}


node_output::~node_output()
{
	CALLED();
	delete fResampler;
	free(fStage);
}


//	#pragma mark -


MultiAudioNode::MultiAudioNode(BMediaAddOn* addon, const char* name,
		MultiAudioDevice* device, int32 internalID, BMessage* config)
	:
	BMediaNode(name),
	BBufferConsumer(B_MEDIA_RAW_AUDIO),
	BBufferProducer(B_MEDIA_RAW_AUDIO),
	BMediaEventLooper(),
	fBufferLock("multi audio buffers"),
	fRecordLock("multi audio record"),
	fSenderThread(-1),
	fSenderSem(-1),
	fQuitSender(0),
	fRecycleHead(0),
	fRecycleTail(0),
	fInputPorts(NULL),
	fInputPortCount(0),
	fOutputPorts(NULL),
	fOutputPortCount(0),
	fNextInputId(0),
	fNextOutputId(0),
	fActiveOutputs(0),
	fPlayFrame(-1),
	fQuitThread(0),
	fThread(-1),
	fDeviceGone(0),
	fPluggedIn(false),
	fQuitPresence(0),
	fPresenceThread(-1),
	fDevice(device),
	fWeb(NULL),
	fBufferLabelsRate(0),
	fBufferLabelsInputRate(0),
	fBufferLabelsDefault(0),
	fConfig()
{
	CALLED();
	fInitStatus = B_NO_INIT;

	if (!device)
		return;

	fAddOn = addon;
	fId = internalID;

	if (fDevice->Description().output_channel_count > 0) {
		// initialize our preferred format objects
		fOutputPreferredFormat.type = B_MEDIA_RAW_AUDIO;
		fOutputPreferredFormat.u.raw_audio.format
			= MultiAudio::convert_to_media_format(
				fDevice->FormatInfo().output.format);
		fOutputPreferredFormat.u.raw_audio.valid_bits
			= MultiAudio::convert_to_valid_bits(
				fDevice->FormatInfo().output.format);
		fOutputPreferredFormat.u.raw_audio.channel_count = 2;
		fOutputPreferredFormat.u.raw_audio.frame_rate
			= MultiAudio::convert_to_sample_rate(fDevice->FormatInfo().output.rate);
			// measured in Hertz
		fOutputPreferredFormat.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;

		if (fOutputPreferredFormat.u.raw_audio.format != 0) {
			AddNodeKind(B_PHYSICAL_OUTPUT);

			// we'll use the consumer's preferred buffer size, if any
			fOutputPreferredFormat.u.raw_audio.buffer_size
				= fDevice->BufferList().return_playback_buffer_size
					* (fOutputPreferredFormat.u.raw_audio.format
							& media_raw_audio_format::B_AUDIO_SIZE_MASK)
					* fOutputPreferredFormat.u.raw_audio.channel_count;
		}
	}

	if (fDevice->Description().input_channel_count > 0) {
		// initialize our preferred format objects
		fInputPreferredFormat.type = B_MEDIA_RAW_AUDIO;
		fInputPreferredFormat.u.raw_audio.format
			= MultiAudio::convert_to_media_format(
				fDevice->FormatInfo().input.format);
		fInputPreferredFormat.u.raw_audio.valid_bits
			= MultiAudio::convert_to_valid_bits(fDevice->FormatInfo().input.format);
		fInputPreferredFormat.u.raw_audio.channel_count
			= fDevice->Description().input_channel_count;
		fInputPreferredFormat.u.raw_audio.frame_rate
			= MultiAudio::convert_to_sample_rate(fDevice->FormatInfo().input.rate);
			// measured in Hertz
		fInputPreferredFormat.u.raw_audio.byte_order = B_MEDIA_HOST_ENDIAN;

		if (fInputPreferredFormat.u.raw_audio.format != 0) {
			AddNodeKind(B_PHYSICAL_INPUT);

			// we'll use the consumer's preferred buffer size, if any
			fInputPreferredFormat.u.raw_audio.buffer_size
				= fDevice->BufferList().return_record_buffer_size
					* (fInputPreferredFormat.u.raw_audio.format
							& media_raw_audio_format::B_AUDIO_SIZE_MASK)
					* fInputPreferredFormat.u.raw_audio.channel_count;
		}
	}

	if (config != NULL) {
		fConfig = *config;
		PRINT_OBJECT(*config);
	}

	fInitStatus = B_OK;
}


MultiAudioNode::~MultiAudioNode()
{
	CALLED();
	fAddOn->GetConfigurationFor(this, NULL);

	_StopOutputThread();
	_StopPresenceWatch();
	BMediaEventLooper::Quit();

	delete[] fInputPorts;
	delete[] fOutputPorts;
}


status_t
MultiAudioNode::InitCheck() const
{
	CALLED();
	return fInitStatus;
}


void
MultiAudioNode::GetFlavor(flavor_info* info, int32 id)
{
	CALLED();
	if (info == NULL)
		return;

	info->flavor_flags = 0;
	info->possible_count = 1;
		// one flavor at a time
	info->in_format_count = 0;
		// no inputs
	info->in_formats = 0;
	info->out_format_count = 0;
		// no outputs
	info->out_formats = 0;
	info->internal_id = id;

	info->name = const_cast<char*>("MultiAudioNode Node");
	info->info = const_cast<char*>("The MultiAudioNode node outputs to "
		"multi_audio drivers.");
	info->kinds = B_BUFFER_CONSUMER | B_BUFFER_PRODUCER | B_TIME_SOURCE
		| B_PHYSICAL_OUTPUT | B_PHYSICAL_INPUT | B_CONTROLLABLE;
	info->in_format_count = 1;
		// 1 input
	media_format* inFormats = new media_format[info->in_format_count];
	GetFormat(&inFormats[0]);
	info->in_formats = inFormats;

	info->out_format_count = 1;
		// 1 output
	media_format* outFormats = new media_format[info->out_format_count];
	GetFormat(&outFormats[0]);
	info->out_formats = outFormats;
}


void
MultiAudioNode::GetFormat(media_format* format)
{
	CALLED();
	if (format == NULL)
		return;

	format->type = B_MEDIA_RAW_AUDIO;
	format->require_flags = B_MEDIA_MAUI_UNDEFINED_FLAGS;
	format->deny_flags = B_MEDIA_MAUI_UNDEFINED_FLAGS;
	format->u.raw_audio = media_raw_audio_format::wildcard;
}


//#pragma mark - BMediaNode


BMediaAddOn*
MultiAudioNode::AddOn(int32* _internalID) const
{
	CALLED();
	// BeBook says this only gets called if we were in an add-on.
	if (fAddOn != 0 && _internalID != NULL)
		*_internalID = fId;

	return fAddOn;
}


void
MultiAudioNode::Preroll()
{
	CALLED();
	// TODO: Performance opportunity
	BMediaNode::Preroll();
}


status_t
MultiAudioNode::HandleMessage(int32 message, const void* data, size_t size)
{
	CALLED();
	return BMediaEventLooper::HandleMessage(message, data, size);
}


void
MultiAudioNode::NodeRegistered()
{
	CALLED();

	if (fInitStatus != B_OK) {
		ReportError(B_NODE_IN_DISTRESS);
		return;
	}

	// The ports (see channel_port). First the buses, grouped from the
	// driver's channel designations as before: their jacks keep the ids and
	// names they always had ("output 0" is id 0), so a saved default output
	// channel still finds its jack, and they are listed first because the
	// media server looks for that jack among the first ten free inputs only.
	// Then a port of its own for each channel of a bus of two or more, so
	// every channel can be wired by itself. The first jack of port p has id p.
	const multi_description& description = fDevice->Description();
	int32 outputChannels = description.output_channel_count;
	int32 inputChannels = description.input_channel_count;

	int32 inputCapacity = 2 * outputChannels;
	int32 outputCapacity = 2 * inputChannels;
	fInputPorts = new(std::nothrow) channel_port[inputCapacity];
	fOutputPorts = new(std::nothrow) channel_port[outputCapacity];
	if (fInputPorts == NULL || fOutputPorts == NULL) {
		ReportError(B_NODE_IN_DISTRESS);
		return;
	}

	int32 currentId = 0;
	for (int32 i = 0; i < outputChannels; i++) {
		if (fInputPortCount == 0
			|| (description.channels[i].designations & B_CHANNEL_MONO_BUS) != 0
			|| ((description.channels[currentId].designations
					& B_CHANNEL_STEREO_BUS) != 0
				&& ((description.channels[i].designations
						& kStereoPairLeft) != 0
					|| (description.channels[i].designations
						& B_CHANNEL_STEREO_BUS) == 0))
			|| ((description.channels[currentId].designations
					& B_CHANNEL_SURROUND_BUS) != 0
				&& ((description.channels[i].designations
						& B_CHANNEL_LEFT) != 0
					|| (description.channels[i].designations
						& B_CHANNEL_SURROUND_BUS) == 0))) {
			PRINT(("NodeRegistered(): creating an input for %" B_PRIi32 "\n",
				i));
			PRINT(("%" B_PRId32 "\t%d\t0x%" B_PRIx32 "\t0x%" B_PRIx32 "\n",
				description.channels[i].channel_id,
				description.channels[i].kind,
				description.channels[i].designations,
				description.channels[i].connectors));

			char name[B_MEDIA_NAME_LENGTH];
			snprintf(name, sizeof(name), "output %" B_PRId32, fInputPortCount);
			_AddPort(fInputPorts, inputCapacity, fInputPortCount,
				description.channels[i].channel_id, 1, name);
			currentId = i;
		} else {
			PRINT(("NodeRegistered(): adding a channel\n"));
			fInputPorts[fInputPortCount - 1].channelCount++;
		}
	}
	int32 buses = fInputPortCount;
	for (int32 bus = 0; bus < buses; bus++) {
		if (fInputPorts[bus].channelCount < 2)
			continue;
		for (int32 i = 0; i < fInputPorts[bus].channelCount; i++) {
			int32 channelId = fInputPorts[bus].channelId + i;
			char name[B_MEDIA_NAME_LENGTH];
			snprintf(name, sizeof(name), "playback %" B_PRId32, channelId + 1);
			_AddPort(fInputPorts, inputCapacity, fInputPortCount, channelId,
				1, name);
		}
	}

	currentId = 0;
	for (int32 i = outputChannels; i < outputChannels + inputChannels; i++) {
		if (fOutputPortCount == 0
			|| (description.channels[i].designations & B_CHANNEL_MONO_BUS) != 0
			|| ((description.channels[currentId].designations
					& B_CHANNEL_STEREO_BUS) != 0
				&& ((description.channels[i].designations
						& kStereoPairLeft) != 0
					|| (description.channels[i].designations
						& B_CHANNEL_STEREO_BUS) == 0))
			|| ((description.channels[currentId].designations
					& B_CHANNEL_SURROUND_BUS) != 0
				&& ((description.channels[i].designations
						& B_CHANNEL_LEFT) != 0
					|| (description.channels[i].designations
						& B_CHANNEL_SURROUND_BUS) == 0))) {
			PRINT(("NodeRegistered(): creating an output for %" B_PRIi32 "\n",
				i));
			PRINT(("%" B_PRId32 "\t%d\t0x%" B_PRIx32 "\t0x%" B_PRIx32 "\n",
				description.channels[i].channel_id,
				description.channels[i].kind,
				description.channels[i].designations,
				description.channels[i].connectors));

			char name[B_MEDIA_NAME_LENGTH];
			snprintf(name, sizeof(name), "input %" B_PRId32, fOutputPortCount);
			_AddPort(fOutputPorts, outputCapacity, fOutputPortCount,
				description.channels[i].channel_id, 1, name);
			currentId = i;
		} else {
			PRINT(("NodeRegistered(): adding a channel\n"));
			fOutputPorts[fOutputPortCount - 1].channelCount++;
		}
	}
	buses = fOutputPortCount;
	for (int32 bus = 0; bus < buses; bus++) {
		if (fOutputPorts[bus].channelCount < 2)
			continue;
		for (int32 i = 0; i < fOutputPorts[bus].channelCount; i++) {
			int32 channelId = fOutputPorts[bus].channelId + i;
			char name[B_MEDIA_NAME_LENGTH];
			snprintf(name, sizeof(name), "capture %" B_PRId32,
				channelId - outputChannels + 1);
			_AddPort(fOutputPorts, outputCapacity, fOutputPortCount,
				channelId, 1, name);
		}
	}

	// The first jack of each port. The first bus's jack drives the time
	// source, as the jack of channel 0 did.
	for (int32 port = 0; port < fInputPortCount; port++) {
		node_input* input = _AddInput(port, port);
		if (input == NULL || !fInputs.AddItem(input)) {
			delete input;
			break;
		}
		input->fClock = port == 0;
	}
	fNextInputId = fInputPortCount;

	for (int32 port = 0; port < fOutputPortCount; port++) {
		node_output* output = _AddOutput(port, port);
		if (output == NULL || !fOutputs.AddItem(output)) {
			delete output;
			break;
		}
	}
	fNextOutputId = fOutputPortCount;

	// Set up our parameter web
	fWeb = MakeParameterWeb();
	SetParameterWeb(fWeb);

	// Apply configuration
#ifdef PRINTING
	bigtime_t start = system_time();
#endif

	int32 index = 0;
	int32 parameterID = 0;
	const void *data;
	ssize_t size;
	while (fConfig.FindInt32("parameterID", index, &parameterID) == B_OK) {
		if (fConfig.FindData("parameterData", B_RAW_TYPE, index, &data, &size)
				== B_OK) {
			SetParameterValue(parameterID, TimeSource()->Now(), data, size);
		}
		index++;
	}

	PRINT(("apply configuration in: %" B_PRIdBIGTIME "\n",
		system_time() - start));

	SetPriority(B_REAL_TIME_PRIORITY);
	Run();

	if (fPluggedIn)
		_ReportDevicePresence(true);
}


status_t
MultiAudioNode::RequestCompleted(const media_request_info& info)
{
	CALLED();

	if (info.what != media_request_info::B_REQUEST_FORMAT_CHANGE)
		return B_OK;

	FrameRateChangeCookie* cookie
		= (FrameRateChangeCookie*)info.user_data;
	if (cookie == NULL)
		return B_OK;

	BReference<FrameRateChangeCookie> cookieReference(cookie, true);

	// if the request failed, we reset the frame rate
	if (info.status != B_OK) {
		if (cookie->id == PARAMETER_ID_INPUT_FREQUENCY) {
			_SetNodeInputFrameRate(cookie->oldFrameRate);
			if (fDevice->Description().output_rates & B_SR_SAME_AS_INPUT)
				_SetNodeOutputFrameRate(cookie->oldFrameRate);
		} else if (cookie->id == PARAMETER_ID_OUTPUT_FREQUENCY)
			_SetNodeOutputFrameRate(cookie->oldFrameRate);
		else if (cookie->id == PARAMETER_ID_BUFFER_FRAMES
			&& fDevice->BufferFrames() != cookie->oldBufferFrames) {
			// A producer refused the new length and keeps sending the old
			// one. Go back to it, and ask the producers that did switch to
			// switch back. Only once per change: the device is back on the
			// old length when a second refusal arrives.
			fprintf(stderr, "multi_audio: a producer refused the new buffer "
				"length, keeping %" B_PRIu32 " frames\n",
				cookie->oldBufferFrames);
			if (_SetNodeBufferFrames(cookie->oldBufferFrames) == B_OK)
				_RequestInputFormats(NULL, info.source);
			_UpdateBufferFramesLabels();
			return B_OK;
		}

		// TODO: If we have multiple connections, we should request to change
		// the format back!
		_UpdateBufferFramesLabels();
	}

	return B_OK;
}


void
MultiAudioNode::SetTimeSource(BTimeSource* timeSource)
{
	CALLED();
}


//	#pragma mark - BBufferConsumer


status_t
MultiAudioNode::AcceptFormat(const media_destination& dest,
	media_format* format)
{
	CALLED();

	// Check to make sure the format is okay, then remove
	// any wildcards corresponding to our requirements.
	if (format == NULL)
		return B_BAD_VALUE;

	node_input *channel = _FindInput(dest);
	if (channel == NULL)
		return B_MEDIA_BAD_DESTINATION;

	if (!format_is_compatible(*format, channel->fPreferredFormat))
		return B_MEDIA_BAD_FORMAT;

	format->SpecializeTo(&channel->fPreferredFormat);
	return B_OK;
}


status_t
MultiAudioNode::GetNextInput(int32* cookie, media_input* _input)
{
	CALLED();
	if (_input == NULL)
		return B_BAD_VALUE;

	if (*cookie >= fInputs.CountItems() || *cookie < 0)
		return B_BAD_INDEX;

	node_input* channel = (node_input*)fInputs.ItemAt(*cookie);
	*_input = channel->fInput;
	*cookie += 1;
	PRINT(("input.format: %" B_PRIu32 "\n",
		channel->fInput.format.u.raw_audio.format));
	return B_OK;
}


void
MultiAudioNode::DisposeInputCookie(int32 cookie)
{
	CALLED();
	// nothing to do since our cookies are just integers
}


void
MultiAudioNode::BufferReceived(BBuffer* buffer)
{
	//CALLED();
	switch (buffer->Header()->type) {
		/*case B_MEDIA_PARAMETERS:
			{
			status_t status = ApplyParameterData(buffer->Data(),buffer->SizeUsed());
			if (status != B_OK) {
				fprintf(stderr,"ApplyParameterData in MultiAudioNode::BufferReceived failed\n");
			}
			buffer->Recycle();
			}
			break;*/
		case B_MEDIA_RAW_AUDIO:
			if ((buffer->Flags() & BBuffer::B_SMALL_BUFFER) != 0) {
				fprintf(stderr, "NOT IMPLEMENTED: B_SMALL_BUFFER in "
					"MultiAudioNode::BufferReceived\n");
				// TODO: implement this part
				buffer->Recycle();
			} else {
				media_timed_event event(buffer->Header()->start_time,
					BTimedEventQueue::B_HANDLE_BUFFER, buffer,
					BTimedEventQueue::B_RECYCLE_BUFFER);
				status_t status = EventQueue()->AddEvent(event);
				if (status != B_OK) {
					fprintf(stderr, "EventQueue()->AddEvent(event) in "
						"MultiAudioNode::BufferReceived failed\n");
					buffer->Recycle();
				}
			}
			break;
		default:
			fprintf(stderr, "unexpected buffer type in "
				"MultiAudioNode::BufferReceived\n");
			buffer->Recycle();
			break;
	}
}


void
MultiAudioNode::ProducerDataStatus(const media_destination& forWhom,
	int32 status, bigtime_t atPerformanceTime)
{
	node_input* channel = _FindInput(forWhom);
	if (channel == NULL) {
		fprintf(stderr, "invalid destination received in "
			"MultiAudioNode::ProducerDataStatus\n");
		return;
	}

	media_timed_event event(atPerformanceTime, BTimedEventQueue::B_DATA_STATUS,
		&channel->fInput, BTimedEventQueue::B_NO_CLEANUP, status, 0, NULL);
	EventQueue()->AddEvent(event);
}


status_t
MultiAudioNode::GetLatencyFor(const media_destination& forWhom,
	bigtime_t* _latency, media_node_id* _timeSource)
{
	CALLED();
	if (_latency == NULL || _timeSource == NULL)
		return B_BAD_VALUE;

	node_input* channel = _FindInput(forWhom);
	if (channel == NULL)
		return B_MEDIA_BAD_DESTINATION;

	// The control loop hands a buffer on EventLatency() plus its scheduling
	// latency before the buffer's start time, as in the system mixer.
	*_latency = EventLatency() + SchedulingLatency();
	*_timeSource = TimeSource()->ID();
	return B_OK;
}


status_t
MultiAudioNode::Connected(const media_source& producer,
	const media_destination& where, const media_format& with_format,
	media_input* out_input)
{
	CALLED();
	if (out_input == 0) {
		fprintf(stderr, "<- B_BAD_VALUE\n");
		return B_BAD_VALUE;
	}

	node_input* channel = _FindInput(where);
	if (channel == NULL) {
		fprintf(stderr, "<- B_MEDIA_BAD_DESTINATION\n");
		return B_MEDIA_BAD_DESTINATION;
	}

	if (with_format.u.raw_audio.frame_rate <= 0
		|| with_format.u.raw_audio.channel_count <= 0
		|| ((with_format.u.raw_audio.format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK) == 0))
		return B_BAD_VALUE;

	_UpdateInternalLatency(with_format);

	// record the agreed upon values
	BAutolock locker(fBufferLock);
	_AllocateRing(*channel);
	channel->fInput.source = producer;
	channel->fInput.format = with_format;
	*out_input = channel->fInput;

	// so that the next connection to this port finds a free jack
	_KeepOneFreeInput(channel->fPort);

	_RunWhileInUse();
	return B_OK;
}


void
MultiAudioNode::Disconnected(const media_source& producer,
	const media_destination& where)
{
	CALLED();

	node_input* channel = _FindInput(where);
	if (channel == NULL || channel->fInput.source != producer)
		return;

	channel->fInput.source = media_source::null;
	channel->fInput.format = channel->fPreferredFormat;

	BAutolock locker(fBufferLock);
	// Silence the channels nothing else plays into; another jack of the same
	// port or of an overlapping bus keeps its own.
	for (uint32 i = 0; i < channel->fFormat.u.raw_audio.channel_count; i++) {
		int32 id = channel->fChannelId + i;
		if (!_ChannelFed(id, channel))
			_SilenceChannel(id);
	}
	_ClearRing(*channel);
	//GetFormat(&channel->fInput.format);

	// may delete channel
	_KeepOneFreeInput(channel->fPort);

	_StopWhenUnused();
}


status_t
MultiAudioNode::FormatChanged(const media_source& producer,
	const media_destination& consumer, int32 change_tag,
	const media_format& format)
{
	CALLED();

	node_input* channel = _FindInput(consumer);

	if (channel==NULL) {
		fprintf(stderr, "<- B_MEDIA_BAD_DESTINATION\n");
		return B_MEDIA_BAD_DESTINATION;
	}
	if (channel->fInput.source != producer)
		return B_MEDIA_BAD_SOURCE;

	return B_ERROR;
}


status_t
MultiAudioNode::SeekTagRequested(const media_destination& destination,
	bigtime_t targetTime, uint32 flags, media_seek_tag* _seekTag,
	bigtime_t* _taggedTime, uint32* _flags)
{
	CALLED();
	return BBufferConsumer::SeekTagRequested(destination, targetTime, flags,
		_seekTag, _taggedTime, _flags);
}


//	#pragma mark - BBufferProducer


status_t
MultiAudioNode::FormatSuggestionRequested(media_type type, int32 /*quality*/,
	media_format* format)
{
	// FormatSuggestionRequested() is not necessarily part of the format
	// negotiation process; it's simply an interrogation -- the caller
	// wants to see what the node's preferred data format is, given a
	// suggestion by the caller.
	CALLED();

	if (format == NULL) {
		fprintf(stderr, "\tERROR - NULL format pointer passed in!\n");
		return B_BAD_VALUE;
	}

	// this is the format we'll be returning (our preferred format)
	*format = fInputPreferredFormat;

	// a wildcard type is okay; we can specialize it
	if (type == B_MEDIA_UNKNOWN_TYPE)
		type = B_MEDIA_RAW_AUDIO;

	// we only support raw audio
	if (type != B_MEDIA_RAW_AUDIO)
		return B_MEDIA_BAD_FORMAT;

	return B_OK;
}


status_t
MultiAudioNode::FormatProposal(const media_source& output, media_format* format)
{
	// FormatProposal() is the first stage in the BMediaRoster::Connect()
	// process.  We hand out a suggested format, with wildcards for any
	// variations we support.
	CALLED();

	// is this a proposal for our select output?
	node_output* channel = _FindOutput(output);
	if (channel == NULL) {
		fprintf(stderr, "MultiAudioNode::FormatProposal returning "
			"B_MEDIA_BAD_SOURCE\n");
		return B_MEDIA_BAD_SOURCE;
	}

	// We only support floating-point raw audio, so we always return that,
	// but we supply an error code depending on whether we found the proposal
	// acceptable.
	media_type requestedType = format->type;
	*format = channel->fPreferredFormat;
	if (requestedType != B_MEDIA_UNKNOWN_TYPE
		&& requestedType != B_MEDIA_RAW_AUDIO) {
		fprintf(stderr, "MultiAudioNode::FormatProposal returning "
			"B_MEDIA_BAD_FORMAT\n");
		return B_MEDIA_BAD_FORMAT;
	}
	// raw audio or wildcard type, either is okay by us
	return B_OK;
}


status_t
MultiAudioNode::FormatChangeRequested(const media_source& source,
	const media_destination& destination, media_format* format,
	int32* _deprecated_)
{
	CALLED();

	// we don't support any other formats, so we just reject any format changes.
	return B_ERROR;
}


status_t
MultiAudioNode::GetNextOutput(int32* cookie, media_output* _output)
{
	CALLED();

	if (*cookie < fOutputs.CountItems() && *cookie >= 0) {
		node_output* channel = (node_output*)fOutputs.ItemAt(*cookie);
		*_output = channel->fOutput;
		*cookie += 1;
		return B_OK;
	}
	return B_BAD_INDEX;
}


status_t
MultiAudioNode::DisposeOutputCookie(int32 cookie)
{
	CALLED();
	// do nothing because we don't use the cookie for anything special
	return B_OK;
}


status_t
MultiAudioNode::SetBufferGroup(const media_source& forSource,
	BBufferGroup* newGroup)
{
	CALLED();

	// is this our output?
	node_output* channel = _FindOutput(forSource);
	if (channel == NULL) {
		fprintf(stderr, "MultiAudioNode::SetBufferGroup returning "
			"B_MEDIA_BAD_SOURCE\n");
		return B_MEDIA_BAD_SOURCE;
	}

	// Are we being passed the buffer group we're already using?
	BAutolock recordLocker(fRecordLock);
	if (newGroup == channel->fBufferGroup)
		return B_OK;

	// Ahh, someone wants us to use a different buffer group.  At this point
	// we delete the one we are using and use the specified one instead.
	// If the specified group is NULL, we need to recreate one ourselves, and
	// use *that*.  Note that if we're caching a BBuffer that we requested
	// earlier, we have to Recycle() that buffer *before* deleting the buffer
	// group, otherwise we'll deadlock waiting for that buffer to be recycled!
	delete channel->fBufferGroup;
		// waits for all buffers to recycle
	if (newGroup != NULL) {
		// we were given a valid group; just use that one from now on
		channel->fBufferGroup = newGroup;
	} else {
		// we were passed a NULL group pointer; that means we construct
		// our own buffer group to use from now on
		size_t size = channel->fOutput.format.u.raw_audio.buffer_size;
		int32 count = _RecordBufferCount();
		BBufferGroup* group = new BBufferGroup(size, count);
		if (group == NULL || group->InitCheck() != B_OK) {
			delete group;
			fprintf(stderr, "MultiAudioNode::SetBufferGroup failed to"
				"instantiate a new group.\n");
			return B_ERROR;
		}
		channel->fBufferGroup = group;
	}

	return B_OK;
}


status_t
MultiAudioNode::PrepareToConnect(const media_source& what,
	const media_destination& where, media_format* format,
	media_source* source, char* name)
{
	CALLED();

	// is this our output?
	node_output* channel = _FindOutput(what);
	if (channel == NULL) {
		fprintf(stderr, "MultiAudioNode::PrepareToConnect returning "
			"B_MEDIA_BAD_SOURCE\n");
		return B_MEDIA_BAD_SOURCE;
	}

	// are we already connected?
	if (channel->fOutput.destination != media_destination::null)
		return B_MEDIA_ALREADY_CONNECTED;

	// Allow buffer sizes other than our preferred one.
	media_format compatible = channel->fPreferredFormat;
	compatible.u.raw_audio.buffer_size
		= media_raw_audio_format::wildcard.buffer_size;

	if (!format_is_compatible(*format, compatible))
		return B_MEDIA_BAD_FORMAT;

	format->SpecializeTo(&channel->fPreferredFormat);

	// Now reserve the connection, and return information about it
	channel->fOutput.destination = where;
	channel->fOutput.format = *format;

	*source = channel->fOutput.source;
	strlcpy(name, channel->fOutput.name, B_MEDIA_NAME_LENGTH);
	return B_OK;
}


void
MultiAudioNode::Connect(status_t error, const media_source& source,
	const media_destination& destination, const media_format& format,
	char* name)
{
	CALLED();

	// is this our output?
	node_output* channel = _FindOutput(source);
	if (channel == NULL) {
		fprintf(stderr, "MultiAudioNode::Connect returning (cause: "
			"B_MEDIA_BAD_SOURCE)\n");
		return;
	}

	// If something earlier failed, Connect() might still be called, but with
	// a non-zero error code.  When that happens we simply unreserve the
	// connection and do nothing else.
	if (error != B_OK) {
		channel->fOutput.destination = media_destination::null;
		channel->fOutput.format = channel->fPreferredFormat;
		return;
	}

	// Okay, the connection has been confirmed.  Record the destination and
	// format that we agreed on, and report our connection name again.
	channel->fOutput.destination = destination;
	channel->fOutput.format = format;
	strlcpy(name, channel->fOutput.name, B_MEDIA_NAME_LENGTH);
	fActiveOutputs++;

	// A new consumer starts from the current cycle. The output thread keeps
	// running while nothing is connected (a FireWire device always does), so
	// the last cycle of an earlier connection is stale: compared with it, the
	// first cycle can be taken for one already sent and held back.
	channel->fOldBufferCycle = -1;
	channel->fRecordEnd = -1;

	// reset our buffer duration, etc. to avoid later calculations
	bigtime_t duration = channel->fOutput.format.u.raw_audio.buffer_size * 10000
		/ ((channel->fOutput.format.u.raw_audio.format
				& media_raw_audio_format::B_AUDIO_SIZE_MASK)
			* channel->fOutput.format.u.raw_audio.channel_count)
		/ ((int32)(channel->fOutput.format.u.raw_audio.frame_rate / 100));

	SetBufferDuration(duration);

	// Now that we're connected, we can determine our downstream latency.
	// Do so, then make sure we get our events early enough.
	// Asking our own port from its own thread would wait for ourselves
	// until the roster gives up, so our own playback is asked directly.
	media_node_id id;
	if (channel->fOutput.destination.port == ControlPort())
		GetLatencyFor(channel->fOutput.destination, &fLatency, &id);
	else
		FindLatencyFor(channel->fOutput.destination, &fLatency, &id);
	PRINT(("\tdownstream latency = %" B_PRIdBIGTIME "\n", fLatency));

	fInternalLatency = BufferDuration();
	PRINT(("\tbuffer-filling took %" B_PRIdBIGTIME " usec on this machine\n",
		fInternalLatency));
	//SetEventLatency(fLatency + fInternalLatency);

	// Set up the buffer group for our connection, as long as nobody handed us
	// a buffer group (via SetBufferGroup()) prior to this.  That can happen,
	// for example, if the consumer calls SetOutputBuffersFor() on us from
	// within its Connected() method.
	if (channel->fBufferGroup == NULL)
		_AllocateBuffers(*channel);

	// so that the next connection to this port finds a free jack
	_KeepOneFreeOutput(channel->fPort);

	_StartOutputThreadIfNeeded();
	_RunWhileInUse();
}


void
MultiAudioNode::Disconnect(const media_source& what,
	const media_destination& where)
{
	CALLED();

	// is this our output?
	node_output* channel = _FindOutput(what);
	if (channel == NULL) {
		fprintf(stderr, "MultiAudioNode::Disconnect() returning (cause: "
			"B_MEDIA_BAD_SOURCE)\n");
		return;
	}

	// Make sure that our connection is the one being disconnected
	if (where == channel->fOutput.destination
		&& what == channel->fOutput.source) {
		channel->fOutput.destination = media_destination::null;
		channel->fOutput.format = channel->fPreferredFormat;
		BAutolock recordLocker(fRecordLock);
		delete channel->fBufferGroup;
		channel->fBufferGroup = NULL;
		fActiveOutputs--;

		// may delete channel
		_KeepOneFreeOutput(channel->fPort);

		_StopWhenUnused();
	} else {
		fprintf(stderr, "\tDisconnect() called with wrong source/destination ("
			"%" B_PRId32 "/%" B_PRId32 "), ours is (%" B_PRId32 "/%" B_PRId32
			")\n", what.id, where.id, channel->fOutput.source.id,
			channel->fOutput.destination.id);
	}
}


void
MultiAudioNode::LateNoticeReceived(const media_source& what, bigtime_t howMuch,
	bigtime_t performanceTime)
{
	CALLED();

	// is this our output?
	node_output* channel = _FindOutput(what);
	if (channel == NULL)
		return;

	// If we're late, we need to catch up.  Respond in a manner appropriate
	// to our current run mode.
	if (RunMode() == B_RECORDING) {
		// A hardware capture node can't adjust; it simply emits buffers at
		// appropriate points.  We (partially) simulate this by not adjusting
		// our behavior upon receiving late notices -- after all, the hardware
		// can't choose to capture "sooner"....
	} else if (RunMode() == B_INCREASE_LATENCY) {
		// We're late, and our run mode dictates that we try to produce buffers
		// earlier in order to catch up.  This argues that the downstream nodes
		// are not properly reporting their latency, but there's not much we can
		// do about that at the moment, so we try to start producing buffers
		// earlier to compensate.
		fInternalLatency += howMuch;
		SetEventLatency(fLatency + fInternalLatency);

		fprintf(stderr, "\tincreasing latency to %" B_PRIdBIGTIME"\n",
			fLatency + fInternalLatency);
	} else {
		// The other run modes dictate various strategies for sacrificing data
		// quality in the interests of timely data delivery.  The way *we* do
		// this is to skip a buffer, which catches us up in time by one buffer
		// duration.
		/*size_t nSamples = fOutput.format.u.raw_audio.buffer_size / sizeof(float);
		mSamplesSent += nSamples;*/

		fprintf(stderr, "\tskipping a buffer to try to catch up\n");
	}
}


void
MultiAudioNode::EnableOutput(const media_source& what, bool enabled,
	int32* _deprecated_)
{
	CALLED();

	// If I had more than one output, I'd have to walk my list of output
	// records to see which one matched the given source, and then
	// enable/disable that one.  But this node only has one output, so I
	// just make sure the given source matches, then set the enable state
	// accordingly.
	node_output* channel = _FindOutput(what);
	if (channel != NULL)
		channel->fOutputEnabled = enabled;
}


void
MultiAudioNode::AdditionalBufferRequested(const media_source& source,
	media_buffer_id previousBuffer, bigtime_t previousTime,
	const media_seek_tag* previousTag)
{
	CALLED();
	// we don't support offline mode
	return;
}


//	#pragma mark - BMediaEventLooper


void
MultiAudioNode::HandleEvent(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	switch (event->type) {
		case BTimedEventQueue::B_START:
			_HandleStart(event, lateness, realTimeEvent);
			break;
		case BTimedEventQueue::B_SEEK:
			_HandleSeek(event, lateness, realTimeEvent);
			break;
		case BTimedEventQueue::B_WARP:
			_HandleWarp(event, lateness, realTimeEvent);
			break;
		case BTimedEventQueue::B_STOP:
			_HandleStop(event, lateness, realTimeEvent);
			break;
		case BTimedEventQueue::B_HANDLE_BUFFER:
			if (RunState() == BMediaEventLooper::B_STARTED)
				_HandleBuffer(event, lateness, realTimeEvent);
			else {
				// Taking it out of the queue does not recycle it, so a
				// stopped node would keep the producer's buffers for good
				// and it would run out of them.
				BBuffer* buffer = (BBuffer*)event->pointer;
				if (buffer != NULL)
					buffer->Recycle();
			}
			break;
		case BTimedEventQueue::B_DATA_STATUS:
			_HandleDataStatus(event, lateness, realTimeEvent);
			break;
		case BTimedEventQueue::B_PARAMETER:
			_HandleParameter(event, lateness, realTimeEvent);
			break;
		default:
			fprintf(stderr,"  unknown event type: %" B_PRId32 "\n",
				event->type);
			break;
	}
}


status_t
MultiAudioNode::_HandleBuffer(const media_timed_event* event,
	bigtime_t lateness, bool realTimeEvent)
{
	BBuffer* buffer = const_cast<BBuffer*>((BBuffer*)event->pointer);
	if (buffer == NULL)
		return B_BAD_VALUE;

	//PRINT(("buffer->Header()->destination: %i\n", buffer->Header()->destination));

	node_input* channel = _FindInput(buffer->Header()->destination);
	if (channel == NULL) {
		buffer->Recycle();
		return B_MEDIA_BAD_DESTINATION;
	}

	// A late buffer is reported to the producer who sent it, but still
	// queued: the reported latency has slack for the slot phase, so a late
	// buffer usually still makes its slot. The exchange beat drops whatever
	// part of it is due before the slot it is filling (_WriteToRing).
	// Lateness doesn't matter in offline mode or in recording mode.
	// Our own capture is always late by its start time; _WriteToRing()
	// moves it.
	if (RunMode() != B_OFFLINE && RunMode() != B_RECORDING && lateness > 0
		&& channel->fInput.source.port != ControlPort())
		NotifyLateProducer(channel->fInput.source, lateness, event->event_time);

	{
		// Enqueue (see node_input): store the buffer first, then publish it
		// by advancing the tail, so the consumer never sees an unwritten
		// slot.
		int32 tail = atomic_get(&channel->fQueueTail);
		if (tail - atomic_get(&channel->fQueueHead) < kInputQueueDepth) {
			channel->fQueue[tail % kInputQueueDepth] = buffer;
			atomic_set(&channel->fQueueTail, tail + 1);
		} else {
			// Queue full: the producer ran a whole queue depth ahead of the
			// hardware. Give the beat one chance to drain, else shed the
			// incoming buffer to keep latency bounded.
			PRINT(("MultiAudioNode::HandleBuffer queue full, dropping,"
				" channelId: %" B_PRIi32 ", lateness:%" B_PRIdBIGTIME "\n",
				channel->fChannelId, lateness));
			snooze(100);
			tail = atomic_get(&channel->fQueueTail);
			if (tail - atomic_get(&channel->fQueueHead) < kInputQueueDepth) {
				channel->fQueue[tail % kInputQueueDepth] = buffer;
				atomic_set(&channel->fQueueTail, tail + 1);
			} else
				buffer->Recycle();
		}
	}
	return B_OK;
}


status_t
MultiAudioNode::_HandleDataStatus(const media_timed_event* event,
	bigtime_t lateness, bool realTimeEvent)
{
	PRINT(("MultiAudioNode::HandleDataStatus status:%" B_PRIi32 ", lateness:%"
		B_PRIiBIGTIME "\n", event->data, lateness));
	switch (event->data) {
		case B_DATA_NOT_AVAILABLE:
			break;
		case B_DATA_AVAILABLE:
			break;
		case B_PRODUCER_STOPPED:
			break;
		default:
			break;
	}
	return B_OK;
}


status_t
MultiAudioNode::_HandleStart(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	CALLED();
	if (RunState() != B_STARTED)
		_StartOutputThreadIfNeeded();
	return B_OK;
}


status_t
MultiAudioNode::_HandleSeek(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	CALLED();
	PRINT(("MultiAudioNode::HandleSeek(t=%" B_PRIdBIGTIME ",d=%" B_PRIi32
			",bd=%" B_PRId64 ")\n",
		event->event_time,event->data,event->bigdata));
	return B_OK;
}


status_t
MultiAudioNode::_HandleWarp(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	CALLED();
	return B_OK;
}


status_t
MultiAudioNode::_HandleStop(const media_timed_event* event, bigtime_t lateness,
	bool realTimeEvent)
{
	CALLED();
	SetRunState(B_STOPPED);

	// flush the queue so downstreamers don't get any more
	EventQueue()->FlushEvents(0, BTimedEventQueue::B_ALWAYS, true,
		BTimedEventQueue::B_HANDLE_BUFFER);

	if (fActiveOutputs == 0)
		_StopOutputThread();
	return B_OK;
}


status_t
MultiAudioNode::_HandleParameter(const media_timed_event* event,
	bigtime_t lateness, bool realTimeEvent)
{
	CALLED();
	return B_OK;
}


//	#pragma mark - BTimeSource


void
MultiAudioNode::SetRunMode(run_mode mode)
{
	CALLED();
	PRINT(("MultiAudioNode::SetRunMode mode:%i\n", mode));
	//BTimeSource::SetRunMode(mode);
}


status_t
MultiAudioNode::TimeSourceOp(const time_source_op_info& op, void* _reserved)
{
	CALLED();
	switch (op.op) {
		case B_TIMESOURCE_START:
			PRINT(("TimeSourceOp op B_TIMESOURCE_START\n"));
			// Do nothing.
			break;
		case B_TIMESOURCE_STOP:
			PRINT(("TimeSourceOp op B_TIMESOURCE_STOP\n"));
			// Do nothing.
			break;
		case B_TIMESOURCE_STOP_IMMEDIATELY:
			PRINT(("TimeSourceOp op B_TIMESOURCE_STOP_IMMEDIATELY\n"));
			// Do nothing.
			break;
		case B_TIMESOURCE_SEEK:
			PRINT(("TimeSourceOp op B_TIMESOURCE_SEEK\n"));
			BroadcastTimeWarp(op.real_time, op.performance_time);
			break;
		default:
			break;
	}
	return B_OK;
}


//	#pragma mark - BControllable


status_t
MultiAudioNode::GetParameterValue(int32 id, bigtime_t* lastChange, void* value,
	size_t* size)
{
	CALLED();

	PRINT(("id: %" B_PRIi32 "\n", id));
	BParameter* parameter = NULL;
	for (int32 i = 0; i < fWeb->CountParameters(); i++) {
		parameter = fWeb->ParameterAt(i);
		if (parameter->ID() == id)
			break;
	}

	if (parameter == NULL) {
		// Hmmm, we were asked for a parameter that we don't actually
		// support.  Report an error back to the caller.
		PRINT(("\terror - asked for illegal parameter %" B_PRId32 "\n", id));
		return B_ERROR;
	}

	if (id == PARAMETER_ID_BUFFER_FRAMES) {
		uint32 frames = fDevice->BufferFrames();
		if (!offers_buffer_frames(fDevice->Path()) || *size < sizeof(frames))
			return B_ERROR;
		// As the menu offers it, so that it matches an item: after a rate
		// change the length asked for can run as another one.
		if (fDevice->BufferFramesFor(0) != 0)
			frames = _OfferedBufferFrames(frames);

		memcpy(value, &frames, sizeof(frames));
		*size = sizeof(frames);
		return B_OK;
	}

	if (id == PARAMETER_ID_INPUT_FREQUENCY
		|| id == PARAMETER_ID_OUTPUT_FREQUENCY) {
		const multi_format_info& info = fDevice->FormatInfo();

		uint32 rate = id == PARAMETER_ID_INPUT_FREQUENCY
			? info.input.rate : info.output.rate;

		if (*size < sizeof(rate))
			return B_ERROR;

		memcpy(value, &rate, sizeof(rate));
		*size = sizeof(rate);
		return B_OK;
	}

	multi_mix_value_info info;
	multi_mix_value values[2];
	memset(values, 0, sizeof(values));
	info.values = values;
	info.item_count = 0;
	multi_mix_control* controls = fDevice->MixControlInfo().controls;
	int32 control_id = controls[id - 100].id;

	if (*size < sizeof(float))
		return B_ERROR;

	if (parameter->Type() == BParameter::B_CONTINUOUS_PARAMETER) {
		info.item_count = 1;
		values[0].id = control_id;

		if (parameter->CountChannels() == 2) {
			if (*size < 2*sizeof(float))
				return B_ERROR;
			info.item_count = 2;
			values[1].id = controls[id + 1 - 100].id;
		}
	} else if (parameter->Type() == BParameter::B_DISCRETE_PARAMETER) {
		info.item_count = 1;
		values[0].id = control_id;
	}

	if (info.item_count > 0) {
		status_t status = fDevice->GetMix(&info);
		if (status != B_OK) {
			// Nothing was written to value, so B_OK would hand the caller
			// whatever its buffer held, and *size would still claim all of it.
			fprintf(stderr, "Failed on DRIVER_GET_MIX\n");
			return status;
		} else {
			if (parameter->Type() == BParameter::B_CONTINUOUS_PARAMETER) {
				((float*)value)[0] = values[0].gain;
				*size = sizeof(float);

				if (parameter->CountChannels() == 2) {
					((float*)value)[1] = values[1].gain;
					*size = 2*sizeof(float);
				}

				for (uint32 i = 0; i < *size / sizeof(float); i++) {
					PRINT(("GetParameterValue B_CONTINUOUS_PARAMETER value[%"
						B_PRIi32 "]: %f\n", i, ((float*)value)[i]));
				}
			} else if (parameter->Type() == BParameter::B_DISCRETE_PARAMETER) {
				// By the control's kind, as _ProcessGroup() made the
				// parameter: a mux with two inputs is still a mux.
				if ((controls[id - 100].flags & B_MULTI_MIX_MUX) != 0)
					((int32*)value)[0] = values[0].mux;
				else
					((int32*)value)[0] = values[0].enable ? 1 : 0;

				*size = sizeof(int32);

				for (uint32 i = 0; i < *size / sizeof(int32); i++) {
					PRINT(("GetParameterValue B_DISCRETE_PARAMETER value[%"
						B_PRIi32 "]: %" B_PRIi32 "\n", i, ((int32*)value)[i]));
				}
			}
		}
	}
	return B_OK;
}


void
MultiAudioNode::SetParameterValue(int32 id, bigtime_t performanceTime,
	const void* value, size_t size)
{
	CALLED();
	PRINT(("id: %" B_PRIi32 ", performance_time: %" B_PRIdBIGTIME
		", size: %" B_PRIuSIZE "\n", id, performanceTime, size));

	_SetParameterValue(id, value, size);

	// A new rate, or a new buffer length, can change what the buffer size
	// menu says.
	if (id == PARAMETER_ID_INPUT_FREQUENCY
		|| id == PARAMETER_ID_OUTPUT_FREQUENCY
		|| id == PARAMETER_ID_BUFFER_FRAMES)
		_UpdateBufferFramesLabels();
}


void
MultiAudioNode::_SetParameterValue(int32 id, const void* value, size_t size)
{
	BParameter* parameter = NULL;
	for (int32 i = 0; i < fWeb->CountParameters(); i++) {
		parameter = fWeb->ParameterAt(i);
		if (parameter->ID() == id)
			break;
	}

	if (parameter == NULL)
		return;

	if (id == PARAMETER_ID_BUFFER_FRAMES) {
		uint32 frames;
		if (size < sizeof(frames))
			return;
		memcpy(&frames, value, sizeof(frames));
		_ChangeBufferFrames(frames);
		return;
	}

	if (id == PARAMETER_ID_OUTPUT_FREQUENCY
		|| (id == PARAMETER_ID_INPUT_FREQUENCY
			&& (fDevice->Description().output_rates
				& B_SR_SAME_AS_INPUT) != 0)) {
		uint32 rate;
		if (size < sizeof(rate))
			return;
		memcpy(&rate, value, sizeof(rate));

		if (rate == fOutputPreferredFormat.u.raw_audio.frame_rate)
			return;

		// create a cookie RequestCompleted() can get the old frame rate from,
		// if anything goes wrong
		FrameRateChangeCookie* cookie = new(std::nothrow) FrameRateChangeCookie;
		if (cookie == NULL)
			return;

		cookie->oldFrameRate = fOutputPreferredFormat.u.raw_audio.frame_rate;
		cookie->id = id;
		BReference<FrameRateChangeCookie> cookieReference(cookie, true);

		// NOTE: What we should do is call RequestFormatChange() for all
		// connections and change the device's format in RequestCompleted().
		// Unfortunately we need the new buffer size first, which we only get
		// from the device after changing the format. So we do that now and
		// reset it in RequestCompleted(), if something went wrong. This causes
		// the buffers we receive until then to be played incorrectly leading
		// to unpleasant noise.
		float frameRate = MultiAudio::convert_to_sample_rate(rate);
		if (_SetNodeInputFrameRate(frameRate) != B_OK)
			return;

		for (int32 i = 0; i < fInputs.CountItems(); i++) {
			node_input* channel = (node_input*)fInputs.ItemAt(i);
			if (channel->fInput.source == media_source::null)
				continue;

			media_format newFormat = channel->fInput.format;
			newFormat.u.raw_audio.frame_rate = frameRate;
			newFormat.u.raw_audio.buffer_size
				= channel->fPreferredFormat.u.raw_audio.buffer_size;

			int32 changeTag = 0;
			status_t error = RequestFormatChange(channel->fInput.source,
				channel->fInput.destination, newFormat, NULL, &changeTag);
			if (error == B_OK)
				cookie->AcquireReference();
		}

		if (id != PARAMETER_ID_INPUT_FREQUENCY)
			return;
		//Do not return cause we should go in the next if
	}

	if (id == PARAMETER_ID_INPUT_FREQUENCY) {
		uint32 rate;
		if (size < sizeof(rate))
			return;
		memcpy(&rate, value, sizeof(rate));

		if (rate == fInputPreferredFormat.u.raw_audio.frame_rate)
			return;

		// create a cookie RequestCompleted() can get the old frame rate from,
		// if anything goes wrong
		FrameRateChangeCookie* cookie = new(std::nothrow) FrameRateChangeCookie;
		if (cookie == NULL)
			return;

		cookie->oldFrameRate = fInputPreferredFormat.u.raw_audio.frame_rate;
		cookie->id = id;
		BReference<FrameRateChangeCookie> cookieReference(cookie, true);

		// NOTE: What we should do is call RequestFormatChange() for all
		// connections and change the device's format in RequestCompleted().
		// Unfortunately we need the new buffer size first, which we only get
		// from the device after changing the format. So we do that now and
		// reset it in RequestCompleted(), if something went wrong. This causes
		// the buffers we receive until then to be played incorrectly leading
		// to unpleasant noise.
		float frameRate = MultiAudio::convert_to_sample_rate(rate);
		if (_SetNodeOutputFrameRate(frameRate) != B_OK)
			return;

		for (int32 i = 0; i < fOutputs.CountItems(); i++) {
			node_output* channel = (node_output*)fOutputs.ItemAt(i);
			if (channel->fOutput.source == media_source::null)
				continue;

			media_format newFormat = channel->fOutput.format;
			newFormat.u.raw_audio.frame_rate = frameRate;
			newFormat.u.raw_audio.buffer_size
				= channel->fPreferredFormat.u.raw_audio.buffer_size;

			int32 changeTag = 0;
			status_t error = RequestFormatChange(channel->fOutput.source,
				channel->fOutput.destination, newFormat, NULL, &changeTag);
			if (error == B_OK)
				cookie->AcquireReference();
		}

		return;
	}

	multi_mix_value_info info;
	multi_mix_value values[2];
	memset(values, 0, sizeof(values));
	info.values = values;
	info.item_count = 0;
	multi_mix_control* controls = fDevice->MixControlInfo().controls;
	int32 control_id = controls[id - 100].id;

	// A saved configuration can hold values of the wrong size: until
	// GetParameterValue() reported read errors, an unplugged device left the
	// caller's whole buffer behind as the value. Do not apply those.
	size_t expectedSize = _MixValueSize(parameter);
	if (expectedSize == 0 || size != expectedSize)
		return;

	if (parameter->Type() == BParameter::B_CONTINUOUS_PARAMETER) {
		for (uint32 i = 0; i < size / sizeof(float); i++) {
			PRINT(("SetParameterValue B_CONTINUOUS_PARAMETER value[%" B_PRIi32
				"]: %f\n", i, ((float*)value)[i]));
		}
		info.item_count = 1;
		values[0].id = control_id;
		values[0].gain = ((float*)value)[0];

		if (parameter->CountChannels() == 2) {
			info.item_count = 2;
			values[1].id = controls[id + 1 - 100].id;
			values[1].gain = ((float*)value)[1];
		}
	} else if (parameter->Type() == BParameter::B_DISCRETE_PARAMETER) {
		for (uint32 i = 0; i < size / sizeof(int32); i++) {
			PRINT(("SetParameterValue B_DISCRETE_PARAMETER value[%" B_PRIi32
				"]: %" B_PRIi32 "\n", i, ((int32*)value)[i]));
		}

		// By the control's kind, as _ProcessGroup() made the parameter. A
		// mux with two inputs was taken for an on/off switch here: only
		// the one byte of `enable` was set, and the driver read `mux`,
		// which shares it, with the other three bytes left from the stack.
		info.item_count = 1;
		values[0].id = control_id;
		if ((controls[id - 100].flags & B_MULTI_MIX_MUX) != 0)
			values[0].mux = ((uint32*)value)[0];
		else
			values[0].enable = ((int32*)value)[0] == 1;
	}

	if (info.item_count > 0) {
		status_t status = fDevice->SetMix(&info);
		if (status != B_OK)
			fprintf(stderr, "Failed on DRIVER_SET_MIX\n");
		else {
			_RememberValue(id, value, expectedSize);
			// let open views, such as the Media preferences, show the change
			// made by another program (setvolume)
			BroadcastNewParameterValue(TimeSource()->Now(), id,
				const_cast<void*>(value), size);
		}
	}
}


BParameterWeb*
MultiAudioNode::MakeParameterWeb()
{
	CALLED();
	BParameterWeb* web = new BParameterWeb();

	PRINT(("MixControlInfo().control_count: %" B_PRIi32 "\n",
		fDevice->MixControlInfo().control_count));

	BParameterGroup* generalGroup = web->MakeGroup(B_TRANSLATE("General"));
	// One group, not one per menu: the default media theme stacks a group's
	// own parameters in a column but puts each sub-group in a column of its
	// own, which made the buffer size a third column beside the frequencies
	// and the window too narrow for its labels.
	BParameterGroup* formatGroup = generalGroup->MakeGroup(
		B_TRANSLATE("Format"));

	const multi_description& description = fDevice->Description();

	if ((description.output_rates & B_SR_SAME_AS_INPUT) != 0) {
		_CreateFrequencyParameter(formatGroup,
			B_TRANSLATE("Input & Output"), PARAMETER_ID_INPUT_FREQUENCY,
			description.input_rates);
	} else {
		_CreateFrequencyParameter(formatGroup, B_TRANSLATE("Input"),
			PARAMETER_ID_INPUT_FREQUENCY, description.input_rates);
		_CreateFrequencyParameter(formatGroup, B_TRANSLATE("Output"),
			PARAMETER_ID_OUTPUT_FREQUENCY, description.output_rates);
	}

	// Without the parameter, a saved buffer length is not applied either
	// (_ChangeBufferFrames()).
	if (offers_buffer_frames(fDevice->Path()))
		_CreateBufferFramesParameter(formatGroup);

	multi_mix_control* controls = fDevice->MixControlInfo().controls;

	for (int i = 0; i < fDevice->MixControlInfo().control_count; i++) {
		if ((controls[i].flags & B_MULTI_MIX_GROUP) != 0
			&& controls[i].parent == 0) {
			PRINT(("NEW_GROUP\n"));
			BParameterGroup* child = web->MakeGroup(
				_GetControlName(controls[i]));

			int32 numParameters = 0;
			_ProcessGroup(child, i, numParameters);
		}
	}

	return web;
}


const char*
MultiAudioNode::_GetControlName(multi_mix_control& control)
{
	if (control.string > S_null && (size_t)control.string < B_COUNT_OF(kMultiControlString))
		return kMultiControlString[control.string];

	return control.name;
}


void
MultiAudioNode::_ProcessGroup(BParameterGroup* group, int32 index,
	int32& numParameters)
{
	CALLED();
	multi_mix_control* parent = &fDevice->MixControlInfo().controls[index];
	multi_mix_control* controls = fDevice->MixControlInfo().controls;

	for (int32 i = 0; i < fDevice->MixControlInfo().control_count; i++) {
		if (controls[i].parent != parent->id)
			continue;

		const char* name = _GetControlName(controls[i]);

		if (controls[i].flags & B_MULTI_MIX_GROUP) {
			PRINT(("NEW_GROUP\n"));
			BParameterGroup* child = group->MakeGroup(name);
			child->MakeNullParameter(100 + i, B_MEDIA_RAW_AUDIO, name,
				B_WEB_BUFFER_OUTPUT);

			int32 num = 1;
			_ProcessGroup(child, i, num);
		} else if (controls[i].flags & B_MULTI_MIX_MUX) {
			PRINT(("NEW_MUX\n"));
			BDiscreteParameter* parameter = group->MakeDiscreteParameter(
				100 + i, B_MEDIA_RAW_AUDIO, name, B_INPUT_MUX);
			if (numParameters > 0) {
				(group->ParameterAt(numParameters - 1))->AddOutput(
					group->ParameterAt(numParameters));
				numParameters++;
			}
			_ProcessMux(parameter, i);
		} else if (controls[i].flags & B_MULTI_MIX_GAIN) {
			PRINT(("NEW_GAIN\n"));
			group->MakeContinuousParameter(100 + i,
				B_MEDIA_RAW_AUDIO, "", B_MASTER_GAIN, "dB",
				controls[i].gain.min_gain, controls[i].gain.max_gain,
				controls[i].gain.granularity);

			if (i + 1 < fDevice->MixControlInfo().control_count
				&& controls[i + 1].master == controls[i].id
				&& (controls[i + 1].flags & B_MULTI_MIX_GAIN) != 0) {
				group->ParameterAt(numParameters)->SetChannelCount(
					group->ParameterAt(numParameters)->CountChannels() + 1);
				i++;
			}

			PRINT(("num parameters: %" B_PRId32 "\n", numParameters));
			if (numParameters > 0) {
				group->ParameterAt(numParameters - 1)->AddOutput(
					group->ParameterAt(numParameters));
				numParameters++;
			}
		} else if (controls[i].flags & B_MULTI_MIX_ENABLE) {
			PRINT(("NEW_ENABLE\n"));
			if (controls[i].string == S_MUTE) {
				group->MakeDiscreteParameter(100 + i,
					B_MEDIA_RAW_AUDIO, name, B_MUTE);
			} else {
				group->MakeDiscreteParameter(100 + i,
					B_MEDIA_RAW_AUDIO, name, B_ENABLE);
			}
			if (numParameters > 0) {
				group->ParameterAt(numParameters - 1)->AddOutput(
					group->ParameterAt(numParameters));
				numParameters++;
			}
		}
	}
}


void
MultiAudioNode::_ProcessMux(BDiscreteParameter* parameter, int32 index)
{
	CALLED();
	multi_mix_control* parent = &fDevice->MixControlInfo().controls[index];
	multi_mix_control* controls = fDevice->MixControlInfo().controls;
	int32 itemIndex = 0;

	for (int32 i = 0; i < fDevice->MixControlInfo().control_count; i++) {
		if (controls[i].parent != parent->id)
			continue;

		if ((controls[i].flags & B_MULTI_MIX_MUX_VALUE) != 0) {
			PRINT(("NEW_MUX_VALUE\n"));
			parameter->AddItem(itemIndex, _GetControlName(controls[i]));
			itemIndex++;
		}
	}
}


void
MultiAudioNode::_CreateFrequencyParameter(BParameterGroup* group,
	const char* name, int32 parameterID, uint32 rateMask)
{
	BDiscreteParameter* frequencyParam = group->MakeDiscreteParameter(
		parameterID, B_MEDIA_NO_TYPE,
		BString(name) << B_TRANSLATE(" frequency:"),
		B_GENERIC);

	for (int32 i = 0; kSampleRateInfos[i].name != NULL; i++) {
		const sample_rate_info& info = kSampleRateInfos[i];
		if ((rateMask & info.multiAudioRate) != 0) {
			frequencyParam->AddItem(info.multiAudioRate,
				BString(info.name) << " Hz");
		}
	}
}


void
MultiAudioNode::_CreateBufferFramesParameter(BParameterGroup* group)
{
	BDiscreteParameter* parameter = group->MakeDiscreteParameter(
		PARAMETER_ID_BUFFER_FRAMES, B_MEDIA_NO_TYPE,
		B_TRANSLATE("Buffer size:"), B_GENERIC);

	// Each length with how long it lasts at the output rate: the same frame
	// count is 2.7 ms at 96 kHz and 5.8 ms at 44.1 kHz. That is the length
	// of one buffer, not the latency, which depends on the driver and the
	// device as well (docs/LATENCY.md measures it).
	fBufferLabelsRate = fDevice->FormatInfo().output.rate;
	fBufferLabelsInputRate = fDevice->FormatInfo().input.rate;
	fBufferLabelsDefault = _DefaultBufferLength();
	float rate = MultiAudio::convert_to_sample_rate(fBufferLabelsRate);

	// Capture can run shorter than playback (usb_audio: a capture transfer
	// must fit one 128 KB block at the full packet size, 768 frames at 48 kHz
	// on the RMX2); where it does, the item says so.
	uint32 defaultRecord = 0;
	fDevice->BufferFramesFor(0, &defaultRecord);
	BString defaultName;
	if (fBufferLabelsDefault != 0 && rate > 0) {
		defaultName.SetToFormat(B_TRANSLATE("Driver default (%" B_PRIu32
				" frames, %s%s)"), fBufferLabelsDefault,
			buffer_duration(fBufferLabelsDefault, rate).String(),
			capture_note(defaultRecord, fBufferLabelsDefault).String());
	} else
		defaultName = B_TRANSLATE("Driver default");

	// Each choice is offered as the length the driver really runs for it,
	// when the driver can say (B_MULTI_GET_BUFFER_FRAMES): usb_audio
	// rounds to whole milliseconds and caps the length, so 64 frames runs 48
	// at 48 kHz, and at 44.1 kHz only multiples of 441 exist. Choices that
	// come out the same are offered once, and one that comes out at the
	// default length is the default. The default goes where its length falls
	// among the others; until its length is known, first.
	bool defaultAdded = false;
	if (fBufferLabelsDefault == 0) {
		parameter->AddItem(0, defaultName);
		defaultAdded = true;
	}
	uint32 lastAdded = 0;
	BString name;
	for (size_t i = 0; i < B_COUNT_OF(kBufferFrameChoices); i++) {
		uint32 record = 0;
		uint32 frames = fDevice->BufferFramesFor(kBufferFrameChoices[i],
			&record);
		if (frames == 0)
			frames = kBufferFrameChoices[i];
		if (frames == lastAdded || frames == fBufferLabelsDefault)
			continue;
		if (!defaultAdded && fBufferLabelsDefault < frames) {
			parameter->AddItem(0, defaultName);
			defaultAdded = true;
		}
		if (rate > 0) {
			name.SetToFormat(B_TRANSLATE("%" B_PRIu32 " frames (%s%s)"),
				frames, buffer_duration(frames, rate).String(),
				capture_note(record, frames).String());
		} else {
			name.SetToFormat(B_TRANSLATE("%" B_PRIu32 " frames"), frames);
		}
		parameter->AddItem(frames, name);
		lastAdded = frames;
	}
	if (!defaultAdded)
		parameter->AddItem(0, defaultName);
}


/*!	The driver's default length at the current format: what it says it
	would run for a request of 0, or else what it ran the last time it was
	asked for its default at this rate. 0 if unknown.
*/
uint32
MultiAudioNode::_DefaultBufferLength()
{
	uint32 frames = fDevice->BufferFramesFor(0);
	return frames != 0 ? frames : fDevice->DefaultBufferFrames();
}


/*!	The length the driver runs for a request of \a frames: its own answer
	if it gives one, else \a frames as asked.
*/
uint32
MultiAudioNode::_BufferLength(uint32 frames)
{
	uint32 actual = fDevice->BufferFramesFor(frames);
	return actual != 0 ? actual : frames;
}


/*!	\a frames as the buffer size menu offers it: the driver's length for it,
	or 0 (the default) if that is the default length.
*/
uint32
MultiAudioNode::_OfferedBufferFrames(uint32 frames)
{
	if (frames == 0)
		return 0;
	uint32 actual = _BufferLength(frames);
	return actual == _DefaultBufferLength() ? 0 : actual;
}


/*!	Makes the parameter web again if the buffer size menu's labels are out
	of date: the output rate changed, or the driver's default length became
	known or changed with it, or the input rate changed, which sets the
	capture lengths the items show ("; capture 441"). SetParameterWeb()
	deletes the old web and tells watchers (Media preferences redraws on it).
*/
void
MultiAudioNode::_UpdateBufferFramesLabels()
{
	if (fWeb == NULL || !offers_buffer_frames(fDevice->Path()))
		return;
	if (fDevice->FormatInfo().output.rate == fBufferLabelsRate
		&& fDevice->FormatInfo().input.rate == fBufferLabelsInputRate
		&& _DefaultBufferLength() == fBufferLabelsDefault)
		return;

	fWeb = MakeParameterWeb();
	SetParameterWeb(fWeb);
}


/*!	Applies a new buffer length from the parameter. At startup the saved
	value arrives before anything is connected, so only the device changes.
	Later, every producer feeding an input is asked to send buffers of the new
	length (the system mixer re-creates its buffers for it), and every
	consumer of a capture output is told about the new format. If a producer
	refuses, RequestCompleted() goes back to the old length.
*/
void
MultiAudioNode::_ChangeBufferFrames(uint32 frames)
{
	// The value can come from the settings file: take only the offered ones,
	// on a device that offers them. (The parameter lookup in
	// SetParameterValue() does not reject an id the web lacks.) A driver
	// that says what it runs for a request is offered every length it runs
	// (see _CreateBufferFramesParameter()), so any length up to the longest
	// choice is fine, as what the driver makes of it.
	if (!offers_buffer_frames(fDevice->Path()))
		return;
	bool offered = frames == 0;
	if (fDevice->BufferFramesFor(0) != 0) {
		offered |= frames
			<= kBufferFrameChoices[B_COUNT_OF(kBufferFrameChoices) - 1];
		frames = _OfferedBufferFrames(frames);
	} else {
		for (size_t i = 0; i < B_COUNT_OF(kBufferFrameChoices); i++)
			offered |= frames == kBufferFrameChoices[i];
	}
	if (!offered || frames == fDevice->BufferFrames())
		return;

	FrameRateChangeCookie* cookie = new(std::nothrow) FrameRateChangeCookie;
	if (cookie == NULL)
		return;
	cookie->oldFrameRate = 0;
	cookie->id = PARAMETER_ID_BUFFER_FRAMES;
	cookie->oldBufferFrames = fDevice->BufferFrames();
	BReference<FrameRateChangeCookie> cookieReference(cookie, true);

	if (_SetNodeBufferFrames(frames) != B_OK)
		return;

	_RequestInputFormats(cookie, media_source::null);
}


/*!	Asks every producer connected to an input to send the input's current
	format, which carries the device's buffer length. \a userData comes back
	in RequestCompleted(); it holds one reference per request made.
*/
void
MultiAudioNode::_RequestInputFormats(void* userData,
	const media_source& except)
{
	FrameRateChangeCookie* cookie = (FrameRateChangeCookie*)userData;

	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		node_input* channel = (node_input*)fInputs.ItemAt(i);
		if (channel->fInput.source == media_source::null
			|| channel->fInput.source == except)
			continue;

		int32 changeTag = 0;
		if (cookie != NULL)
			cookie->AcquireReference();
		status_t error = RequestFormatChange(channel->fInput.source,
			channel->fInput.destination, channel->fInput.format, cookie,
			&changeTag);
		if (error != B_OK && cookie != NULL)
			cookie->ReleaseReference();
	}
}


//	#pragma mark - MultiAudioNode specific functions


int32
MultiAudioNode::_OutputThread()
{
	CALLED();
	multi_buffer_info bufferInfo;
	bufferInfo.info_size = sizeof(multi_buffer_info);
	bufferInfo.playback_buffer_cycle = 0;
	bufferInfo.record_buffer_cycle = 0;

	// init the performance time computation
	{
		BAutolock locker(fBufferLock);
		fTimeComputer.Init(fOutputPreferredFormat.u.raw_audio.frame_rate,
			system_time());
	}

	// The exchange result is this thread's only way of learning that the
	// device is gone. If it is ignored, the node is only torn down when the
	// device's /dev entry disappears, which forces a driver to unpublish a
	// device that is still open -- and devfs then deletes the device object
	// out from under our fd.
	//
	// On removal (B_CANCELED) the thread waits for the device to come back
	// (see _EnterDeviceGone()) with no time limit, rather than stopping for
	// good: usb_audio rebinds a replugged device to the same fd, so a stopped
	// thread left the replugged device silent until the media server was
	// restarted. The node, its connections and every consumer of its time
	// source survive the replug, whether that consumer is the system mixer
	// or an application connected to the node directly. A device that never
	// returns stays published until the node is deleted, as before: this
	// node has never closed its fd on removal. Giving up after a timeout
	// would need usb_audio to republish its devices when it retires one, or
	// the /dev path outlives the close.
	int32 consecutiveErrors = 0;
	const int32 kMaxConsecutiveErrors = 100;
		// Tolerate transient stalls, but never spin forever on a dead device
		// (the same shape as usb_midi's consecutive-error cap).
	bigtime_t goneSince = 0;
	const bigtime_t kDeviceGonePollInterval = 100000;

	while (atomic_get(&fQuitThread) == 0) {
		BAutolock locker(fBufferLock);
			// make sure the buffers don't change while we're playing with them

		// send buffer
		status_t exchangeStatus = fDevice->BufferExchange(&bufferInfo);

		if (exchangeStatus == B_CANCELED) {
			// The device was unplugged, or is being reattached after a replug
			// (usb_audio returns B_CANCELED until the reattach is complete).
			if (goneSince == 0) {
				goneSince = system_time();
				_EnterDeviceGone();
			}
			// Keep producers' buffers flowing back to them; nothing will play
			// them. Then poll without holding the buffer lock.
			_DiscardQueuedInputs();
			locker.Unlock();
			snooze(kDeviceGonePollInterval);
			continue;
		}
		if (exchangeStatus == B_DEV_NOT_READY) {
			// The device is present but every stream is parked. Waiting does
			// not help with that (only a format change or a replug does).
			fprintf(stderr, "multi_audio: no stream running (%s), stopping the"
				" output thread\n", strerror(exchangeStatus));
			break;
		}
		if (goneSince != 0) {
			// Any other result means the driver is talking to a device again.
			_LeaveDeviceGone(goneSince);
			goneSince = 0;
		}
		if (exchangeStatus != B_OK) {
			// Transient (a completion stall shows up as B_TIMED_OUT). Do not
			// touch bufferInfo -- it holds nothing valid for this round.
			if (++consecutiveErrors >= kMaxConsecutiveErrors) {
				fprintf(stderr, "multi_audio: %" B_PRId32 " consecutive "
					"exchange failures (%s), stopping the output thread\n",
					consecutiveErrors, strerror(exchangeStatus));
				break;
			}
			continue;
		}
		consecutiveErrors = 0;

		//PRINT(("MultiAudioNode::RunThread: buffer exchanged\n"));
		//PRINT(("MultiAudioNode::RunThread: played_real_time: %lld\n", bufferInfo.played_real_time));
		//PRINT(("MultiAudioNode::RunThread: played_frames_count: %lld\n", bufferInfo.played_frames_count));
		//PRINT(("MultiAudioNode::RunThread: buffer_cycle: %li\n", bufferInfo.playback_buffer_cycle));

		// Placed once per exchange, by the first connected input that needs it.
		int64 slotFrame = -1;

		// The channels an input has played into in this exchange: the next
		// input on the same channel adds to it (see _PlayFromRing()).
		bool fed[MAX_CHANNELS];
		memset(fed, 0, sizeof(fed));

		for (int32 i = 0; i < fInputs.CountItems(); i++) {
			node_input* input = (node_input*)fInputs.ItemAt(i);

			if (bufferInfo.playback_buffer_cycle >= 0
				&& bufferInfo.playback_buffer_cycle
						< fDevice->BufferList().return_playback_buffers
				&& (input->fOldBufferCycle != bufferInfo.playback_buffer_cycle
					|| fDevice->BufferList().return_playback_buffers == 1)
				&& (input->fInput.source != media_source::null
					|| input->fClock)) {
				//PRINT(("playback_buffer_cycle ok input: %li %ld\n", i, bufferInfo.playback_buffer_cycle));

				input->fBufferCycle = (bufferInfo.playback_buffer_cycle - 1
						+ fDevice->BufferList().return_playback_buffers)
					% fDevice->BufferList().return_playback_buffers;

				// update the timesource
				if (input->fClock) {
					//PRINT(("updating timesource\n"));
					_UpdateTimeSource(bufferInfo, *input);
				}

				input->fOldBufferCycle = bufferInfo.playback_buffer_cycle;

				bool connected = input->fInput.source != media_source::null;
				if (connected && slotFrame < 0)
					slotFrame = _PlaybackSlotFrame(bufferInfo);

				// Move every queued buffer into the ring at its start time
				// (see node_input), then play the slot from the ring. A
				// queue slot is read before the head is advanced, so the
				// arrival path cannot overwrite it in between.
				int32 queueHead = atomic_get(&input->fQueueHead);
				while (atomic_get(&input->fQueueTail) - queueHead > 0) {
					BBuffer* queued
						= input->fQueue[queueHead % kInputQueueDepth];
					if (queued != NULL) {
						if (connected)
							_WriteToRing(*input, queued, slotFrame);
						_DeferRecycle(queued);
					}
					queueHead++;
					atomic_set(&input->fQueueHead, queueHead);
				}
				if (connected)
					_PlayFromRing(*input, slotFrame, fed);
			} else {
				//PRINT(("playback_buffer_cycle non ok input: %i\n", i));
			}
		}

#if 0
		PRINT(("MultiAudioNode::RunThread: recorded_real_time: %" B_PRIdBIGTIME
				"\n", bufferInfo.recorded_real_time));
		PRINT(("MultiAudioNode::RunThread: recorded_frames_count: %"
				B_PRId64 "\n", bufferInfo.recorded_frames_count));
		PRINT(("MultiAudioNode::RunThread: record_buffer_cycle: %" B_PRIi32
				"\n", bufferInfo.record_buffer_cycle));
#endif

		for (int32 i = 0; i < fOutputs.CountItems(); i++) {
			node_output* output = (node_output*)fOutputs.ItemAt(i);

			// make sure we're both started *and* connected before delivering a
			// buffer
			if (RunState() == BMediaEventLooper::B_STARTED
				&& output->fOutput.destination != media_destination::null) {
				if (bufferInfo.record_buffer_cycle >= 0
					&& bufferInfo.record_buffer_cycle
							< fDevice->BufferList().return_record_buffers
					&& (output->fOldBufferCycle
							!= bufferInfo.record_buffer_cycle
						|| fDevice->BufferList().return_record_buffers == 1)) {
					//PRINT(("record_buffer_cycle ok\n"));

					output->fBufferCycle = bufferInfo.record_buffer_cycle;

					// Hand the buffer to the record sender if it can take it:
					// no Media Kit call here (see node_output::fStage).
					if (_StageRecord(bufferInfo, *output)) {
						output->fOldBufferCycle
							= bufferInfo.record_buffer_cycle;
						continue;
					}

					// Get the next buffer of data
					BBuffer* buffer = _FillNextBuffer(bufferInfo, *output);
					if (buffer != NULL) {
						// send the buffer downstream if and only if output is
						// enabled
						status_t err = B_ERROR;
						if (output->fOutputEnabled) {
							err = SendBuffer(buffer, output->fOutput.source,
								output->fOutput.destination);
						}
						if (err != B_OK) {
							buffer->Recycle();
						} else {
							// track how much media we've delivered so far
							size_t numSamples
								= output->fOutput.format.u.raw_audio.buffer_size
									/ (output->fOutput.format.u.raw_audio.format
										& media_raw_audio_format
											::B_AUDIO_SIZE_MASK);
							output->fSamplesSent += numSamples;
						}
					}

					output->fOldBufferCycle = bufferInfo.record_buffer_cycle;
				} else {
					//PRINT(("record_buffer_cycle non ok\n"));
				}
			}
		}
	}

	return B_OK;
}


void
MultiAudioNode::_WriteZeros(node_input& input, uint32 bufferCycle)
{
	//CALLED();

	uint32 channelCount = input.fFormat.u.raw_audio.channel_count;
	uint32 bufferSize = fDevice->BufferList().return_playback_buffer_size;
	size_t stride = fDevice->BufferList().playback_buffers[bufferCycle]
		[input.fChannelId].stride;

	switch (input.fFormat.u.raw_audio.format) {
		case media_raw_audio_format::B_AUDIO_FLOAT:
			for (uint32 channel = 0; channel < channelCount; channel++) {
				char* dest = _PlaybackBuffer(bufferCycle,
					input.fChannelId + channel);
				for (uint32 i = bufferSize; i > 0; i--) {
					*(float*)dest = 0;
					dest += stride;
				}
			}
			break;

		case media_raw_audio_format::B_AUDIO_DOUBLE:
			for (uint32 channel = 0; channel < channelCount; channel++) {
				char* dest = _PlaybackBuffer(bufferCycle,
					input.fChannelId + channel);
				for (uint32 i = bufferSize; i > 0; i--) {
					*(double*)dest = 0;
					dest += stride;
				}
			}
			break;

		case media_raw_audio_format::B_AUDIO_INT:
			for (uint32 channel = 0; channel < channelCount; channel++) {
				char* dest = _PlaybackBuffer(bufferCycle,
					input.fChannelId + channel);
				for (uint32 i = bufferSize; i > 0; i--) {
					*(int32*)dest = 0;
					dest += stride;
				}
			}
			break;

		case media_raw_audio_format::B_AUDIO_SHORT:
			for (uint32 channel = 0; channel < channelCount; channel++) {
				char* dest = _PlaybackBuffer(bufferCycle,
					input.fChannelId + channel);
				for (uint32 i = bufferSize; i > 0; i--) {
					*(int16*)dest = 0;
					dest += stride;
				}
			}
			break;

		case media_raw_audio_format::B_AUDIO_UCHAR:
			for (uint32 channel = 0; channel < channelCount; channel++) {
				char* dest = _PlaybackBuffer(bufferCycle,
					input.fChannelId + channel);
				for (uint32 i = bufferSize; i > 0; i--) {
					*(uint8*)dest = 128;
					dest += stride;
				}
			}
			break;

		case media_raw_audio_format::B_AUDIO_CHAR:
			for (uint32 channel = 0; channel < channelCount; channel++) {
				char* dest = _PlaybackBuffer(bufferCycle,
					input.fChannelId + channel);
				for (uint32 i = bufferSize; i > 0; i--) {
					*(int8*)dest = 0;
					dest += stride;
				}
			}
			break;

		default:
			fprintf(stderr, "ERROR in WriteZeros format not handled\n");
	}
}


void
MultiAudioNode::_FillWithZeros(node_input& input)
{
	CALLED();
	for (int32 i = 0; i < fDevice->BufferList().return_playback_buffers; i++)
		_WriteZeros(input, i);
}


/*!	The performance-time frame at which the playback slot this exchange hands
	out (cycle - 1) starts to play. Under the multi_audio contract that slot
	follows the return_playback_buffers - 1 slots already queued after the
	frame count the exchange reported; the driver's output_latency is what its
	hardware path adds to that.

	Consecutive slots are exactly one buffer apart in device frames, so a
	result within half a buffer of that is taken as the continuation: the
	published clock is smoothed and moves by microseconds from one exchange to
	the next, which must not shift the playback by a frame. Anything further
	(a missed exchange, a restart) places the slot afresh.
*/
int64
MultiAudioNode::_PlaybackSlotFrame(const multi_buffer_info& info)
{
	const multi_buffer_list& list = fDevice->BufferList();
	double rate = fOutputPreferredFormat.u.raw_audio.frame_rate;
	int64 bufferFrames = list.return_playback_buffer_size;

	bigtime_t played = TimeSource()->PerformanceTimeFor(info.played_real_time);
	int64 frame = llround(played * rate / 1000000.0)
		+ (int64)(list.return_playback_buffers - 1) * bufferFrames
		+ llround(fDevice->FormatInfo().output_latency * rate / 1000000.0);

	if (fPlayFrame >= 0) {
		int64 expected = fPlayFrame + bufferFrames;
		if (frame - expected < bufferFrames / 2
			&& expected - frame < bufferFrames / 2)
			frame = expected;
	}
	fPlayFrame = frame;
	return frame;
}


static inline uint8
silence_byte(uint32 format)
{
	return format == media_raw_audio_format::B_AUDIO_UCHAR ? 128 : 0;
}


/*!	(Re)allocates the playback ring of \a input for the current buffer length
	and empties it. Called with fBufferLock held, so the output thread is not
	using the ring, and never from it.

	The ring has to hold what can be queued ahead of the slot being played:
	buffers reach the queue up to the reported latency before their start
	time, which is at most about 2.5 buffers plus the scheduling latency past
	the slot (see _UpdateInternalLatency()). Sixteen buffers leave ample room
	for a producer that runs early.
*/
void
MultiAudioNode::_AllocateRing(node_input& input)
{
	uint32 bufferFrames = fDevice->BufferList().return_playback_buffer_size;
	size_t frameBytes = (input.fFormat.u.raw_audio.format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK)
		* input.fFormat.u.raw_audio.channel_count;

	uint32 frames = 1;
	while (frames < 16 * bufferFrames && frames < (1u << 24))
		frames <<= 1;

	if (input.fRing == NULL || input.fRingFrames != frames) {
		free(input.fRing);
		input.fRing = NULL;
		input.fRingFrames = 0;
		if (bufferFrames == 0 || frameBytes == 0)
			return;
		input.fRing = (uint8*)malloc(frames * frameBytes);
		if (input.fRing == NULL) {
			fprintf(stderr, "multi_audio: no memory for the playback ring of"
				" %s, it plays silence\n", input.fInput.name);
			return;
		}
		input.fRingFrames = frames;
	}
	_ClearRing(input);
}


void
MultiAudioNode::_ClearRing(node_input& input)
{
	input.fNextWriteFrame = -1;
	input.fLoopOffset = -1;
	if (input.fRing == NULL)
		return;

	size_t frameBytes = (input.fFormat.u.raw_audio.format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK)
		* input.fFormat.u.raw_audio.channel_count;
	memset(input.fRing, silence_byte(input.fFormat.u.raw_audio.format),
		input.fRingFrames * frameBytes);
}


/*!	Stores \a buffer in the playback ring of \a input at its start time,
	converted to the device's format. Frames due before \a slotFrame, the
	slot about to be played, are late and dropped; so are frames beyond the
	ring, which a producer within the reported latency never sends.
*/
void
MultiAudioNode::_WriteToRing(node_input& input, BBuffer* buffer,
	int64 slotFrame)
{
	if (input.fRing == NULL || input.fResampler == NULL)
		return;

	uint32 channelCount = input.fInput.format.u.raw_audio.channel_count;
	size_t inputSampleSize = input.fInput.format.u.raw_audio.format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK;
	int64 bufferFrames = fDevice->BufferList().return_playback_buffer_size;

	if (channelCount != input.fFormat.u.raw_audio.channel_count
		|| inputSampleSize == 0) {
		fprintf(stderr, "MultiAudioNode: Rejecting buffer: channel count is different\n");
		return;
	}
	if ((int64)(buffer->SizeUsed() / inputSampleSize / channelCount)
			!= bufferFrames) {
		fprintf(stderr, "MultiAudioNode: Rejecting buffer: size is different\n");
		return;
	}

	double rate = fOutputPreferredFormat.u.raw_audio.frame_rate;
	int64 frame = llround(buffer->Header()->start_time * rate / 1000000.0);

	// Our own capture played back by this device, a monitoring loop: its
	// buffers carry the time they were recorded, which is always past the
	// slot playing now. They play a fixed time later instead, as in JACK:
	// the first one a buffer past the current slot, the rest in step.
	if (input.fInput.source.port == ControlPort()) {
		if (input.fLoopOffset < 0)
			input.fLoopOffset = max_c(slotFrame + bufferFrames - frame, 0);
		frame += input.fLoopOffset;
	}

	// Producers stamp their buffers in whole microseconds, so a buffer can
	// land a frame off where the previous one ended. Within a tenth of a
	// buffer (the system mixer's tolerance for the same thing) it is the
	// continuation; anything further is a real jump: a seek, a restart or a
	// gap.
	if (input.fNextWriteFrame >= 0) {
		int64 delta = frame - input.fNextWriteFrame;
		int64 tolerance = max_c(bufferFrames / 10, 1);
		if (delta >= -tolerance && delta <= tolerance)
			frame = input.fNextWriteFrame;
	}
	input.fNextWriteFrame = frame + bufferFrames;

	int64 first = max_c(frame, slotFrame);
	int64 end = min_c(frame + bufferFrames, slotFrame + input.fRingFrames);
	if (end <= first)
		return;

	size_t sampleSize = input.fFormat.u.raw_audio.format
		& media_raw_audio_format::B_AUDIO_SIZE_MASK;
	size_t frameBytes = sampleSize * channelCount;
	size_t srcStride = channelCount * inputSampleSize;
	uint64 mask = input.fRingFrames - 1;

	const char* src = (const char*)buffer->Data() + (first - frame) * srcStride;
	for (int64 position = first; position < end;) {
		uint32 index = (uint32)((uint64)position & mask);
		uint32 count = (uint32)min_c(end - position,
			(int64)(input.fRingFrames - index));
		for (uint32 channel = 0; channel < channelCount; channel++) {
			input.fResampler->Resample(src + channel * inputSampleSize,
				srcStride, input.fRing + index * frameBytes
					+ channel * sampleSize, frameBytes, count);
		}
		src += count * srcStride;
		position += count;
	}
}


/*!	Adds \a count samples at \a src, \a srcStride bytes apart, to those at
	\a dst, \a dstStride bytes apart, in the device's sample \a format.
	Integer samples clip at full scale.
*/
static void
mix_samples(char* dst, size_t dstStride, const uint8* src, size_t srcStride,
	uint32 count, uint32 format)
{
	for (; count > 0; count--, dst += dstStride, src += srcStride) {
		switch (format) {
			case media_raw_audio_format::B_AUDIO_FLOAT:
			{
				float a, b;
				memcpy(&a, dst, sizeof(a));
				memcpy(&b, src, sizeof(b));
				a += b;
				memcpy(dst, &a, sizeof(a));
				break;
			}
			case media_raw_audio_format::B_AUDIO_DOUBLE:
			{
				double a, b;
				memcpy(&a, dst, sizeof(a));
				memcpy(&b, src, sizeof(b));
				a += b;
				memcpy(dst, &a, sizeof(a));
				break;
			}
			case media_raw_audio_format::B_AUDIO_INT:
			{
				int32 a, b;
				memcpy(&a, dst, sizeof(a));
				memcpy(&b, src, sizeof(b));
				int64 sum = (int64)a + b;
				a = (int32)max_c(min_c(sum, (int64)INT32_MAX),
					(int64)INT32_MIN);
				memcpy(dst, &a, sizeof(a));
				break;
			}
			case media_raw_audio_format::B_AUDIO_SHORT:
			{
				int16 a, b;
				memcpy(&a, dst, sizeof(a));
				memcpy(&b, src, sizeof(b));
				int32 sum = (int32)a + b;
				a = (int16)max_c(min_c(sum, (int32)INT16_MAX),
					(int32)INT16_MIN);
				memcpy(dst, &a, sizeof(a));
				break;
			}
			case media_raw_audio_format::B_AUDIO_CHAR:
			{
				int32 sum = (int32)*(int8*)dst + *(const int8*)src;
				*(int8*)dst = (int8)max_c(min_c(sum, (int32)INT8_MAX),
					(int32)INT8_MIN);
				break;
			}
			case media_raw_audio_format::B_AUDIO_UCHAR:
			{
				// unsigned, silence is 128
				int32 sum = (int32)*(uint8*)dst - 128 + *src - 128;
				*(uint8*)dst = (uint8)(max_c(min_c(sum, (int32)INT8_MAX),
					(int32)INT8_MIN) + 128);
				break;
			}
			default:
				return;
		}
	}
}


/*!	Plays the slot starting at \a slotFrame from the ring of \a input into
	the device buffer of this cycle, and empties that part of the ring, so a
	slot nothing was written for plays silence.

	A channel can have several inputs: the jacks of its own port, and those
	of a bus it is part of. The first input to play into a channel in an
	exchange replaces what the device buffer held, the others add to it;
	\a fed says which channels have had their first input.
*/
void
MultiAudioNode::_PlayFromRing(node_input& input, int64 slotFrame, bool* fed)
{
	uint32 channelCount = input.fFormat.u.raw_audio.channel_count;
	uint32 format = input.fFormat.u.raw_audio.format;
	size_t sampleSize = format & media_raw_audio_format::B_AUDIO_SIZE_MASK;
	size_t frameBytes = sampleSize * channelCount;
	uint32 bufferFrames = fDevice->BufferList().return_playback_buffer_size;
	uint8 silence = silence_byte(format);

	for (uint32 channel = 0; channel < channelCount; channel++) {
		int32 id = input.fChannelId + channel;
		if (id < 0 || id >= MAX_CHANNELS)
			continue;
		bool mix = fed[id];
		fed[id] = true;

		size_t stride = _PlaybackStride(input.fBufferCycle, id);
		char* dst = _PlaybackBuffer(input.fBufferCycle, id);

		if (input.fRing == NULL) {
			// nothing to play: silence, unless another input played here
			if (mix)
				continue;
			for (uint32 i = 0; i < bufferFrames; i++) {
				memset(dst, silence, sampleSize);
				dst += stride;
			}
			continue;
		}

		uint64 mask = input.fRingFrames - 1;
		for (uint32 done = 0; done < bufferFrames;) {
			uint32 index = (uint32)((uint64)(slotFrame + done) & mask);
			uint32 count = min_c(bufferFrames - done,
				input.fRingFrames - index);
			const uint8* sample = input.fRing + index * frameBytes
				+ channel * sampleSize;

			if (mix) {
				mix_samples(dst, stride, sample, frameBytes, count, format);
				dst += count * stride;
			} else {
				for (uint32 i = 0; i < count; i++) {
					memcpy(dst, sample, sampleSize);
					dst += stride;
					sample += frameBytes;
				}
			}
			done += count;
		}
	}

	if (input.fRing == NULL)
		return;

	uint64 mask = input.fRingFrames - 1;
	for (uint32 done = 0; done < bufferFrames;) {
		uint32 index = (uint32)((uint64)(slotFrame + done) & mask);
		uint32 count = min_c(bufferFrames - done, input.fRingFrames - index);
		memset(input.fRing + index * frameBytes, silence, count * frameBytes);
		done += count;
	}
}


status_t
MultiAudioNode::_StartOutputThreadIfNeeded()
{
	CALLED();
	// the thread is already started ?
	if (fThread >= 0)
		return B_OK;

	// The output thread watches for the device itself.
	_StopPresenceWatch();

	PublishTime(-50, 0, 1.0f);

	fQuitThread = 0;
	fThread = spawn_thread(_OutputThreadEntry, "multi_audio audio output",
		B_REAL_TIME_PRIORITY, this);
	if (fThread < 0)
		return fThread;

	resume_thread(fThread);
	_StartSender();
	return B_OK;
}


/*!	Whether anything is connected to us, to a playback jack or a capture
	output (our own capture to our own playback counts).
*/
bool
MultiAudioNode::_InUse() const
{
	if (fActiveOutputs > 0)
		return true;
	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		node_input* input = (node_input*)fInputs.ItemAt(i);
		if (input->fInput.source != media_source::null)
			return true;
	}
	return false;
}


/*!	A device runs while anything is connected to it, as a JACK or PipeWire
	driver does: the first connection starts it, whoever made it. Before,
	only the system mixer started it (when an application began to play
	through it), so a node connected straight to the device got nothing
	until then.
*/
void
MultiAudioNode::_RunWhileInUse()
{
	if (RunState() == B_STARTED || !_InUse())
		return;
	BMediaEventLooper::Start(TimeSource()->Now());
}


/*!	The last connection is gone: stop, as the system mixer used to stop us
	when its last application stopped playing.
*/
void
MultiAudioNode::_StopWhenUnused()
{
	if (RunState() != B_STARTED || _InUse())
		return;
	BMediaEventLooper::Stop(0, true);
}


/*!	A Stop while anything is connected is ignored: the system mixer stops its
	output when no application plays through it, and that silenced every
	other node playing straight to the device (a DAW) and stopped the clock
	they run on. We stop when the last connection goes (_StopWhenUnused()).
*/
void
MultiAudioNode::Stop(bigtime_t performanceTime, bool immediate)
{
	if (_InUse()) {
		PRINT(("MultiAudioNode::Stop: in use, keeps running\n"));
		return;
	}
	BMediaEventLooper::Stop(performanceTime, immediate);
}


status_t
MultiAudioNode::_StopOutputThread()
{
	CALLED();
	atomic_set(&fQuitThread, 1);

	if (fThread < 0)
		return B_OK;

	wait_for_thread(fThread, NULL);
	fThread = -1;
	_StopSender();

	fDevice->ForceStop();

	PublishTime(0, 0, 1.0f);

	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		node_input* input = (node_input*)fInputs.ItemAt(i);
		// Recycle every buffer still queued, or a stop leaks whatever the
		// arrival path queued after the last exchange beat.
		int32 queueHead = atomic_get(&input->fQueueHead);
		int32 queueTail = atomic_get(&input->fQueueTail);
		while (queueTail - queueHead > 0) {
			BBuffer* queued = input->fQueue[queueHead % kInputQueueDepth];
			if (queued != NULL)
				queued->Recycle();
			queueHead++;
		}
		atomic_set(&input->fQueueHead, queueHead);
		atomic_set(&input->fQueueTail, queueHead);

		if (fDevice->BufferList().playback_buffers[0][input->fChannelId].base != NULL)
			_FillWithZeros(*input);
		_ClearRing(*input);
	}
	fPlayFrame = -1;

	// Stopped while the device is unplugged, for instance because
	// media_server moved the mixer to another output when we reported it
	// gone: nothing would notice it come back.
	if (atomic_get(&fDeviceGone) != 0)
		_StartPresenceWatch();

	return B_OK;
}


/*!	The output thread found the device gone. Called once per absence, from the
	output thread with fBufferLock held.

	Nothing needs to be done to keep the time source alive: _UpdateTimeSource()
	always publishes a drift of exactly 1.0, so consumers extrapolate it on the
	system clock for as long as the device is away, and BTimeSource never takes
	its debugger() path (that needs drift != 1.0 and a gap over 2^24 us).
*/
void
MultiAudioNode::_EnterDeviceGone()
{
	fprintf(stderr, "multi_audio: device %s gone, waiting for it to come"
		" back\n", fDevice->Path());

	// usb_audio rebinds the replugged device to the same buffers. Silence them
	// now, or the first exchange after the replug plays what they held at the
	// unplug.
	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		node_input* input = (node_input*)fInputs.ItemAt(i);
		if (fDevice->BufferList().playback_buffers[0][input->fChannelId].base
				!= NULL)
			_FillWithZeros(*input);
	}

	// Once per absence: a restart of the output thread while the device is
	// away comes through here again.
	if (atomic_get_and_set(&fDeviceGone, 1) == 0)
		_ReportDevicePresence(false);
}


/*!	The first exchange after an absence succeeded (or failed for a reason
	other than removal). Called from the output thread with fBufferLock held,
	before that exchange's time stamp reaches _UpdateTimeSource().
*/
void
MultiAudioNode::_LeaveDeviceGone(bigtime_t goneSince)
{
	bigtime_t now = system_time();

	// The driver's frame count started over with the replugged device. Carry
	// the performance timeline on from where consumers extrapolated it to,
	// instead of Init(), which would restart it at 0 and strand every
	// producer scheduling against it.
	fTimeComputer.Resync(now);

	// The replugged device plays from a new position; what the rings held
	// was due while it was away.
	fPlayFrame = -1;
	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		node_input* input = (node_input*)fInputs.ItemAt(i);
		input->fOldBufferCycle = -1;
		_ClearRing(*input);
	}
	for (int32 i = 0; i < fOutputs.CountItems(); i++)
		((node_output*)fOutputs.ItemAt(i))->fOldBufferCycle = -1;

	fprintf(stderr, "multi_audio: device %s is back after %d ms\n",
		fDevice->Path(), (int)((now - goneSince) / 1000));

	atomic_set(&fDeviceGone, 0);
	_ReportDevicePresence(true);
}


/*!	Watches an unplugged device while the output thread is stopped. */
void
MultiAudioNode::_StartPresenceWatch()
{
	// A watch that already saw the device come back has ended on its own.
	_StopPresenceWatch();

	atomic_set(&fQuitPresence, 0);
	fPresenceThread = spawn_thread(_PresenceThreadEntry,
		"multi_audio presence", B_LOW_PRIORITY, this);
	if (fPresenceThread >= 0)
		resume_thread(fPresenceThread);
}


void
MultiAudioNode::_StopPresenceWatch()
{
	if (fPresenceThread < 0)
		return;

	atomic_set(&fQuitPresence, 1);
	wait_for_thread(fPresenceThread, NULL);
	fPresenceThread = -1;
}


int32
MultiAudioNode::_PresenceThreadEntry(void* data)
{
	return static_cast<MultiAudioNode*>(data)->_PresenceThread();
}


int32
MultiAudioNode::_PresenceThread()
{
	bigtime_t start = system_time();
	while (atomic_get(&fQuitPresence) == 0) {
		// 250 ms between probes, in steps short enough that a start of the
		// output thread does not wait long for this one to go.
		for (int32 i = 0; i < 5 && atomic_get(&fQuitPresence) == 0; i++)
			snooze(50000);
		if (atomic_get(&fQuitPresence) != 0)
			break;

		if (fDevice->Probe() == B_OK) {
			fprintf(stderr, "multi_audio: device %s is back after %d ms of "
				"watching (output stopped)\n", fDevice->Path(),
				(int)((system_time() - start) / 1000));
			atomic_set(&fDeviceGone, 0);
			_ReportDevicePresence(true);
			break;
		}
	}
	return 0;
}


/*!	Recycles every buffer queued on the inputs, as the exchange beat would
	after playing it. Called from the output thread, the queues' only consumer,
	so it advances fQueueHead and leaves fQueueTail to the arrival path.
*/
void
MultiAudioNode::_DiscardQueuedInputs()
{
	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		node_input* input = (node_input*)fInputs.ItemAt(i);
		int32 queueHead = atomic_get(&input->fQueueHead);
		while (atomic_get(&input->fQueueTail) - queueHead > 0) {
			BBuffer* queued = input->fQueue[queueHead % kInputQueueDepth];
			if (queued != NULL)
				queued->Recycle();
			queueHead++;
			atomic_set(&input->fQueueHead, queueHead);
		}
	}
}


/*!	Tells anyone watching this node (BMediaRoster::StartWatching()) that its
	device went away or came back. B_NODE_IN_DISTRESS is the only node_error
	that is not about a failed operation; the "device_present" field says
	which transition this is. media_server acts on it
	(DefaultManager::DevicePresenceChanged()): it moves a default output or
	input away from an unplugged device and back when it returns.
	Applications connected to the node directly can watch for it too.
*/
void
MultiAudioNode::_ReportDevicePresence(bool present)
{
	BMessage info;
	info.AddBool("device_present", present);
	info.AddString("device_path", fDevice->Path());
	// Headphones that are plugged in, for the first time or again, are
	// where the user wants to hear the sound: the media server makes the
	// device the default output, as if it had been chosen.
	if (present && fDevice->Description().output_channel_count > 0)
		info.AddBool("plugged_in", true);
	ReportError(B_NODE_IN_DISTRESS, &info);
}


void
MultiAudioNode::_AllocateBuffers(node_output &channel)
{
	CALLED();

	size_t size = channel.fOutput.format.u.raw_audio.buffer_size;
	int32 count = _RecordBufferCount();

	PRINT(("\tlatency = %" B_PRIdBIGTIME ", buffer duration = %" B_PRIdBIGTIME
			"\n", fLatency, BufferDuration()));
	PRINT(("\tcreating group of %" B_PRId32 " buffers, size = %" B_PRIuSIZE
			"\n", count, size));
	BAutolock recordLocker(fRecordLock);
	channel.fBufferGroup = new BBufferGroup(size, count);
}


// How long a consumer may hold recorded buffers before one is lost, at the
// least. The time the box stalled under load on 2026-11-19 was 55-75 ms.
static const bigtime_t kMinRecordPoolTime = 200000;
// The consumer's port takes 64 messages (BMediaNode), shared with its control
// messages, and every buffer the pool holds can be queued there at once.
static const int32 kMaxRecordPoolBuffers = 32;


/*!	The number of buffers a record output sends from.

	Enough to span the downstream latency plus one, as before, which for a
	consumer that declares almost none, such as BMediaRecorder, is two
	buffers. The consumer then has to return each one within a buffer period,
	and under load an application that writes to disk from its hook does
	not: there is no free buffer for the next recording, and it is lost.
	Measured 2026-11-19 on the AudioFire12 under CPU and disk load: 81 buffers
	lost in 3 minutes, every one for want of a free buffer, none skipped. So
	the pool covers kMinRecordPoolTime as well.
*/
int32
MultiAudioNode::_RecordBufferCount()
{
	bigtime_t duration = BufferDuration();
	if (duration <= 0)
		return 2;

	int32 count = int32(fLatency / duration + 1 + 1);
	int32 minimum = int32((kMinRecordPoolTime + duration - 1) / duration);
	if (minimum > kMaxRecordPoolBuffers)
		minimum = kMaxRecordPoolBuffers;
	return count > minimum ? count : minimum;
}


void
MultiAudioNode::_UpdateTimeSource(multi_buffer_info& info, node_input& input)
{
	//CALLED();

	// For the first playback buffer, we might get a time of 0 or in the past. Ignore it,
	// as otherwise we will wind up with incorrect computations from the TimeComputer.
	if (info.played_real_time == 0 || info.played_real_time < fTimeComputer.RealTime())
		return;

	// Right after a stream (re)start the driver completes its initially
	// queued buffers in a burst, delivering pairs only microseconds apart
	// whose frame counts still advance by a whole buffer. Fed to the
	// TimeComputer, those drive the drift estimate to absurd values, and the
	// published performance clock races for about a second -- exactly when a
	// freshly connected mixer computes its first absolute wake-up deadline
	// from RealTimeFor(). A mixer that does so inside that window parks far in
	// the future and plays nothing until it is restarted. Real pairs arrive
	// one buffer period apart; refuse anything closer than half that.
	//
	// BufferDuration() is only set by BBufferProducer::Connect(), i.e. when
	// something consumes this node's record output, so it is usually 0.
	// Derive the period from the playback geometry that actually clocks us.
	bigtime_t bufferDuration = BufferDuration();
	if (bufferDuration <= 0) {
		const multi_buffer_list& list = fDevice->BufferList();
		float rate = fOutputPreferredFormat.u.raw_audio.frame_rate;
		if (rate > 0 && list.return_playback_buffer_size > 0) {
			bufferDuration = bigtime_t(
				list.return_playback_buffer_size * 1000000LL / rate);
		}
	}
	if (info.played_real_time - fTimeComputer.RealTime() < bufferDuration / 2)
		return;

	fTimeComputer.AddTimeStamp(info.played_real_time,
		info.played_frames_count);

	// Publish a drift of exactly 1.0. The pairs above re-anchor the mapping
	// every buffer period, so ignoring the clock's real drift costs about a
	// microsecond of extrapolation error. More importantly,
	// BTimeSource::RealTimeFor() and PerformanceTimeFor() only take their
	// large-difference path when drift is exactly 1.0; with any other value,
	// a consumer asking about a time more than ~16.8 s from our last pair
	// hits debugger() in its own team -- often media_addon_server.
	PublishTime(fTimeComputer.PerformanceTime(), fTimeComputer.RealTime(),
		1.0f);
}


/*!	Resamples the record buffer of this cycle into \a output's staging ring
	for the record sender, with its start time. Returns false when the sender
	cannot take it (not running, no resampler, or a buffer too large for a
	slot), so the caller sends it itself. A full ring drops the buffer, and
	counts it. Called from the output thread; takes no Media Kit lock.
*/
bool
MultiAudioNode::_StageRecord(multi_buffer_info& info, node_output& output)
{
	size_t size = output.fOutput.format.u.raw_audio.buffer_size;
	if (fSenderThread < 0 || output.fStage == NULL || output.fResampler == NULL
		|| size == 0 || size > node_output::kStageSlotSize)
		return false;

	int32 head = output.fStageHead;
	if (head - atomic_get(&output.fStageTail) >= node_output::kStageSlots) {
		output.fStageDrops++;
		return true;
	}

	uint8* slot = output.fStage
		+ (head % node_output::kStageSlots) * node_output::kStageSlotSize;
	uint32 channelCount = output.fOutput.format.u.raw_audio.channel_count;
	size_t outputSampleSize = output.fOutput.format.u.raw_audio.format
		& media_raw_audio_format::B_AUDIO_SIZE_MASK;
	uint32 bufferSize = fDevice->BufferList().return_record_buffer_size;
	size_t dstStride = channelCount * outputSampleSize;
	uint32 channelId = output.fChannelId
		- fDevice->Description().output_channel_count;
	for (uint32 channel = 0; channel < channelCount; channel++) {
		char* src = _RecordBuffer(output.fBufferCycle, channelId + channel);
		size_t srcStride = _RecordStride(output.fBufferCycle,
			channelId + channel);
		output.fResampler->Resample(src, srcStride,
			(char*)slot + channel * outputSampleSize, dstStride, bufferSize);
	}
	output.fStageTime[head % node_output::kStageSlots]
		= _RecordStartTime(info, output);
	atomic_set(&output.fStageHead, head + 1);
	release_sem_etc(fSenderSem, 1, B_DO_NOT_RESCHEDULE);
	return true;
}


/*!	Sends what the output thread staged, on the record sender thread.
	Waiting here for the Media Kit's buffer lock delays recording only,
	never playback.
*/
void
MultiAudioNode::_SendStagedRecords()
{
	BAutolock recordLocker(fRecordLock);
	for (int32 i = 0; i < fOutputs.CountItems(); i++) {
		node_output* output = (node_output*)fOutputs.ItemAt(i);
		if (output == NULL)
			continue;
		while (atomic_get(&output->fStageHead) - output->fStageTail > 0) {
			int32 tail = output->fStageTail;
			int32 slot = tail % node_output::kStageSlots;
			size_t size = output->fOutput.format.u.raw_audio.buffer_size;
			BBuffer* buffer = NULL;
			if (output->fBufferGroup != NULL
				&& output->fOutput.destination != media_destination::null
				&& size <= node_output::kStageSlotSize) {
				buffer = output->fBufferGroup->RequestBuffer(size,
					BufferDuration());
			}
			if (buffer != NULL) {
				memcpy(buffer->Data(),
					output->fStage + slot * node_output::kStageSlotSize, size);
				media_header* header = buffer->Header();
				header->type = B_MEDIA_RAW_AUDIO;
				header->size_used = size;
				header->time_source = TimeSource()->ID();
				header->start_time = output->fStageTime[slot];
				status_t err = B_ERROR;
				if (output->fOutputEnabled) {
					err = SendBuffer(buffer, output->fOutput.source,
						output->fOutput.destination);
				}
				if (err != B_OK)
					buffer->Recycle();
				else {
					output->fSamplesSent += size
						/ (output->fOutput.format.u.raw_audio.format
							& media_raw_audio_format::B_AUDIO_SIZE_MASK);
				}
			}
			atomic_set(&output->fStageTail, tail + 1);
		}
	}
}


/*!	Has the record sender recycle a producer's buffer the output thread is
	done with. BBuffer::Recycle() takes the Media Kit's SharedBufferList lock
	too: once the record requests were off the output thread, a Recycle()
	there blocked it for 1.7 s under load (HaikuBox, 2026-11-20). Recycles
	in place when the sender is not running or its queue is full.
*/
void
MultiAudioNode::_DeferRecycle(BBuffer* buffer)
{
	int32 head = fRecycleHead;
	if (fSenderThread < 0
		|| head - atomic_get(&fRecycleTail) >= kRecycleSlots) {
		buffer->Recycle();
		return;
	}
	fRecycleRing[head % kRecycleSlots] = buffer;
	atomic_set(&fRecycleHead, head + 1);
	release_sem_etc(fSenderSem, 1, B_DO_NOT_RESCHEDULE);
}


void
MultiAudioNode::_RecycleDeferred()
{
	while (atomic_get(&fRecycleHead) - fRecycleTail > 0) {
		fRecycleRing[fRecycleTail % kRecycleSlots]->Recycle();
		atomic_set(&fRecycleTail, fRecycleTail + 1);
	}
}


int32
MultiAudioNode::_SenderThreadEntry(void* data)
{
	MultiAudioNode* node = (MultiAudioNode*)data;
	while (atomic_get(&node->fQuitSender) == 0) {
		acquire_sem_etc(node->fSenderSem, 1, B_RELATIVE_TIMEOUT, 100000);
		node->_RecycleDeferred();
		if (atomic_get(&node->fQuitSender) != 0)
			break;
		node->_SendStagedRecords();
	}
	node->_RecycleDeferred();
	return 0;
}


void
MultiAudioNode::_StartSender()
{
	if (fSenderThread >= 0)
		return;
	// Whatever a previous run left staged is stale.
	for (int32 i = 0; i < fOutputs.CountItems(); i++) {
		node_output* output = (node_output*)fOutputs.ItemAt(i);
		if (output != NULL)
			output->fStageTail = output->fStageHead;
	}
	fSenderSem = create_sem(0, "multi_audio record sender");
	if (fSenderSem < 0)
		return;
	atomic_set(&fQuitSender, 0);
	thread_id thread = spawn_thread(_SenderThreadEntry,
		"multi_audio record sender", B_URGENT_PRIORITY, this);
	if (thread < 0) {
		delete_sem(fSenderSem);
		fSenderSem = -1;
		return;
	}
	resume_thread(thread);
	fSenderThread = thread;
}


void
MultiAudioNode::_StopSender()
{
	if (fSenderThread < 0)
		return;
	thread_id thread = fSenderThread;
	fSenderThread = -1;
	atomic_set(&fQuitSender, 1);
	release_sem(fSenderSem);
	status_t status;
	wait_for_thread(thread, &status);
	delete_sem(fSenderSem);
	fSenderSem = -1;
}


BBuffer*
MultiAudioNode::_FillNextBuffer(multi_buffer_info& info, node_output& output)
{
	//CALLED();
	// get a buffer from our buffer group
	//PRINT(("buffer size: %i, buffer duration: %i\n", fOutput.format.u.raw_audio.buffer_size, BufferDuration()));
	//PRINT(("MBI.record_buffer_cycle: %i\n", MBI.record_buffer_cycle));
	//PRINT(("MBI.recorded_real_time: %i\n", MBI.recorded_real_time));
	//PRINT(("MBI.recorded_frames_count: %i\n", MBI.recorded_frames_count));
	if (output.fBufferGroup == NULL)
		return NULL;

	BBuffer* buffer = output.fBufferGroup->RequestBuffer(
		output.fOutput.format.u.raw_audio.buffer_size, BufferDuration());
	if (buffer == NULL) {
		// If we fail to get a buffer (for example, if the request times out),
		// we skip this buffer and go on to the next, to avoid locking up the
		// control thread.
		fprintf(stderr, "Buffer is null");
		return NULL;
	}

	if (fDevice == NULL)
		fprintf(stderr, "fDevice NULL\n");
	if (buffer->Header() == NULL)
		fprintf(stderr, "buffer->Header() NULL\n");
	if (TimeSource() == NULL)
		fprintf(stderr, "TimeSource() NULL\n");

	uint32 channelCount = output.fOutput.format.u.raw_audio.channel_count;
	size_t outputSampleSize = output.fOutput.format.u.raw_audio.format
		& media_raw_audio_format::B_AUDIO_SIZE_MASK;

	uint32 bufferSize = fDevice->BufferList().return_record_buffer_size;

	if (output.fResampler != NULL) {
		size_t dstStride = channelCount * outputSampleSize;

		uint32 channelId = output.fChannelId
			- fDevice->Description().output_channel_count;

		for (uint32 channel = 0; channel < channelCount; channel++) {
			char* src = _RecordBuffer(output.fBufferCycle,
									channelId + channel);
			size_t srcStride = _RecordStride(output.fBufferCycle,
									channelId + channel);
			char* dst = (char*)buffer->Data() + channel * outputSampleSize;

			output.fResampler->Resample(src, srcStride, dst, dstStride,
				bufferSize);
		}
	}

	// fill in the buffer header
	media_header* header = buffer->Header();
	header->type = B_MEDIA_RAW_AUDIO;
	header->size_used = output.fOutput.format.u.raw_audio.buffer_size;
	header->time_source = TimeSource()->ID();
	header->start_time = _RecordStartTime(info, output);

	return buffer;
}


/*!	When the first frame of the record buffer this exchange hands out was
	captured, in our time source's performance time. The buffer holds the
	return_record_buffer_size frames that end at its frame count, so its start
	is one buffer before that, less the driver's input_latency.

	A driver that hands out pending record buffers one per exchange (usb_audio
	walks its completions) reports the newest frame count with each of them,
	so the end of this buffer is advanced from the last one's by the cycles
	that passed, as long as that stays within the reported count. A driver
	that skips to its newest buffer advances the cycle by as many, and both
	agree with the count.
*/
bigtime_t
MultiAudioNode::_RecordStartTime(const multi_buffer_info& info,
	node_output& output)
{
	const multi_buffer_list& list = fDevice->BufferList();
	int64 bufferFrames = list.return_record_buffer_size;
	int32 buffers = list.return_record_buffers;
	double rate = output.fOutput.format.u.raw_audio.frame_rate;
	int64 count = info.recorded_frames_count;

	int64 end = count;
	if (output.fRecordEnd >= 0 && output.fOldBufferCycle >= 0 && buffers > 1) {
		int32 cycles = ((int32)output.fBufferCycle - output.fOldBufferCycle
			+ buffers) % buffers;
		int64 next = output.fRecordEnd + cycles * bufferFrames;
		if (cycles > 0 && next <= count && next > count - buffers * bufferFrames)
			end = next;
	}
	output.fRecordEnd = end;

	if (rate <= 0)
		return TimeSource()->PerformanceTimeFor(info.recorded_real_time);

	bigtime_t endTime = info.recorded_real_time
		- bigtime_t((count - end) * 1000000.0 / rate);
	return TimeSource()->PerformanceTimeFor(endTime)
		- bigtime_t(bufferFrames * 1000000.0 / rate)
		- fDevice->FormatInfo().input_latency;
}


status_t
MultiAudioNode::GetConfigurationFor(BMessage* message)
{
	CALLED();
	if (message == NULL)
		return B_BAD_VALUE;

	size_t bufferSize = 128;
	void* buffer = malloc(bufferSize);
	if (buffer == NULL)
		return B_NO_MEMORY;

	for (int32 i = 0; i < fWeb->CountParameters(); i++) {
		BParameter* parameter = fWeb->ParameterAt(i);
		if (parameter->Type() != BParameter::B_CONTINUOUS_PARAMETER
			&& parameter->Type() != BParameter::B_DISCRETE_PARAMETER)
			continue;

		PRINT(("getting parameter %" B_PRIi32 "\n", parameter->ID()));
		size_t size = bufferSize;
		bigtime_t lastChange;
		status_t err;
		while ((err = GetParameterValue(parameter->ID(), &lastChange, buffer,
				&size)) == B_NO_MEMORY && bufferSize < 128 * 1024) {
			bufferSize += 128;
			free(buffer);
			buffer = malloc(bufferSize);
			if (buffer == NULL)
				return B_NO_MEMORY;
		}

		if (err == B_OK && size > 0) {
			message->AddInt32("parameterID", parameter->ID());
			message->AddData("parameterData", B_RAW_TYPE, buffer, size, false);
			continue;
		}

		// The device cannot tell (it is unplugged, say): keep the value last
		// set, so that the user's setting survives until it is back.
		const void* remembered;
		ssize_t rememberedSize;
		if (_RememberedValue(parameter->ID(), &remembered, &rememberedSize)
			&& (size_t)rememberedSize == _MixValueSize(parameter)) {
			message->AddInt32("parameterID", parameter->ID());
			message->AddData("parameterData", B_RAW_TYPE, remembered,
				rememberedSize, false);
		} else {
			PRINT(("parameter err: %s\n", strerror(err)));
		}
	}

	free(buffer);
	PRINT_OBJECT(*message);
	return B_OK;
}


/*!	Returns the size of the value of \a parameter if it is a mix control,
	that is, one that SetParameterValue() hands to the driver; 0 otherwise.
*/
size_t
MultiAudioNode::_MixValueSize(BParameter* parameter) const
{
	if (parameter->Type() == BParameter::B_CONTINUOUS_PARAMETER)
		return parameter->CountChannels() == 2 ? 2 * sizeof(float) : sizeof(float);
	if (parameter->Type() == BParameter::B_DISCRETE_PARAMETER)
		return sizeof(int32);
	return 0;
}


//!	Records \a value as the current one for parameter \a id in fConfig.
void
MultiAudioNode::_RememberValue(int32 id, const void* value, size_t size)
{
	int32 storedID;
	for (int32 index = 0;
			fConfig.FindInt32("parameterID", index, &storedID) == B_OK;
			index++) {
		if (storedID != id)
			continue;

		// Applying the configuration in the constructor passes values that
		// live in fConfig itself; replacing those with themselves would read
		// from the storage being replaced.
		const void* stored;
		ssize_t storedSize;
		if (fConfig.FindData("parameterData", B_RAW_TYPE, index, &stored,
				&storedSize) == B_OK
			&& (size_t)storedSize == size && memcmp(stored, value, size) == 0) {
			return;
		}

		fConfig.ReplaceData("parameterData", B_RAW_TYPE, index, value, size);
		return;
	}

	// Keep "parameterID" and "parameterData" paired index by index.
	if (fConfig.AddInt32("parameterID", id) != B_OK)
		return;
	if (fConfig.AddData("parameterData", B_RAW_TYPE, value, size, false)
			!= B_OK) {
		type_code type;
		int32 count;
		if (fConfig.GetInfo("parameterID", &type, &count) == B_OK)
			fConfig.RemoveData("parameterID", count - 1);
	}
}


//!	Finds the value fConfig holds for parameter \a id.
bool
MultiAudioNode::_RememberedValue(int32 id, const void** _value,
	ssize_t* _size) const
{
	int32 storedID;
	for (int32 index = 0;
			fConfig.FindInt32("parameterID", index, &storedID) == B_OK;
			index++) {
		if (storedID == id) {
			return fConfig.FindData("parameterData", B_RAW_TYPE, index, _value,
				_size) == B_OK;
		}
	}

	return false;
}


node_output*
MultiAudioNode::_FindOutput(media_source source)
{
	node_output* channel = NULL;

	for (int32 i = 0; i < fOutputs.CountItems(); i++) {
		channel = (node_output*)fOutputs.ItemAt(i);
		if (source == channel->fOutput.source)
			break;
	}

	if (source != channel->fOutput.source)
		return NULL;

	return channel;
}


node_input*
MultiAudioNode::_FindInput(media_destination dest)
{
	node_input* channel = NULL;

	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		channel = (node_input*)fInputs.ItemAt(i);
		if (dest == channel->fInput.destination)
			break;
	}

	if (dest != channel->fInput.destination)
		return NULL;

	return channel;
}


node_input*
MultiAudioNode::_FindInput(int32 destinationId)
{
	node_input* channel = NULL;

	for (int32 i = 0; i < fInputs.CountItems(); i++) {
		channel = (node_input*)fInputs.ItemAt(i);
		if (destinationId == channel->fInput.destination.id)
			break;
	}

	if (destinationId != channel->fInput.destination.id)
		return NULL;

	return channel;
}


void
MultiAudioNode::_AddPort(channel_port* ports, int32 capacity, int32& count,
	int32 channelId, int32 channelCount, const char* name)
{
	if (count >= capacity)
		return;

	channel_port& port = ports[count++];
	port.channelId = channelId;
	port.channelCount = channelCount;
	strlcpy(port.name, name, sizeof(port.name));
}


/*!	A new jack of input port \a portIndex, not yet in fInputs. Its buffers
	carry the port's channels only (see playback_buffer_bytes()).
*/
node_input*
MultiAudioNode::_AddInput(int32 portIndex, int32 id)
{
	const channel_port& port = fInputPorts[portIndex];

	media_input input;
	input.format = fOutputPreferredFormat;
	input.destination.port = ControlPort();
	input.destination.id = id;
	input.node = Node();
	strlcpy(input.name, port.name, sizeof(input.name));

	node_input* jack = new(std::nothrow) node_input(input,
		fOutputPreferredFormat);
	if (jack == NULL)
		return NULL;

	jack->fChannelId = port.channelId;
	jack->fPort = portIndex;
	jack->fPreferredFormat.u.raw_audio.channel_count = port.channelCount;
	jack->fPreferredFormat.u.raw_audio.buffer_size = playback_buffer_bytes(
		fDevice->BufferList().return_playback_buffer_size,
		jack->fPreferredFormat);
	jack->fFormat = jack->fPreferredFormat;
	jack->fInput.format = jack->fPreferredFormat;
	jack->fInput.format.u.raw_audio.format
		= media_raw_audio_format::wildcard.format;

	jack->fResampler = new(std::nothrow) Resampler(
		jack->fPreferredFormat.AudioFormat(),
		fOutputPreferredFormat.AudioFormat());
	if (jack->fResampler == NULL) {
		delete jack;
		return NULL;
	}
	return jack;
}


/*!	A new jack of output port \a portIndex, not yet in fOutputs. */
node_output*
MultiAudioNode::_AddOutput(int32 portIndex, int32 id)
{
	const channel_port& port = fOutputPorts[portIndex];

	media_output output;
	output.format = fInputPreferredFormat;
	output.destination = media_destination::null;
	output.source.port = ControlPort();
	output.source.id = id;
	output.node = Node();
	strlcpy(output.name, port.name, sizeof(output.name));

	node_output* jack = new(std::nothrow) node_output(output,
		fInputPreferredFormat);
	if (jack == NULL)
		return NULL;

	jack->fChannelId = port.channelId;
	jack->fPort = portIndex;
	jack->fPreferredFormat.u.raw_audio.channel_count = port.channelCount;
	jack->fPreferredFormat.u.raw_audio.buffer_size = record_buffer_bytes(
		fDevice->BufferList().return_record_buffer_size,
		jack->fPreferredFormat);
	jack->fOutput.format = jack->fPreferredFormat;

	jack->fResampler = new(std::nothrow) Resampler(
		fInputPreferredFormat.AudioFormat(),
		jack->fPreferredFormat.AudioFormat());
	if (jack->fResampler == NULL) {
		delete jack;
		return NULL;
	}
	return jack;
}


/*!	A Media Kit input takes one connection. So that an input port takes any
	number, it keeps exactly one free jack: one is added when its last free
	jack is connected, and the extra ones go again when connections end. The
	port's first jack is never removed, its id is fixed. All the jacks of a
	port play into the same channels; _PlayFromRing() adds them up.

	Called from the control thread, which is the only one that changes the
	jack lists; the buffer lock keeps the output thread out meanwhile.
*/
void
MultiAudioNode::_KeepOneFreeInput(int32 port)
{
	BAutolock locker(fBufferLock);

	int32 freeJacks = 0;
	int32 last = -1;
	for (int32 i = 0; node_input* input = (node_input*)fInputs.ItemAt(i);
			i++) {
		if (input->fPort != port)
			continue;
		last = i;
		if (input->fInput.source == media_source::null)
			freeJacks++;
	}
	if (last < 0)
		return;

	if (freeJacks == 0) {
		node_input* input = _AddInput(port, fNextInputId);
		if (input == NULL || !fInputs.AddItem(input, last + 1)) {
			fprintf(stderr, "multi_audio: no memory for another %s jack\n",
				fInputPorts[port].name);
			delete input;
			return;
		}
		fNextInputId++;
		return;
	}

	for (int32 i = fInputs.CountItems() - 1; i >= 0 && freeJacks > 1; i--) {
		node_input* input = (node_input*)fInputs.ItemAt(i);
		if (input->fPort != port || input->fInput.destination.id == port
			|| input->fInput.source != media_source::null)
			continue;

		fInputs.RemoveItem(i);
		// Buffers that arrived before its connection ended are still queued:
		// the output thread only empties the queues of connected jacks.
		int32 queueHead = atomic_get(&input->fQueueHead);
		int32 queueTail = atomic_get(&input->fQueueTail);
		for (; queueTail - queueHead > 0; queueHead++) {
			BBuffer* queued = input->fQueue[queueHead % kInputQueueDepth];
			if (queued != NULL)
				queued->Recycle();
		}
		delete input;
		freeJacks--;
	}
}


/*!	The same for an output port: every jack of it sends the same channels,
	each to its own consumer.
*/
void
MultiAudioNode::_KeepOneFreeOutput(int32 port)
{
	BAutolock locker(fBufferLock);

	int32 freeJacks = 0;
	int32 last = -1;
	for (int32 i = 0; node_output* output = (node_output*)fOutputs.ItemAt(i);
			i++) {
		if (output->fPort != port)
			continue;
		last = i;
		if (output->fOutput.destination == media_destination::null)
			freeJacks++;
	}
	if (last < 0)
		return;

	if (freeJacks == 0) {
		node_output* output = _AddOutput(port, fNextOutputId);
		if (output == NULL || !fOutputs.AddItem(output, last + 1)) {
			fprintf(stderr, "multi_audio: no memory for another %s jack\n",
				fOutputPorts[port].name);
			delete output;
			return;
		}
		fNextOutputId++;
		return;
	}

	for (int32 i = fOutputs.CountItems() - 1; i >= 0 && freeJacks > 1;
			i--) {
		node_output* output = (node_output*)fOutputs.ItemAt(i);
		if (output->fPort != port || output->fOutput.source.id == port
			|| output->fOutput.destination != media_destination::null)
			continue;

		fOutputs.RemoveItem(i);
		BAutolock recordLocker(fRecordLock);
		delete output->fBufferGroup;
		delete output;
		freeJacks--;
	}
}


/*!	Whether a connected input other than \a except plays into \a channel. */
bool
MultiAudioNode::_ChannelFed(int32 channel, const node_input* except)
{
	for (int32 i = 0; node_input* input = (node_input*)fInputs.ItemAt(i);
			i++) {
		if (input == except || input->fInput.source == media_source::null)
			continue;
		if (channel >= input->fChannelId && channel < input->fChannelId
				+ (int32)input->fFormat.u.raw_audio.channel_count)
			return true;
	}
	return false;
}


/*!	Silences \a channel in every playback buffer. Called with fBufferLock
	held, for a channel nothing plays into any more: the output thread only
	writes the channels of connected inputs.
*/
void
MultiAudioNode::_SilenceChannel(int32 channel)
{
	const multi_buffer_list& list = fDevice->BufferList();
	uint32 format = fOutputPreferredFormat.u.raw_audio.format;
	size_t sampleSize = format & media_raw_audio_format::B_AUDIO_SIZE_MASK;
	uint8 silence = silence_byte(format);

	for (int32 cycle = 0; cycle < list.return_playback_buffers; cycle++) {
		char* dst = _PlaybackBuffer(cycle, channel);
		if (dst == NULL)
			continue;
		size_t stride = _PlaybackStride(cycle, channel);
		for (uint32 i = 0; i < list.return_playback_buffer_size; i++) {
			memset(dst, silence, sampleSize);
			dst += stride;
		}
	}
}


/*static*/ status_t
MultiAudioNode::_OutputThreadEntry(void* data)
{
	CALLED();
	return static_cast<MultiAudioNode*>(data)->_OutputThread();
}


status_t
MultiAudioNode::_SetNodeInputFrameRate(float frameRate)
{
	// check whether the frame rate is supported
	uint32 multiAudioRate = MultiAudio::convert_from_sample_rate(frameRate);
	if ((fDevice->Description().output_rates & multiAudioRate) == 0)
		return B_BAD_VALUE;

	BAutolock locker(fBufferLock);

	// already set?
	if (fDevice->FormatInfo().output.rate == multiAudioRate)
		return B_OK;

	// set the frame rate on the device
	status_t error = fDevice->SetOutputFrameRate(multiAudioRate);
	if (error != B_OK)
		return error;

	if (frameRate <= 0)
		return B_BAD_VALUE;

	// it went fine -- update all formats
	fOutputPreferredFormat.u.raw_audio.frame_rate = frameRate;
	fOutputPreferredFormat.u.raw_audio.buffer_size
		= fDevice->BufferList().return_playback_buffer_size
			* (fOutputPreferredFormat.u.raw_audio.format
				& media_raw_audio_format::B_AUDIO_SIZE_MASK)
			* fOutputPreferredFormat.u.raw_audio.channel_count;

	for (int32 i = 0; node_input* channel = (node_input*)fInputs.ItemAt(i);
			i++) {
		size_t size = playback_buffer_bytes(
			fDevice->BufferList().return_playback_buffer_size,
			channel->fPreferredFormat);
		channel->fPreferredFormat.u.raw_audio.frame_rate = frameRate;
		channel->fPreferredFormat.u.raw_audio.buffer_size = size;

		channel->fFormat.u.raw_audio.frame_rate = frameRate;
		channel->fFormat.u.raw_audio.buffer_size = size;

		channel->fInput.format.u.raw_audio.frame_rate = frameRate;
		channel->fInput.format.u.raw_audio.buffer_size = size;

		// ring positions are frames at the old rate
		_AllocateRing(*channel);
	}
	fPlayFrame = -1;

	// make sure the time base is reset
	fTimeComputer.SetFrameRate(frameRate);

	// update internal latency
	_UpdateInternalLatency(fOutputPreferredFormat);

	return B_OK;
}


status_t
MultiAudioNode::_SetNodeOutputFrameRate(float frameRate)
{
	// check whether the frame rate is supported
	uint32 multiAudioRate = MultiAudio::convert_from_sample_rate(frameRate);
	if ((fDevice->Description().input_rates & multiAudioRate) == 0)
		return B_BAD_VALUE;

	BAutolock locker(fBufferLock);

	// already set?
	if (fDevice->FormatInfo().input.rate == multiAudioRate)
		return B_OK;

	// set the frame rate on the device
	status_t error = fDevice->SetInputFrameRate(multiAudioRate);
	if (error != B_OK)
		return error;

	if (frameRate <= 0
		|| fInputPreferredFormat.u.raw_audio.channel_count <= 0
		|| ((fInputPreferredFormat.u.raw_audio.format
			& media_raw_audio_format::B_AUDIO_SIZE_MASK) == 0))
		return B_BAD_VALUE;

	// it went fine -- update all formats
	fInputPreferredFormat.u.raw_audio.frame_rate = frameRate;
	fInputPreferredFormat.u.raw_audio.buffer_size
		= fDevice->BufferList().return_record_buffer_size
			* (fInputPreferredFormat.u.raw_audio.format
				& media_raw_audio_format::B_AUDIO_SIZE_MASK)
			* fInputPreferredFormat.u.raw_audio.channel_count;

	for (int32 i = 0; node_output* channel = (node_output*)fOutputs.ItemAt(i);
			i++) {
		channel->fPreferredFormat.u.raw_audio.frame_rate = frameRate;
		channel->fPreferredFormat.u.raw_audio.buffer_size = record_buffer_bytes(
			fDevice->BufferList().return_record_buffer_size,
			channel->fPreferredFormat);

		channel->fOutput.format.u.raw_audio.frame_rate = frameRate;
		channel->fOutput.format.u.raw_audio.buffer_size
			= channel->fPreferredFormat.u.raw_audio.buffer_size;
	}

	// make sure the time base is reset
	fTimeComputer.SetFrameRate(frameRate);

	// update internal latency
	_UpdateInternalLatency(fInputPreferredFormat);

	return B_OK;
}


/*!	Changes the device's buffer length and every format that carries it. A
	running stream restarts with its frame count at zero, which the time
	computer is told about the way a replug is handled (_LeaveDeviceGone()),
	so the performance time carries on. Consumers of capture outputs are told
	with ChangeFormat(); the buffer lock keeps the output thread from sending
	meanwhile, as that call requires.
*/
status_t
MultiAudioNode::_SetNodeBufferFrames(uint32 frames)
{
	BAutolock locker(fBufferLock);

	if (fDevice->BufferFrames() == frames)
		return B_OK;

	status_t error = fDevice->SetBufferFrames(frames);
	if (error != B_OK)
		return error;

	const multi_buffer_list& list = fDevice->BufferList();
	PRINT(("buffer frames: requested %" B_PRIu32 ", playback %" B_PRId32
		", record %" B_PRId32 "\n", frames, list.return_playback_buffer_size,
		list.return_record_buffer_size));

	if (fOutputPreferredFormat.u.raw_audio.format != 0) {
		fOutputPreferredFormat.u.raw_audio.buffer_size
			= list.return_playback_buffer_size
				* (fOutputPreferredFormat.u.raw_audio.format
					& media_raw_audio_format::B_AUDIO_SIZE_MASK)
				* fOutputPreferredFormat.u.raw_audio.channel_count;

		for (int32 i = 0; node_input* channel = (node_input*)fInputs.ItemAt(i);
				i++) {
			size_t size = playback_buffer_bytes(
				list.return_playback_buffer_size, channel->fPreferredFormat);
			channel->fPreferredFormat.u.raw_audio.buffer_size = size;
			channel->fFormat.u.raw_audio.buffer_size = size;
			channel->fInput.format.u.raw_audio.buffer_size = size;
			channel->fOldBufferCycle = -1;
			_AllocateRing(*channel);
		}
		fPlayFrame = -1;
		_UpdateInternalLatency(fOutputPreferredFormat);
	}

	if (fInputPreferredFormat.u.raw_audio.format != 0) {
		fInputPreferredFormat.u.raw_audio.buffer_size
			= list.return_record_buffer_size
				* (fInputPreferredFormat.u.raw_audio.format
					& media_raw_audio_format::B_AUDIO_SIZE_MASK)
				* fInputPreferredFormat.u.raw_audio.channel_count;

		for (int32 i = 0;
				node_output* channel = (node_output*)fOutputs.ItemAt(i); i++) {
			size_t oldSize = channel->fOutput.format.u.raw_audio.buffer_size;
			channel->fPreferredFormat.u.raw_audio.buffer_size
				= record_buffer_bytes(list.return_record_buffer_size,
					channel->fPreferredFormat);
			channel->fOutput.format.u.raw_audio.buffer_size
				= channel->fPreferredFormat.u.raw_audio.buffer_size;
			channel->fOldBufferCycle = -1;

			if (channel->fOutput.destination == media_destination::null)
				continue;

			// The group's buffers have the old length, and its size follows
			// the buffer duration, as in Connect().
			if (channel->fOutput.format.u.raw_audio.buffer_size != oldSize) {
				const media_raw_audio_format& raw
					= channel->fOutput.format.u.raw_audio;
				SetBufferDuration(bigtime_t(raw.buffer_size * 10000
					/ ((raw.format & media_raw_audio_format::B_AUDIO_SIZE_MASK)
						* raw.channel_count)
					/ ((int32)(raw.frame_rate / 100))));
				BAutolock recordLocker(fRecordLock);
				delete channel->fBufferGroup;
				channel->fBufferGroup = NULL;
				_AllocateBuffers(*channel);
			}

			// Our own playback took the new length above; asking our own
			// port from here would wait for ourselves.
			if (channel->fOutput.destination.port == ControlPort())
				continue;

			media_format format = channel->fOutput.format;
			error = ChangeFormat(channel->fOutput.source,
				channel->fOutput.destination, &format);
			if (error != B_OK) {
				fprintf(stderr, "multi_audio: the consumer of %s did not "
					"accept the new buffer length: %s\n",
					channel->fOutput.name, strerror(error));
			}
		}
	}

	// The driver restarted its stream, and with it the frame count. Before
	// the output thread runs there is no timeline yet; it starts one.
	if (fThread >= 0)
		fTimeComputer.Resync(system_time());

	return B_OK;
}


void
MultiAudioNode::_UpdateInternalLatency(const media_format& format)
{
	// Without a playback ring to go by, half a buffer of the given format.
	bigtime_t latency = format.u.raw_audio.buffer_size * 10000 / 2
		/ ((format.u.raw_audio.format
				& media_raw_audio_format::B_AUDIO_SIZE_MASK)
			* format.u.raw_audio.channel_count)
		/ ((int32)(format.u.raw_audio.frame_rate / 100));

	// A buffer with start time T has to be queued by the exchange whose slot
	// first reaches T. That slot starts return_playback_buffers - 1 buffers
	// plus the driver's output_latency after the exchange (see
	// _PlaybackSlotFrame()), and T can fall anywhere in it, up to a buffer
	// past its start, since producers do not run in phase with the device.
	// Half a buffer more covers an exchange that runs early against the
	// published clock.
	const multi_buffer_list& list = fDevice->BufferList();
	float rate = fOutputPreferredFormat.u.raw_audio.frame_rate;
	if (fOutputPreferredFormat.u.raw_audio.format != 0 && rate > 0
		&& list.return_playback_buffer_size > 0
		&& list.return_playback_buffers > 0) {
		bigtime_t buffer = bigtime_t(list.return_playback_buffer_size
			* 1000000.0 / rate);
		latency = list.return_playback_buffers * buffer + buffer / 2
			+ fDevice->FormatInfo().output_latency;
	}

	PRINT(("  internal latency = %" B_PRIdBIGTIME "\n", latency));

	bool changed = latency != fInternalLatency;
	fInternalLatency = latency;
	SetEventLatency(fInternalLatency);

	// Producers already connected schedule by the old figure.
	if (!changed)
		return;
	for (int32 i = 0; node_input* input = (node_input*)fInputs.ItemAt(i); i++) {
		if (input->fInput.source == media_source::null)
			continue;
		SendLatencyChange(input->fInput.source, input->fInput.destination,
			EventLatency() + SchedulingLatency());
	}
}
