/*
 * Copyright 2007-2010, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ithamar Adema, ithamar AT unet DOT nl
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include <driver_settings.h>

#include "driver.h"
#include "hda_cs8409.h"

#include <kernel.h>


//#define TRACE_MULTI_AUDIO
#ifdef TRACE_MULTI_AUDIO
#	define TRACE(a...) dprintf("hda: " a)
#else
#	define TRACE(a...) ;
#endif
#define ERROR(a...)	dprintf("hda: " a)


typedef enum {
	B_MIX_GAIN = 1 << 0,
	B_MIX_MUTE = 1 << 1,
	B_MIX_MUX_MIXER = 1 << 2,
	B_MIX_MUX_SELECTOR = 1 << 3
} mixer_type;


static multi_channel_info sChannels[] = {
	{  0, B_MULTI_OUTPUT_CHANNEL,	B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{  1, B_MULTI_OUTPUT_CHANNEL,	B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{  2, B_MULTI_INPUT_CHANNEL,	B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS, 0 },
	{  3, B_MULTI_INPUT_CHANNEL,	B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS, 0 },
	{  4, B_MULTI_OUTPUT_BUS,		B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
			B_CHANNEL_MINI_JACK_STEREO },
	{  5, B_MULTI_OUTPUT_BUS,		B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
			B_CHANNEL_MINI_JACK_STEREO },
	{  6, B_MULTI_INPUT_BUS,		B_CHANNEL_LEFT | B_CHANNEL_STEREO_BUS,
			B_CHANNEL_MINI_JACK_STEREO },
	{  7, B_MULTI_INPUT_BUS,		B_CHANNEL_RIGHT | B_CHANNEL_STEREO_BUS,
			B_CHANNEL_MINI_JACK_STEREO },
};


static int32
format2size(uint32 format)
{
	switch (format) {
		case B_FMT_8BIT_S:
		case B_FMT_16BIT:
			return 2;

		case B_FMT_18BIT:
		case B_FMT_20BIT:
		case B_FMT_24BIT:
		case B_FMT_32BIT:
		case B_FMT_FLOAT:
			return 4;

		default:
			return -1;
	}
}


#define HDA_SETTINGS "hda.settings"

static const uint32 kMaxBufferFrames = 65536;
	// the most frames per buffer a caller may ask for

static struct {
	int32 play_buffer_frames;
	int32 play_buffer_count;
	int32 record_buffer_frames;
	int32 record_buffer_count;
} requested_settings;


void
get_settings_from_file()
{
	const char *item;
	char       *end;
	uint32      value;

	memset(&requested_settings, 0, sizeof(requested_settings));
	dprintf("looking for settings file\n");

	void *settings_handle = load_driver_settings(HDA_SETTINGS);
	if (settings_handle == NULL)
		return;

	item = get_driver_parameter (settings_handle, "play_buffer_frames", NULL,
		NULL);
	if (item) {
		value = strtoul (item, &end, 0);
		if (*end == '\0')
			requested_settings.play_buffer_frames = value;
		}

	item = get_driver_parameter (settings_handle, "play_buffer_count", NULL,
		NULL);
	if (item) {
		value = strtoul (item, &end, 0);
		if (*end == '\0')
			requested_settings.play_buffer_count = value;
	}

	item = get_driver_parameter (settings_handle, "record_buffer_frames", NULL,
		NULL);
	if (item) {
		value = strtoul (item, &end, 0);
		if (*end == '\0')
			requested_settings.record_buffer_frames = value;
	}

	item = get_driver_parameter (settings_handle, "record_buffer_count", NULL,
		NULL);
	if (item) {
		value = strtoul (item, &end, 0);
		if (*end == '\0')
			requested_settings.record_buffer_count = value;
	}

	unload_driver_settings(settings_handle);
}


static status_t
get_description(hda_audio_group* audioGroup, multi_description* data)
{
	data->interface_version = B_CURRENT_INTERFACE_VERSION;
	data->interface_minimum = B_CURRENT_INTERFACE_VERSION;

	strcpy(data->friendly_name, audioGroup->digital
		? "HD Audio (digital)" : "HD Audio");
	strcpy(data->vendor_info, "Haiku");

	int32 inChannels = 0;
	if (audioGroup->record_stream != NULL)
		inChannels = 2;

	int32 outChannels = 0;
	if (audioGroup->playback_stream != NULL)
		outChannels = 2;

	data->output_channel_count = outChannels;
	data->output_bus_channel_count = outChannels;
	data->input_channel_count = inChannels;
	data->input_bus_channel_count = inChannels;
	data->aux_bus_channel_count = 0;

	TRACE("%s: request_channel_count: %" B_PRId32 "\n", __func__,
		data->request_channel_count);

	if (data->request_channel_count >= (int)(sizeof(sChannels)
			/ sizeof(sChannels[0]))) {
		memcpy(data->channels, &sChannels, sizeof(sChannels));
	}

	if (audioGroup->playback_stream != NULL) {
		data->output_rates = audioGroup->playback_stream->sample_rate;
		data->output_formats = audioGroup->playback_stream->sample_format;
	} else {
		data->output_rates = 0;
		data->output_formats = 0;
	}

	if (audioGroup->record_stream != NULL) {
		data->input_rates = audioGroup->record_stream->sample_rate;
		data->input_formats = audioGroup->record_stream->sample_format;
	} else {
		data->input_rates = 0;
		data->input_formats = 0;
	}

	// force existance of 48kHz if variable rates are not supported
	if (data->output_rates == 0)
		data->output_rates = B_SR_48000;
	if (data->input_rates == 0)
		data->input_rates = B_SR_48000;

	data->max_cvsr_rate = 0;
	data->min_cvsr_rate = 0;

	data->lock_sources = B_MULTI_LOCK_INTERNAL;
	data->timecode_sources = 0;
	data->interface_flags = 0;
	if (audioGroup->playback_stream != NULL)
		data->interface_flags |= B_MULTI_INTERFACE_PLAYBACK;
	if (audioGroup->record_stream != NULL)
		data->interface_flags |= B_MULTI_INTERFACE_RECORD;
	data->start_latency = 30000;

	strcpy(data->control_panel, "");

	return B_OK;
}


static status_t
get_enabled_channels(hda_audio_group* audioGroup, multi_channel_enable* data)
{
	data->lock_source = B_MULTI_LOCK_INTERNAL;

	int32 inChannels = 0;
	if (audioGroup->record_stream != NULL)
		inChannels = 2;

	int32 outChannels = 0;
	if (audioGroup->playback_stream != NULL)
		outChannels = 2;

	uint32 enable_bits = 0;
	uint32 maxChannels = min_c(32, inChannels + outChannels);
	for (uint32 i = 0; i < maxChannels; i++)
		B_SET_CHANNEL(&enable_bits, i, true);

	return B_OK;
}


static status_t
get_global_format(hda_audio_group* audioGroup, multi_format_info* data)
{
	data->output_latency = 0;
	data->input_latency = 0;
	data->timecode_kind = 0;

	if (audioGroup->playback_stream != NULL) {
		data->output.format = audioGroup->playback_stream->sample_format;
		data->output.rate = audioGroup->playback_stream->sample_rate;
	} else {
		data->output.format = 0;
		data->output.rate = 0;
	}

	if (audioGroup->record_stream != NULL) {
		data->input.format = audioGroup->record_stream->sample_format;
		data->input.rate = audioGroup->record_stream->sample_rate;
	} else {
		data->input.format = 0;
		data->input.rate = 0;
	}

	return B_OK;
}


static status_t
set_global_format(hda_audio_group* audioGroup, multi_format_info* data)
{
	// TODO: it looks like we're not supposed to fail; fix this!
#if 0
	if ((data->output.format & audioGroup->supported_formats) == 0)
		|| (data->output.rate & audioGroup->supported_rates) == 0)
		return B_BAD_VALUE;
#endif

	// Some codecs only work in the one format they offer; the stream keeps
	// its format then.
	if ((audioGroup->playback_stream != NULL
			&& !hda_cs8409_format_supported(audioGroup->codec,
				data->output.format, data->output.rate))
		|| (audioGroup->record_stream != NULL
			&& !hda_cs8409_format_supported(audioGroup->codec,
				data->input.format, data->input.rate))) {
		return B_BAD_VALUE;
	}

	if (audioGroup->playback_stream != NULL) {
		audioGroup->playback_stream->sample_format = data->output.format;
		audioGroup->playback_stream->sample_rate = data->output.rate;
		audioGroup->playback_stream->sample_size = format2size(
			audioGroup->playback_stream->sample_format);
	}

	if (audioGroup->record_stream != NULL) {
		audioGroup->record_stream->sample_rate = data->input.rate;
		audioGroup->record_stream->sample_format = data->input.format;
		audioGroup->record_stream->sample_size = format2size(
			audioGroup->record_stream->sample_format);
	}

	return B_OK;
}


static void
hda_find_multi_custom_string(hda_widget& widget, char* custom, uint32 size)
{
	const char* device = NULL;
	switch (CONF_DEFAULT_DEVICE(widget.d.pin.config)) {
		case PIN_DEV_LINE_IN:
			device = "Line in";
			break;
		case PIN_DEV_MIC_IN:
			device = "Mic in";
			break;
		case PIN_DEV_LINE_OUT:
			// The colour names a line out's role on desktop boards (green
			// front, black rear, ...). For a microphone it is only the colour:
			// a black mic jack used to show up as "Rear".
			device = "Line out";
			switch (CONF_DEFAULT_COLOR(widget.d.pin.config)) {
				case 1:
					device = "Rear";
					break;
				case 2:
					device = "Side";
					break;
				case 3:
					device = "Line in";
					break;
				case 4:
					device = "Front";
					break;
				case 6:
					device = "Center/Sub";
					break;
				case 9:
					device = "Mic in";
					break;
			}
			break;
		case PIN_DEV_SPDIF_IN:
			device = "SPDIF in";
			break;
		case PIN_DEV_SPDIF_OUT:
			device = "SPDIF out";
			break;
		case PIN_DEV_CD:
			device = "CD";
			break;
		case PIN_DEV_HEAD_PHONE_OUT:
			device = "Headphones";
			break;
		case PIN_DEV_SPEAKER:
			device = "Speaker";
			break;
	}
	if (device == NULL) {
		ERROR("couldn't find a string for widget %" B_PRIu32 " in "
			"hda_find_multi_custom_string()\n", widget.node_id);
	}

	if (device == NULL)
		device = "Other";

	// A built-in device (speaker, microphone array) is better told apart by
	// being internal than by its position, which BIOSes fill in loosely.
	const char* location = NULL;
	if (CONF_DEFAULT_CONNECTIVITY(widget.d.pin.config) == PIN_CONN_FIXED)
		location = "Internal";
	else {
		location = get_widget_location(
			CONF_DEFAULT_LOCATION(widget.d.pin.config));
	}
	snprintf(custom, size, "%s%s%s", location ? location : "",
		location ? " " : "", device);
}


/*!	Whether the BIOS says nothing is wired to this pin. Such pins still appear
	in the codec's connection lists, but a control for them only adds a
	slider that does nothing (on a ThinkPad T470s: two extra "Speaker" and a
	nameless one).
*/
static bool
hda_pin_is_unconnected(hda_widget& widget)
{
	return widget.type == WT_PIN_COMPLEX
		&& CONF_DEFAULT_CONNECTIVITY(widget.d.pin.config) == PIN_CONN_NONE;
}


/*!	Whether an input of a selector or mixer gets an entry in its source menu.
	hda_create_mux_control() and the two mux_*() mappings must agree on this,
	or a menu entry selects another connection than it names.
*/
static bool
hda_mux_lists_input(hda_widget* input)
{
	return input != NULL && input->type == WT_PIN_COMPLEX
		&& !hda_pin_is_unconnected(*input);
}


/*!	The pin an input converter records from, following the active input of
	selectors and mixers, or NULL if there is none.
*/
static hda_widget*
hda_input_source_pin(hda_audio_group* audioGroup, hda_widget& widget)
{
	hda_widget* current = &widget;
	for (uint32 depth = 0; depth < 16 && current != NULL; depth++) {
		if (current->type == WT_PIN_COMPLEX)
			return current;
		if (current->num_inputs == 0 || current->active_input < 0
			|| (uint32)current->active_input >= current->num_inputs)
			return NULL;
		current = hda_audio_group_get_widget(audioGroup,
			current->inputs[current->active_input]);
	}
	return NULL;
}


static int32
hda_create_group_control(hda_multi *multi, uint32 *index, int32 parent,
	enum strind_id string, const char* name)
{
	// The codec decides how many controls there are: no more than fit.
	if (*index >= MULTI_MAX_CONTROLS)
		return parent;

	uint32 i = *index;
	(*index)++;
	multi->controls[i].mix_control.id = MULTI_CONTROL_FIRSTID + i;
	multi->controls[i].mix_control.parent = parent;
	multi->controls[i].mix_control.flags = B_MULTI_MIX_GROUP;
	multi->controls[i].mix_control.master = MULTI_CONTROL_MASTERID;
	multi->controls[i].mix_control.string = string;
	if (name)
		strcpy(multi->controls[i].mix_control.name, name);

	return multi->controls[i].mix_control.id;
}


static void
hda_create_channel_control(hda_multi* multi, uint32* index, int32 parent,
	int32 string, hda_widget& widget, bool input, uint32 capabilities,
	int32 inputIndex, bool& gain, bool& mute)
{
	uint32 i = *index, id;
	hda_multi_mixer_control control;

	// mute and two gains at most
	if (i + 3 > MULTI_MAX_CONTROLS)
		return;

	control.nid = widget.node_id;
	control.input = input;
	control.mute = 0;
	control.gain = 0;
	control.capabilities = capabilities;
	control.index = inputIndex;
	control.mix_control.master = MULTI_CONTROL_MASTERID;
	control.mix_control.parent = parent;

	if (mute && (capabilities & AMP_CAP_MUTE) != 0) {
		control.mix_control.id = MULTI_CONTROL_FIRSTID + i;
		control.mix_control.flags = B_MULTI_MIX_ENABLE;
		control.mix_control.string = S_MUTE;
		control.type = B_MIX_MUTE;
		multi->controls[i++] = control;
		TRACE("control nid %" B_PRIu32 " mute\n", control.nid);
		mute = false;
	}

	if (gain && AMP_CAP_NUM_STEPS(capabilities) >= 1) {
		control.mix_control.gain.granularity = AMP_CAP_STEP_SIZE(capabilities);
		control.mix_control.gain.min_gain = (0.0 - AMP_CAP_OFFSET(capabilities))
			* control.mix_control.gain.granularity;
		control.mix_control.gain.max_gain = (AMP_CAP_NUM_STEPS(capabilities)
				- AMP_CAP_OFFSET(capabilities))
			* control.mix_control.gain.granularity;

		control.mix_control.id = MULTI_CONTROL_FIRSTID + i;
		control.mix_control.flags = B_MULTI_MIX_GAIN;
		control.mix_control.string = S_null;
		control.type = B_MIX_GAIN;
		strcpy(control.mix_control.name, "Gain");
		multi->controls[i++] = control;
		id = control.mix_control.id;

		// second channel
		control.mix_control.id = MULTI_CONTROL_FIRSTID + i;
		control.mix_control.master = id;
		multi->controls[i++] = control;
		TRACE("control nid %" B_PRIu32 " %f min %f max %f\n", control.nid,
			control.mix_control.gain.granularity,
			control.mix_control.gain.min_gain,
			control.mix_control.gain.max_gain);
		gain = false;
	}

	*index = i;
}


/*!	Appends " <number>" to \a name, cutting the name short when the buffer
	of \a size bytes cannot hold both.
*/
static void
hda_append_number(char* name, size_t size, uint32 number)
{
	char suffix[12];
	size_t suffixLength = snprintf(suffix, sizeof(suffix), " %" B_PRIu32,
		number);
	size_t length = min_c(strlen(name), size - 1 - suffixLength);
	strlcpy(name + length, suffix, size - length);
}


static void
hda_create_mux_control(hda_multi *multi, uint32 *index, int32 parent,
	hda_widget& widget)
{
	uint32 i = *index, parent2;
	hda_multi_mixer_control control;
	hda_audio_group *audioGroup = multi->group;

	// the mux and one value per input at most
	if ((uint64)i + 1 + widget.num_inputs > MULTI_MAX_CONTROLS)
		return;

	control.nid = widget.node_id;
	control.input = true;
	control.mute = 0;
	control.gain = 0;
	control.mix_control.master = MULTI_CONTROL_MASTERID;
	control.mix_control.parent = parent;
	control.mix_control.id = MULTI_CONTROL_FIRSTID + i;
	control.mix_control.flags = B_MULTI_MIX_MUX;
	control.mix_control.string = S_null;
	control.type = widget.type == WT_AUDIO_MIXER
		? B_MIX_MUX_MIXER : B_MIX_MUX_SELECTOR;
	multi->controls[i] = control;
	strcpy(multi->controls[i].mix_control.name, "");
	i++;
	parent2 = control.mix_control.id;
	uint32 first = i;

	for (uint32 j = 0; j < widget.num_inputs; j++) {
		hda_widget *input =
			hda_audio_group_get_widget(audioGroup, widget.inputs[j]);
		if (!hda_mux_lists_input(input))
			continue;
		control.nid = widget.node_id;
		control.input = true;
		control.mix_control.id = MULTI_CONTROL_FIRSTID + i;
		control.mix_control.flags = B_MULTI_MIX_MUX_VALUE;
		control.mix_control.parent = parent2;
		control.mix_control.string = S_null;
		multi->controls[i] = control;
		hda_find_multi_custom_string(*input,
			multi->controls[i].mix_control.name,
			sizeof(multi->controls[i].mix_control.name));
		i++;
	}

	// Pins with identical configs (five "Speaker" on Parallels) would make
	// entries nobody can tell apart; number them instead.
	for (uint32 k = first; k < i; k++) {
		char* name = multi->controls[k].mix_control.name;
		size_t size = sizeof(multi->controls[k].mix_control.name);
		uint32 number = 1;
		for (uint32 j = k + 1; j < i; j++) {
			char* other = multi->controls[j].mix_control.name;
			if (strcmp(other, name) == 0)
				hda_append_number(other, size, ++number);
		}
		if (number > 1)
			hda_append_number(name, size, 1);
	}

	*index = i;
}


static void
hda_create_control_for_complex(hda_multi* multi, uint32* index, uint32 parent,
	hda_widget& widget, bool& gain, bool& mute)
{
	hda_audio_group* audioGroup = multi->group;

	switch (widget.type) {
		case WT_AUDIO_OUTPUT:
		case WT_AUDIO_MIXER:
		case WT_AUDIO_SELECTOR:
		case WT_PIN_COMPLEX:
			break;
		default:
			return;
	}

	if ((widget.flags & WIDGET_FLAG_WIDGET_PATH) != 0)
		return;

	TRACE("  create widget nid %" B_PRIu32 "\n", widget.node_id);
	hda_create_channel_control(multi, index, parent, 0,
		widget, false, widget.capabilities.output_amplifier, 0, gain, mute);

	if (!gain && !mute) {
		widget.flags |= WIDGET_FLAG_WIDGET_PATH;
		return;
	}

	if (widget.type == WT_AUDIO_MIXER) {
		hda_create_channel_control(multi, index, parent, 0,
			widget, true, widget.capabilities.input_amplifier, 0, gain, mute);
		if (!gain && !mute) {
			widget.flags |= WIDGET_FLAG_WIDGET_PATH;
			return;
		}
	}

	if (widget.type != WT_AUDIO_OUTPUT && widget.num_inputs > 0) {
		hda_widget& child = *hda_audio_group_get_widget(audioGroup,
			widget.inputs[widget.active_input]);
		hda_create_control_for_complex(multi, index, parent, child, gain, mute);
	}

	widget.flags |= WIDGET_FLAG_WIDGET_PATH;
}


//!	Adds one record gain group for the given amplifier, at most two in all.
static void
hda_create_record_gain_control(hda_multi* multi, uint32* index, int32 parent,
	hda_widget& widget, bool input, uint32 capabilities, int32 inputIndex,
	uint32& stages)
{
	if (stages >= 2 || AMP_CAP_NUM_STEPS(capabilities) < 1)
		return;

	TRACE("  create record gain for nid %" B_PRIu32 " (%s amp)\n",
		widget.node_id, input ? "input" : "output");
	int32 group = hda_create_group_control(multi, index, parent, S_null,
		stages == 0 ? "Input" : "Boost");
	bool gain = true, mute = true;
	hda_create_channel_control(multi, index, group, 0, widget, input,
		capabilities, inputIndex, gain, mute);
	stages++;
}


/*!	Publishes the record gain of an ADC without an input amplifier: follows
	its active input towards the pin and uses the first two amplifiers on the
	way, for example a capture selector's input amplifier ("Input") and the
	output amplifier of the mux before it, which works as a mic boost
	("Boost").
*/
static void
hda_create_record_path_controls(hda_multi* multi, uint32* index,
	int32 parent, hda_widget& converter)
{
	hda_audio_group* audioGroup = multi->group;
	hda_widget* widget = &converter;
	uint32 stages = 0;

	// The bound also protects against loops in the connection lists.
	for (uint32 depth = 0; widget != NULL && depth < 8 && stages < 2;
			depth++) {
		// A pin has a single input, and its output amplifier is on its
		// playback side.
		int32 connection = 0;
		if (widget->type != WT_PIN_COMPLEX) {
			connection = max_c(widget->active_input, 0);
			hda_create_record_gain_control(multi, index, parent, *widget,
				false, widget->capabilities.output_amplifier, 0, stages);
		}
		hda_create_record_gain_control(multi, index, parent, *widget, true,
			widget->capabilities.input_amplifier, connection, stages);

		if (widget->type == WT_PIN_COMPLEX
			|| (uint32)connection >= widget->num_inputs)
			break;
		widget = hda_audio_group_get_widget(audioGroup,
			widget->inputs[connection]);
	}
}


/*!	Publishes a "Source" menu for an ADC without an input amplifier, on the
	first selector or mixer on its record path that can choose between at
	least two pins, which need not be the widget right in front of the ADC.
	The search stops at a widget that also feeds an output: choosing a source
	there would change playback, and for a mixer set_mix() would mute every
	other input, the DAC's too.
*/
static void
hda_create_record_source_control(hda_multi* multi, uint32* index,
	int32 parent, hda_widget& converter)
{
	hda_audio_group* audioGroup = multi->group;
	hda_widget* widget = &converter;

	// The bound also protects against loops in the connection lists.
	for (uint32 depth = 0; widget != NULL && depth < 8; depth++) {
		if (widget->type == WT_PIN_COMPLEX
			|| (widget->flags & WIDGET_FLAG_OUTPUT_PATH) != 0)
			break;
		if (widget->type == WT_AUDIO_SELECTOR
			|| widget->type == WT_AUDIO_MIXER) {
			uint32 sources = 0;
			for (uint32 j = 0; j < widget->num_inputs; j++) {
				if (hda_mux_lists_input(hda_audio_group_get_widget(audioGroup,
						widget->inputs[j])))
					sources++;
			}
			if (sources >= 2) {
				TRACE("  create record source mux for nid %" B_PRIu32 "\n",
					widget->node_id);
				int32 group = hda_create_group_control(multi, index, parent,
					S_null, "Source");
				hda_create_mux_control(multi, index, group, *widget);
				break;
			}
		}

		int32 connection = max_c(widget->active_input, 0);
		if ((uint32)connection >= widget->num_inputs)
			break;
		widget = hda_audio_group_get_widget(audioGroup,
			widget->inputs[connection]);
	}
}


static status_t
hda_create_controls_list(hda_multi* multi)
{
	uint32 index = 0;
	hda_audio_group* audioGroup = multi->group;

	uint32 parent = hda_create_group_control(multi, &index, 0, S_OUTPUT, NULL);
	uint32 parent2;

	for (uint32 i = 0; i < audioGroup->widget_count; i++) {
		hda_widget& complex = audioGroup->widgets[i];
		char name[48];

		if (complex.type != WT_PIN_COMPLEX)
			continue;
		if (!PIN_CAP_IS_OUTPUT(complex.d.pin.capabilities))
			continue;
		if ((complex.flags & WIDGET_FLAG_OUTPUT_PATH) == 0)
			continue;
		if (hda_pin_is_unconnected(complex))
			continue;

		TRACE("create complex nid %" B_PRIu32 "\n", complex.node_id);
		hda_find_multi_custom_string(complex, name, sizeof(name));
		parent2 = hda_create_group_control(multi, &index, parent, S_null, name);
		bool gain = true, mute = true;

		hda_create_control_for_complex(multi, &index, parent2, complex, gain,
			mute);
	}

	for (uint32 i = 0; i < audioGroup->widget_count; i++) {
		hda_widget& widget = audioGroup->widgets[i];

		if (widget.type != WT_AUDIO_MIXER)
			continue;
		if ((widget.flags & WIDGET_FLAG_WIDGET_PATH) != 0)
			continue;

		TRACE("create widget nid %" B_PRIu32 "\n", widget.node_id);

		if (AMP_CAP_NUM_STEPS(widget.capabilities.input_amplifier) >= 1) {
			for (uint32 j = 0; j < widget.num_inputs; j++) {
				hda_widget* complex = hda_audio_group_get_widget(audioGroup,
					widget.inputs[j]);
				char name[48];
				if (complex->type != WT_PIN_COMPLEX)
					continue;
				if (!PIN_CAP_IS_INPUT(complex->d.pin.capabilities))
					continue;
				if ((complex->flags & WIDGET_FLAG_OUTPUT_PATH) != 0)
					continue;
				if (hda_pin_is_unconnected(*complex))
					continue;
				TRACE("  create widget input nid %" B_PRIu32 "\n",
					widget.inputs[j]);
				hda_find_multi_custom_string(*complex, name, sizeof(name));
				parent2 = hda_create_group_control(multi, &index,
					parent, S_null, name);
				bool gain = true, mute = true;
				hda_create_channel_control(multi, &index, parent2, 0, widget,
					true, widget.capabilities.input_amplifier, j, gain, mute);
			}
		}

		widget.flags |= WIDGET_FLAG_WIDGET_PATH;
	}

	parent = hda_create_group_control(multi, &index, 0, S_INPUT, NULL);

	for (uint32 i = 0; i < audioGroup->widget_count; i++) {
		hda_widget& widget = audioGroup->widgets[i];

		if (widget.type != WT_AUDIO_INPUT)
			continue;

		uint32 capabilities = widget.capabilities.input_amplifier;
		if (AMP_CAP_NUM_STEPS(capabilities) < 1) {
			if ((widget.flags & WIDGET_FLAG_INPUT_PATH) != 0) {
				hda_create_record_path_controls(multi, &index, parent,
					widget);
			}
			continue;
		}

		// A converter the input tree found no source for records nothing.
		if ((widget.flags & WIDGET_FLAG_INPUT_PATH) == 0)
			continue;

		// Name the group after what it records: three groups all called
		// "Input" could not be told apart.
		char name[48];
		hda_widget* source = hda_input_source_pin(audioGroup, widget);
		if (source != NULL)
			hda_find_multi_custom_string(*source, name, sizeof(name));
		else
			strlcpy(name, "Input", sizeof(name));
		parent2 = hda_create_group_control(multi, &index,
			parent, S_null, name);
		bool gain = true, mute = true;
		hda_create_channel_control(multi, &index, parent2, 0,
			widget, true, capabilities, 0, gain, mute);

		if (widget.num_inputs > 1) {
			TRACE("  create mux for nid %" B_PRIu32 "\n", widget.node_id);
			hda_create_mux_control(multi, &index, parent2, widget);
			continue;
		}

		hda_widget *mixer = hda_audio_group_get_widget(audioGroup,
			widget.inputs[0]);
		if (mixer->type != WT_AUDIO_MIXER && mixer->type != WT_AUDIO_SELECTOR)
			continue;
		TRACE("  create mixer nid %" B_PRIu32 "\n", mixer->node_id);
		hda_create_mux_control(multi, &index, parent2, *mixer);
	}

	// The source menus come last: multi_audio saves mixer values by control
	// id, and the ids of the controls above must not move.
	for (uint32 i = 0; i < audioGroup->widget_count; i++) {
		hda_widget& widget = audioGroup->widgets[i];

		if (widget.type == WT_AUDIO_INPUT
			&& AMP_CAP_NUM_STEPS(widget.capabilities.input_amplifier) < 1
			&& (widget.flags & WIDGET_FLAG_INPUT_PATH) != 0) {
			hda_create_record_source_control(multi, &index, parent, widget);
		}
	}

	multi->control_count = index;
	TRACE("multi->control_count %" B_PRIu32 "\n", multi->control_count);
	return B_OK;
}


static status_t
list_mix_controls(hda_audio_group* audioGroup, multi_mix_control_info* mmci)
{
	multi_mix_control *mmc = mmci->controls;
	if (mmci->control_count < 24)
		return B_ERROR;

	if (hda_create_controls_list(audioGroup->multi) < B_OK)
		return B_ERROR;
	if (audioGroup->multi->control_count > (uint32)mmci->control_count)
		return B_BAD_VALUE;
	for (uint32 i = 0; i < audioGroup->multi->control_count; i++) {
		mmc[i] = audioGroup->multi->controls[i].mix_control;
	}

	mmci->control_count = audioGroup->multi->control_count;
	return B_OK;
}


static status_t
list_mix_connections(hda_audio_group* audioGroup,
	multi_mix_connection_info* data)
{
	// data points to userland
	int32 count = 0;
	if (user_memcpy(&data->actual_count, &count, sizeof(count)) != B_OK)
		return B_BAD_ADDRESS;
	return B_OK;
}


static status_t
list_mix_channels(hda_audio_group* audioGroup, multi_mix_channel_info *data)
{
	return B_OK;
}


static status_t
get_control_gain_mute(hda_audio_group* audioGroup,
	hda_multi_mixer_control *control, uint32 *resp)
{
	uint32 verb[2];
	verb[0] = MAKE_VERB(audioGroup->codec->addr,
		control->nid,
		VID_GET_AMPLIFIER_GAIN_MUTE,
		(control->input ? AMP_GET_INPUT : AMP_GET_OUTPUT)
		| AMP_GET_LEFT_CHANNEL | AMP_GET_INPUT_INDEX(control->index));
	verb[1] = MAKE_VERB(audioGroup->codec->addr,
		control->nid,
		VID_GET_AMPLIFIER_GAIN_MUTE,
		(control->input ? AMP_GET_INPUT : AMP_GET_OUTPUT)
		| AMP_GET_RIGHT_CHANNEL | AMP_GET_INPUT_INDEX(control->index));
	return hda_send_verbs(audioGroup->codec, verb, resp, 2);
}


/*!	The menu of a mux control lists only the pin complexes among the
	widget's inputs (see hda_create_mux_control()). Converts a menu index to
	the widget's connection index; returns -1 when there is no such entry.
*/
static int32
mux_menu_to_connection(hda_audio_group* audioGroup, uint32 nid, uint32 item)
{
	hda_widget* widget = hda_audio_group_get_widget(audioGroup, nid);
	if (widget == NULL)
		return -1;
	uint32 count = 0;
	for (uint32 j = 0; j < widget->num_inputs; j++) {
		hda_widget* input = hda_audio_group_get_widget(audioGroup,
			widget->inputs[j]);
		if (!hda_mux_lists_input(input))
			continue;
		if (count++ == item)
			return j;
	}
	return -1;
}


//!	The reverse of mux_menu_to_connection(); -1 for an input not in the menu.
static int32
mux_connection_to_menu(hda_audio_group* audioGroup, uint32 nid,
	uint32 connection)
{
	hda_widget* widget = hda_audio_group_get_widget(audioGroup, nid);
	if (widget == NULL || connection >= widget->num_inputs)
		return -1;
	uint32 count = 0;
	for (uint32 j = 0; j < widget->num_inputs; j++) {
		hda_widget* input = hda_audio_group_get_widget(audioGroup,
			widget->inputs[j]);
		if (!hda_mux_lists_input(input))
			continue;
		if (j == connection)
			return count;
		count++;
	}
	return -1;
}


static status_t
get_mix(hda_audio_group* audioGroup, multi_mix_value_info * mmvi)
{
	int32 id;
	hda_multi_mixer_control *control = NULL;
	for (int32 i = 0; i < mmvi->item_count; i++) {
		id = mmvi->values[i].id - MULTI_CONTROL_FIRSTID;
		if (id < 0 || id >= (int32)audioGroup->multi->control_count) {
			dprintf("hda: get_mix : invalid control id requested : %" B_PRId32
				"\n", id);
			continue;
		}
		control = &audioGroup->multi->controls[id];

		if ((control->mix_control.flags
				& (B_MULTI_MIX_GAIN | B_MULTI_MIX_ENABLE)) != 0) {
			uint32 resp[2];
			status_t status = get_control_gain_mute(audioGroup, control, resp);
			if (status != B_OK)
				return status;
			if ((control->mix_control.flags & B_MULTI_MIX_ENABLE) != 0) {
				mmvi->values[i].enable = (resp[0] & AMP_MUTE) != 0;
				TRACE("get_mix: %" B_PRId32 " mute: %d\n", control->nid,
					mmvi->values[i].enable);
			} else if ((control->mix_control.flags & B_MULTI_MIX_GAIN) != 0) {
				uint32 value;
				if (control->mix_control.master == MULTI_CONTROL_MASTERID)
					value = resp[0] & AMP_GAIN_MASK;
				else
					value = resp[1] & AMP_GAIN_MASK;
				mmvi->values[i].gain = (0.0 + value - AMP_CAP_OFFSET(control->capabilities))
						* AMP_CAP_STEP_SIZE(control->capabilities);
				TRACE("get_mix: %" B_PRId32 " gain: %f (%" B_PRIu32 ")\n",
					control->nid, mmvi->values[i].gain, value);
			}

		} else if (control->type == B_MIX_MUX_MIXER) {
			hda_widget* mixer = hda_audio_group_get_widget(audioGroup,
				control->nid);
			mmvi->values[i].mux = 0;
			for (uint32 j = 0; j < mixer->num_inputs; j++) {
				uint32 verb = MAKE_VERB(audioGroup->codec->addr,
					control->nid, VID_GET_AMPLIFIER_GAIN_MUTE, AMP_GET_INPUT
					| AMP_GET_LEFT_CHANNEL | AMP_GET_INPUT_INDEX(j));
				uint32 resp;
				status_t status = hda_send_verbs(audioGroup->codec, &verb,
					&resp, 1);
				if (status != B_OK)
					return status;
				TRACE("get_mix: %" B_PRId32 " mixer %" B_PRIu32
					" is %smute\n", control->nid,
					j, (resp & AMP_MUTE) != 0 ? "" : "un");
				int32 item = mux_connection_to_menu(audioGroup,
					control->nid, j);
				if ((resp & AMP_MUTE) == 0 && item >= 0) {
					mmvi->values[i].mux = item;
#ifndef TRACE_MULTI_AUDIO
					break;
#endif
				}
			}
			TRACE("get_mix: %" B_PRId32 " mixer: %" B_PRIu32 "\n",
				control->nid, mmvi->values[i].mux);
		} else if (control->type == B_MIX_MUX_SELECTOR) {
			uint32 verb = MAKE_VERB(audioGroup->codec->addr, control->nid,
				VID_GET_CONNECTION_SELECT, 0);
			uint32 resp;
			status_t status = hda_send_verbs(audioGroup->codec, &verb, &resp,
				1);
			if (status != B_OK)
				return status;
			int32 item = mux_connection_to_menu(audioGroup, control->nid,
				resp & 0xff);
			mmvi->values[i].mux = item >= 0 ? item : 0;
			TRACE("get_mix: %" B_PRId32 " selector: %" B_PRIu32 "\n",
				control->nid, mmvi->values[i].mux);
		}
	}
	return B_OK;
}


/*!	Applies as many of the values as possible; if the codec did not answer
	for some of them, the last error is returned.
*/
static status_t
set_mix(hda_audio_group* audioGroup, multi_mix_value_info * mmvi)
{
	status_t result = B_OK;
	int32 id;
	hda_multi_mixer_control *control = NULL;
	for (int32 i = 0; i < mmvi->item_count; i++) {
		id = mmvi->values[i].id - MULTI_CONTROL_FIRSTID;
		if (id < 0 || id >= (int32)audioGroup->multi->control_count) {
			dprintf("set_mix : invalid control id requested : %" B_PRId32 "\n",
				id);
			continue;
		}
		control = &audioGroup->multi->controls[id];

		if ((control->mix_control.flags & B_MULTI_MIX_ENABLE) != 0) {
			control->mute = (mmvi->values[i].enable ? AMP_MUTE : 0);
			TRACE("set_mix: %" B_PRId32 " mute: %" B_PRIx32 "\n", control->nid,
				control->mute);
			uint32 resp[2];
			status_t status = get_control_gain_mute(audioGroup, control, resp);
			if (status != B_OK) {
				result = status;
				continue;
			}

			uint32 verb[2];
			verb[0] = MAKE_VERB(audioGroup->codec->addr,
				control->nid,
				VID_SET_AMPLIFIER_GAIN_MUTE,
				(control->input ? AMP_SET_INPUT : AMP_SET_OUTPUT)
				| AMP_SET_LEFT_CHANNEL
				| AMP_SET_INPUT_INDEX(control->index)
				| control->mute
				| (resp[0] & AMP_GAIN_MASK));
			TRACE("set_mix: sending verb to %" B_PRId32 ": %" B_PRIx32 " %"
				B_PRIx32 " %x %lx\n", control->nid,
				control->mute, resp[0] & AMP_GAIN_MASK, control->input,
				(control->input ? AMP_SET_INPUT : AMP_SET_OUTPUT)
				| AMP_SET_LEFT_CHANNEL
				| AMP_SET_INPUT_INDEX(control->index)
				| control->mute
				| (resp[0] & AMP_GAIN_MASK));
			verb[1] = MAKE_VERB(audioGroup->codec->addr,
				control->nid,
				VID_SET_AMPLIFIER_GAIN_MUTE,
				(control->input ? AMP_SET_INPUT : AMP_SET_OUTPUT)
				| AMP_SET_RIGHT_CHANNEL
				| AMP_SET_INPUT_INDEX(control->index)
				| control->mute
				| (resp[1] & AMP_GAIN_MASK));
			TRACE("set_mix: ctrl2 sending verb to %" B_PRId32 ": %" B_PRIx32
				" %" B_PRIx32 " %x\n", control->nid, control->mute,
				resp[1] & AMP_GAIN_MASK, control->input);
			status = hda_send_verbs(audioGroup->codec, verb, NULL, 2);
			if (status != B_OK)
				result = status;
		} else if ((control->mix_control.flags & B_MULTI_MIX_GAIN) != 0) {
			hda_multi_mixer_control *control2 = NULL;
			if (i+1<mmvi->item_count) {
				id = mmvi->values[i + 1].id - MULTI_CONTROL_FIRSTID;
				if (id < 0 || id >= (int32)audioGroup->multi->control_count) {
					dprintf("set_mix : invalid control id requested : %"
						B_PRId32 "\n", id);
				} else {
					control2 = &audioGroup->multi->controls[id];
					if (control2->mix_control.master != control->mix_control.id)
						control2 = NULL;
				}
			}

			if (control->mix_control.master == MULTI_CONTROL_MASTERID) {
				control->gain = (uint32)(mmvi->values[i].gain
					/ AMP_CAP_STEP_SIZE(control->capabilities)
					+ AMP_CAP_OFFSET(control->capabilities));
			}

			if (control2
				&& control2->mix_control.master != MULTI_CONTROL_MASTERID) {
				control2->gain = (uint32)(mmvi->values[i+1].gain
					/ AMP_CAP_STEP_SIZE(control2->capabilities)
					+ AMP_CAP_OFFSET(control2->capabilities));
			}
			TRACE("set_mix: %" B_PRId32 " gain: %" B_PRIx32 " and %" B_PRId32
				" gain: %" B_PRIx32 "\n", control->nid, control->gain,
				control2->nid, control2->gain);
			uint32 resp[2];
			status_t status = get_control_gain_mute(audioGroup, control, resp);
			if (status != B_OK) {
				result = status;
				if (control2)
					i++;
				continue;
			}
			control->mute = resp[0] & AMP_MUTE;
			if (control2)
				control2->mute = resp[1] & AMP_MUTE;

			uint32 verb[2];
			verb[0] = MAKE_VERB(audioGroup->codec->addr,
				control->nid,
				VID_SET_AMPLIFIER_GAIN_MUTE,
				(control->input ? AMP_SET_INPUT : AMP_SET_OUTPUT)
				| AMP_SET_LEFT_CHANNEL
				| AMP_SET_INPUT_INDEX(control->index)
				| (control->mute & AMP_MUTE)
				| (control->gain & AMP_GAIN_MASK));
			TRACE("set_mix: sending verb to %" B_PRId32 ": %" B_PRIx32 " %"
				B_PRIx32 " %x %lx\n", control->nid,
				control->mute, control->gain, control->input,
				(control->input ? AMP_SET_INPUT : AMP_SET_OUTPUT)
				| AMP_SET_LEFT_CHANNEL
				| AMP_SET_INPUT_INDEX(control->index)
				| (control->mute & AMP_MUTE)
				| (control->gain & AMP_GAIN_MASK));
			if (control2) {
				verb[1] = MAKE_VERB(audioGroup->codec->addr,
					control2->nid,
					VID_SET_AMPLIFIER_GAIN_MUTE,
					(control->input ? AMP_SET_INPUT : AMP_SET_OUTPUT)
					| AMP_SET_RIGHT_CHANNEL
					| AMP_SET_INPUT_INDEX(control->index)
					| (control2->mute & AMP_MUTE)
					| (control2->gain & AMP_GAIN_MASK));
				TRACE("set_mix: ctrl2 sending verb to %" B_PRId32 ": %"
					B_PRIx32 " %" B_PRIx32 " %x\n", control2->nid,
					control2->mute, control2->gain, control2->input);
			}
			status = hda_send_verbs(audioGroup->codec, verb, NULL,
				control2 ? 2 : 1);
			if (status != B_OK)
				result = status;

			if (control2)
				i++;
		} else if (control->type == B_MIX_MUX_MIXER) {
			TRACE("set_mix: %" B_PRId32 " mixer: %" B_PRIu32 "\n",
				control->nid, mmvi->values[i].mux);
			int32 connection = mux_menu_to_connection(audioGroup,
				control->nid, mmvi->values[i].mux);
			if (connection < 0) {
				dprintf("hda: invalid mixer input %" B_PRIu32 " for widget %"
					B_PRIu32 "\n", mmvi->values[i].mux, control->nid);
				continue;
			}
			hda_widget *mixer = hda_audio_group_get_widget(audioGroup,
				control->nid);
			uint32 verb[mixer->num_inputs];
			for (uint32 j = 0; j < mixer->num_inputs; j++) {
				verb[j] = MAKE_VERB(audioGroup->codec->addr,
					control->nid, VID_SET_AMPLIFIER_GAIN_MUTE, AMP_SET_INPUT
					| AMP_SET_LEFT_CHANNEL | AMP_SET_RIGHT_CHANNEL
					| AMP_SET_INPUT_INDEX(j)
					| ((uint32)connection == j ? 0 : AMP_MUTE));
				TRACE("set_mix: %" B_PRId32 " mixer %smuting %" B_PRIu32 " (%"
					B_PRIu32 ")\n", control->nid,
					((uint32)connection == j) ? "un" : "", j, verb[j]);
			}
			status_t status = hda_send_verbs(audioGroup->codec, verb, NULL,
				mixer->num_inputs);
			if (status != B_OK) {
				dprintf("hda: Setting mixer %" B_PRId32 " failed on widget %"
					B_PRIu32 "!\n", mmvi->values[i].mux, control->nid);
				result = status;
			}
		} else if (control->type == B_MIX_MUX_SELECTOR) {
			// A value outside the menu would end up in other bits of the
			// verb; the codec then does not answer at all.
			int32 connection = mux_menu_to_connection(audioGroup,
				control->nid, mmvi->values[i].mux);
			if (connection < 0) {
				dprintf("hda: invalid selector input %" B_PRIu32
					" for widget %" B_PRIu32 "\n", mmvi->values[i].mux,
					control->nid);
				continue;
			}
			uint32 verb = MAKE_VERB(audioGroup->codec->addr, control->nid,
				VID_SET_CONNECTION_SELECT, connection);
			status_t status = hda_send_verbs(audioGroup->codec, &verb, NULL,
				1);
			if (status != B_OK) {
				dprintf("hda: Setting output selector %" B_PRId32 " failed on "
					"widget %" B_PRIu32 "!\n", mmvi->values[i].mux,
					control->nid);
				result = status;
			}
			TRACE("set_mix: %" B_PRId32 " selector: %" B_PRIu32 "\n",
				control->nid, mmvi->values[i].mux);
		}
	}
	return result;
}


static uint32
default_buffer_length_for_rate(uint32 rate)
{
	// keep the latency about the same as 2048 frames per buffer at 44100 Hz
	switch (rate) {
	case B_SR_8000:
		return 512;
	case B_SR_11025:
		return 512;
	case B_SR_16000:
		return 1024;
	case B_SR_22050:
		return 1024;
	case B_SR_32000:
		return 2048;
	case B_SR_44100:
		return 2048;
	case B_SR_48000:
		return 2048;
	case B_SR_88200:
		return 4096;
	case B_SR_96000:
		return 6144;
	case B_SR_176400:
		return 8192;
	case B_SR_192000:
		return 10240;
	case B_SR_384000:
		return 16384;
	}
	return 2048;
};


static status_t
get_buffers(hda_audio_group* audioGroup, multi_buffer_list* data)
{
	if (requested_settings.play_buffer_frames != 0)
		data->request_playback_buffer_size = requested_settings.play_buffer_frames;

	if (requested_settings.play_buffer_count != 0)
		data->request_playback_buffers = requested_settings.play_buffer_count;

	if (requested_settings.record_buffer_frames != 0)
		data->request_record_buffer_size = requested_settings.record_buffer_frames;

	if (requested_settings.record_buffer_count != 0)
		data->request_record_buffers = requested_settings.record_buffer_count;

	TRACE("playback: %" B_PRId32 " buffers, %" B_PRId32 " channels, %" B_PRIu32
		" samples\n", data->request_playback_buffers,
		data->request_playback_channels, data->request_playback_buffer_size);
	TRACE("record: %" B_PRId32 " buffers, %" B_PRId32 " channels, %" B_PRIu32
		" samples\n", data->request_record_buffers,
		data->request_record_channels, data->request_record_buffer_size);

	/* Determine what buffers we return given the request */

	data->return_playback_buffers = data->request_playback_buffers;
	data->return_playback_channels = data->request_playback_channels;
	data->return_playback_buffer_size = data->request_playback_buffer_size;
	data->return_record_buffers = data->request_record_buffers;
	data->return_record_channels = data->request_record_channels;
	data->return_record_buffer_size = data->request_record_buffer_size;

	/* Workaround for Haiku multi_audio API, since it prefers to let the
	   driver pick values, while the BeOS multi_audio actually gives the
	   user's defaults. */
	if (data->return_playback_buffers > STREAM_MAX_BUFFERS
		|| data->return_playback_buffers < STREAM_MIN_BUFFERS)
		data->return_playback_buffers = STREAM_MIN_BUFFERS;

	if (data->return_record_buffers > STREAM_MAX_BUFFERS
		|| data->return_record_buffers < STREAM_MIN_BUFFERS)
		data->return_record_buffers = STREAM_MIN_BUFFERS;

	if (data->return_playback_buffer_size == 0
		&& audioGroup->playback_stream != NULL) {
		data->return_playback_buffer_size = default_buffer_length_for_rate(
			audioGroup->playback_stream->sample_rate);
	}

	if (data->return_record_buffer_size == 0
		&& audioGroup->record_stream != NULL) {
		data->return_record_buffer_size = default_buffer_length_for_rate(
				audioGroup->record_stream->sample_rate);
	}

	/* ... from here on, we can assume again that a reasonable request is
	   being made */

	data->flags = B_MULTI_BUFFER_PLAYBACK | B_MULTI_BUFFER_RECORD;

	// The channel counts come from userland and size arrays on the stack
	// below. A stream format holds 1 to 16 channels (CHAN, bits 3:0, HDA
	// specification 1.0a, page 61).
	if (audioGroup->playback_stream != NULL
		&& (data->return_playback_channels < 1
			|| data->return_playback_channels > 16)) {
		return B_BAD_VALUE;
	}
	if (audioGroup->record_stream != NULL
		&& (data->return_record_channels < 1
			|| data->return_record_channels > 16)) {
		return B_BAD_VALUE;
	}

	// The buffer sizes in frames come from userland too: bounded, the
	// stream's buffer size times the buffer count cannot wrap around.
	if (data->return_playback_buffer_size > kMaxBufferFrames
		|| data->return_record_buffer_size > kMaxBufferFrames) {
		return B_BAD_VALUE;
	}

	/* Copy the settings into the streams */

	// Some codecs need a fixed number of channels in the stream, which may
	// be more than what the user side fills.
	uint32 playbackChannels = data->return_playback_channels;
	uint32 codecChannels = hda_cs8409_playback_channels(audioGroup->codec);
	if (codecChannels != 0) {
		if (audioGroup->playback_stream != NULL
			&& playbackChannels > codecChannels) {
			return B_BAD_VALUE;
		}
		playbackChannels = codecChannels;
	}

	if (audioGroup->playback_stream != NULL) {
		audioGroup->playback_stream->num_buffers = data->return_playback_buffers;
		audioGroup->playback_stream->num_channels = playbackChannels;
		audioGroup->playback_stream->buffer_length
			= data->return_playback_buffer_size;

		status_t status = hda_stream_setup_buffers(audioGroup,
			audioGroup->playback_stream, "Playback");
		if (status != B_OK) {
			dprintf("hda: Error setting up playback buffers: %s\n",
				strerror(status));
			return status;
		}
	}

	if (audioGroup->record_stream != NULL) {
		audioGroup->record_stream->num_buffers = data->return_record_buffers;
		audioGroup->record_stream->num_channels = data->return_record_channels;
		audioGroup->record_stream->buffer_length
			= data->return_record_buffer_size;

		status_t status = hda_stream_setup_buffers(audioGroup,
			audioGroup->record_stream, "Recording");
		if (status != B_OK) {
			dprintf("hda: Error setting up recording buffers: %s\n",
				strerror(status));
			return status;
		}
	}

	/* Setup data structure for multi_audio API... */

	if (audioGroup->playback_stream != NULL) {
		uint32 playbackSampleSize = audioGroup->playback_stream->sample_size;

		for (int32 i = 0; i < data->return_playback_buffers; i++) {
			struct buffer_desc descs[data->return_playback_channels];
			for (int32 channelIndex = 0;
					channelIndex < data->return_playback_channels; channelIndex++) {
				descs[channelIndex].base = (char*)audioGroup->playback_stream->buffers[i]
					+ playbackSampleSize * channelIndex;
				descs[channelIndex].stride = playbackSampleSize
					* playbackChannels;
			}
			if (!IS_USER_ADDRESS(data->playback_buffers[i])
				|| user_memcpy(data->playback_buffers[i], descs, sizeof(descs))
				< B_OK) {
				return B_BAD_ADDRESS;
			}
		}
	}

	if (audioGroup->record_stream != NULL) {
		uint32 recordSampleSize = audioGroup->record_stream->sample_size;

		for (int32 i = 0; i < data->return_record_buffers; i++) {
			struct buffer_desc descs[data->return_record_channels];
			for (int32 channelIndex = 0;
					channelIndex < data->return_record_channels; channelIndex++) {
				descs[channelIndex].base = (char*)audioGroup->record_stream->buffers[i]
					+ recordSampleSize * channelIndex;
				descs[channelIndex].stride = recordSampleSize
					* data->return_record_channels;
			}
			if (!IS_USER_ADDRESS(data->record_buffers[i])
				|| user_memcpy(data->record_buffers[i], descs, sizeof(descs))
				< B_OK) {
				return B_BAD_ADDRESS;
			}
		}
	}

	return B_OK;
}


/*! playback_buffer_cycle is the buffer we want to have played */
static status_t
buffer_exchange(hda_audio_group* audioGroup, multi_buffer_info* data)
{
	cpu_status status;
	status_t err;
	multi_buffer_info buffer_info;

	if (audioGroup->playback_stream == NULL)
		return B_ERROR;

	if (!audioGroup->playback_stream->running) {
		hda_cs8409_playback_start(audioGroup);
		hda_stream_start(audioGroup->codec->controller,
			audioGroup->playback_stream);
	}
	hda_cs8409_playback_running(audioGroup);
	if (audioGroup->record_stream && !audioGroup->record_stream->running) {
		hda_stream_start(audioGroup->codec->controller,
			audioGroup->record_stream);
	}

#ifdef __HAIKU__
	if (user_memcpy(&buffer_info, data, sizeof(buffer_info)) < B_OK)
		return B_BAD_ADDRESS;
#else
	memcpy(&buffer_info, data, sizeof(buffer_info));
#endif

	/* do playback */
	err = acquire_sem_etc(audioGroup->codec->controller->buffer_ready_sem,
		1, B_CAN_INTERRUPT, 0);
	if (err != B_OK) {
		ERROR("%s: Error waiting for playback buffer to finish (%s)!\n", __func__,
			strerror(err));
		return err;
	}

	status = disable_interrupts();
	acquire_spinlock(&audioGroup->playback_stream->lock);

	buffer_info.playback_buffer_cycle
		= (audioGroup->playback_stream->buffer_cycle)
			% audioGroup->playback_stream->num_buffers;
	buffer_info.played_real_time = audioGroup->playback_stream->real_time;
	buffer_info.played_frames_count = audioGroup->playback_stream->frames_count;

	release_spinlock(&audioGroup->playback_stream->lock);

	if (audioGroup->record_stream) {
		acquire_spinlock(&audioGroup->record_stream->lock);
		buffer_info.record_buffer_cycle
			= (audioGroup->record_stream->buffer_cycle - 1)
				% audioGroup->record_stream->num_buffers;
		buffer_info.recorded_real_time = audioGroup->record_stream->real_time;
		buffer_info.recorded_frames_count
			= audioGroup->record_stream->frames_count;
		release_spinlock(&audioGroup->record_stream->lock);
	}

	restore_interrupts(status);

#ifdef __HAIKU__
	if (user_memcpy(data, &buffer_info, sizeof(buffer_info)) < B_OK)
		return B_BAD_ADDRESS;
#else
	memcpy(data, &buffer_info, sizeof(buffer_info));
#endif

#if 0
	static int debugBuffersExchanged = 0;

	debugBuffersExchanged++;
	if ((debugBuffersExchanged % 100) == 1 && debugBuffersExchanged < 1111)
		dprintf("%s: %d buffers processed\n", __func__, debugBuffersExchanged);
#endif
	return B_OK;
}


static status_t
buffer_force_stop(hda_audio_group* audioGroup)
{
	if (audioGroup->playback_stream != NULL) {
		hda_stream_stop(audioGroup->codec->controller,
			audioGroup->playback_stream);
		hda_cs8409_playback_stop(audioGroup);
	}
	if (audioGroup->record_stream != NULL) {
		hda_stream_stop(audioGroup->codec->controller,
			audioGroup->record_stream);
	}

	return B_OK;
}


#define cookie_type hda_audio_group
#include "../generic/multi.c"


status_t
multi_audio_control(void* cookie, uint32 op, void* arg, size_t len)
{
	hda_codec* codec = (hda_codec*)cookie;
	hda_audio_group* audioGroup;

	/* FIXME: We should simply pass the audioGroup into here... */
	if (!codec || codec->num_audio_groups == 0)
		return ENODEV;

	audioGroup = codec->audio_groups[0];

	return multi_audio_control_generic(audioGroup, op, arg, len);
}
