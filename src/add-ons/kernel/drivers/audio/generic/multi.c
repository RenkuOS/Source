/*
 * Copyright 2018, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2007-2010, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */


#define MULTI_MAX_BUFFER_LIST 32
	// Fixed arrays for B_MULTI_GET_BUFFERS: the media add-on asks for at
	// most 32 buffers.
#define MULTI_MAX_CHANNEL_LIST 128
	// The channel descriptions B_MULTI_GET_DESCRIPTION returns at most, as
	// many as the media add-on asks for: the drivers copy all theirs (up to
	// 128 for echo) if the caller asked for as many.
#define MULTI_MAX_LIST_ITEMS 4096
	// The most controls or mix values a caller may ask for: keeps the
	// allocation size from overflowing on 32 bit.
#define MULTI_MIN_CONTROL_LIST 128
	// The drivers write all their controls (up to 128, MULTI_MAX_CONTROLS
	// of hda) whatever control_count says.


static status_t
multi_audio_control_generic(cookie_type* cookie, uint32 op, void* arg, size_t len)
{
	status_t status;
	switch (op) {
		case B_MULTI_GET_DESCRIPTION:
		{
			multi_description description;
			multi_channel_info* channels;
			multi_channel_info* originalChannels;
			int32 channelCount;

			if (user_memcpy(&description, arg, sizeof(multi_description))
					!= B_OK)
				return B_BAD_ADDRESS;
			// The VFS only checks arg itself.
			if (!IS_USER_ADDRESS(description.channels))
				return B_BAD_ADDRESS;

			// All request_channel_count entries are copied back, also those
			// the driver did not fill in: they are cleared. The whole list
			// is there, whatever the caller asked for.
			channels = (multi_channel_info*)calloc(MULTI_MAX_CHANNEL_LIST,
				sizeof(multi_channel_info));
			if (channels == NULL)
				return B_NO_MEMORY;
			originalChannels = description.channels;
			description.channels = channels;
			if (description.request_channel_count < 0)
				description.request_channel_count = 0;
			if (description.request_channel_count > MULTI_MAX_CHANNEL_LIST)
				description.request_channel_count = MULTI_MAX_CHANNEL_LIST;
			channelCount = description.request_channel_count;

			status = get_description(cookie, &description);
			if (status == B_OK) {
				description.channels = originalChannels;
				if (user_memcpy(arg, &description, sizeof(multi_description))
						!= B_OK
					|| user_memcpy(originalChannels, channels,
						sizeof(multi_channel_info) * channelCount) != B_OK)
					status = B_BAD_ADDRESS;
			}
			free(channels);
			return status;
		}

		case B_MULTI_GET_ENABLED_CHANNELS:
		{
			multi_channel_enable* data = (multi_channel_enable*)arg;
			multi_channel_enable enable;
			uint32 enable_bits = 0;
				// the driver only sets the bits of its own channels
			uchar* orig_enable_bits;

			if (user_memcpy(&enable, data, sizeof(enable)) != B_OK
				|| !IS_USER_ADDRESS(enable.enable_bits)) {
				return B_BAD_ADDRESS;
			}

			orig_enable_bits = enable.enable_bits;
			enable.enable_bits = (uchar*)&enable_bits;
			status = get_enabled_channels(cookie, &enable);
			if (status != B_OK)
				return status;

			enable.enable_bits = orig_enable_bits;
			if (user_memcpy(enable.enable_bits, &enable_bits,
					sizeof(enable_bits)) < B_OK
				|| user_memcpy(arg, &enable, sizeof(multi_channel_enable)) < B_OK) {
				return B_BAD_ADDRESS;
			}

			return B_OK;
		}
		case B_MULTI_SET_ENABLED_CHANNELS:
			return B_OK;

		case B_MULTI_GET_GLOBAL_FORMAT:
		{
			multi_format_info info;
			if (user_memcpy(&info, arg, sizeof(multi_format_info)) != B_OK)
				return B_BAD_ADDRESS;

			status = get_global_format(cookie, &info);
			if (status != B_OK)
				return B_OK;
			return user_memcpy(arg, &info, sizeof(multi_format_info));
		}
		case B_MULTI_SET_GLOBAL_FORMAT:
		{
			multi_format_info info;
			if (user_memcpy(&info, arg, sizeof(multi_format_info)) != B_OK)
				return B_BAD_ADDRESS;

			status = set_global_format(cookie, &info);
			if (status != B_OK)
				return B_OK;
			return user_memcpy(arg, &info, sizeof(multi_format_info));
		}
		case B_MULTI_LIST_MIX_CHANNELS:
			return list_mix_channels(cookie, (multi_mix_channel_info*)arg);
		case B_MULTI_LIST_MIX_CONTROLS:
		{
			multi_mix_control_info info;
			multi_mix_control* original_controls;
			size_t allocSize;
			size_t kernelCount;
			int32 userCount;
			multi_mix_control *controls;

			if (user_memcpy(&info, arg, sizeof(multi_mix_control_info)) != B_OK)
				return B_BAD_ADDRESS;
			userCount = info.control_count;
			if (userCount < 0 || userCount > MULTI_MAX_LIST_ITEMS)
				return B_BAD_VALUE;

			// The driver writes all its controls, so the kernel buffer holds
			// at least as many as a driver has, and the caller only gets
			// them if they fit in its own buffer.
			kernelCount = userCount < MULTI_MIN_CONTROL_LIST
				? MULTI_MIN_CONTROL_LIST : userCount;
			original_controls = info.controls;
			allocSize = sizeof(multi_mix_control) * userCount;
			controls = (multi_mix_control *)calloc(kernelCount,
				sizeof(multi_mix_control));
			if (controls == NULL)
				return B_NO_MEMORY;

			if (!IS_USER_ADDRESS(info.controls)
				|| user_memcpy(controls, info.controls, allocSize) < B_OK) {
				free(controls);
				return B_BAD_ADDRESS;
			}
			info.controls = controls;
			info.control_count = kernelCount;

			status = list_mix_controls(cookie, &info);
			if (status == B_OK && (info.control_count < 0
					|| info.control_count > userCount)) {
				status = B_BAD_VALUE;
			}
			if (status != B_OK) {
				free(controls);
				return status;
			}

			info.controls = original_controls;
			status = user_memcpy(info.controls, controls,
				sizeof(multi_mix_control) * info.control_count);
			if (status == B_OK)
				status = user_memcpy(arg, &info, sizeof(multi_mix_control_info));
			if (status != B_OK)
				status = B_BAD_ADDRESS;
			free(controls);
			return status;
		}
		case B_MULTI_LIST_MIX_CONNECTIONS:
			return list_mix_connections(cookie,
				(multi_mix_connection_info*)arg);
		case B_MULTI_GET_MIX:
		{
			multi_mix_value_info info;
			multi_mix_value* original_values;
			size_t allocSize;
			multi_mix_value *values;

			if (user_memcpy(&info, arg, sizeof(multi_mix_value_info)) != B_OK)
				return B_BAD_ADDRESS;

			if (info.item_count < 0 || info.item_count > MULTI_MAX_LIST_ITEMS)
				return B_BAD_VALUE;

			original_values = info.values;
			allocSize = sizeof(multi_mix_value) * info.item_count;
			values = (multi_mix_value *)malloc(allocSize);
			if (values == NULL)
				return B_NO_MEMORY;

			if (!IS_USER_ADDRESS(info.values)
				|| user_memcpy(values, info.values, allocSize) < B_OK) {
				free(values);
				return B_BAD_ADDRESS;
			}
			info.values = values;

			status = get_mix(cookie, &info);
			if (status != B_OK) {
				free(values);
				return status;
			}

			info.values = original_values;
			status = user_memcpy(info.values, values, allocSize);
			if (status == B_OK)
				status = user_memcpy(arg, &info, sizeof(multi_mix_value_info));
			if (status != B_OK)
				status = B_BAD_ADDRESS;
			free(values);
			return status;
		}
		case B_MULTI_SET_MIX:
		{
			multi_mix_value_info info;
			multi_mix_value* original_values;
			size_t allocSize;
			multi_mix_value *values;

			if (user_memcpy(&info, arg, sizeof(multi_mix_value_info)) != B_OK)
				return B_BAD_ADDRESS;

			if (info.item_count < 0 || info.item_count > MULTI_MAX_LIST_ITEMS)
				return B_BAD_VALUE;

			original_values = info.values;
			allocSize = sizeof(multi_mix_value) * info.item_count;
			values = (multi_mix_value *)malloc(allocSize);
			if (values == NULL)
				return B_NO_MEMORY;

			if (!IS_USER_ADDRESS(info.values)
				|| user_memcpy(values, info.values, allocSize) < B_OK) {
				free(values);
				return B_BAD_ADDRESS;
			}
			info.values = values;

			status = set_mix(cookie, &info);
			if (status != B_OK) {
				free(values);
				return status;
			}

			info.values = original_values;
			status = user_memcpy(info.values, values, allocSize);
			if (status == B_OK)
				status = user_memcpy(arg, &info, sizeof(multi_mix_value_info));
			if (status != B_OK)
				status = B_BAD_ADDRESS;
			free(values);
			return status;
		}
		case B_MULTI_GET_BUFFERS:
		{
			multi_buffer_list list;
			if (user_memcpy(&list, arg, sizeof(multi_buffer_list)) != B_OK)
				return B_BAD_ADDRESS;
			{
				buffer_desc **original_playback_descs = list.playback_buffers;
				buffer_desc **original_record_descs = list.record_buffers;
				int32 playbackBuffers = list.request_playback_buffers;
				int32 recordBuffers = list.request_record_buffers;

				// The rows are the caller's: the drivers write to them with
				// user_memcpy(). Some drivers fill more buffers than asked
				// for; the rows the caller did not give stay NULL.
				buffer_desc *playback_descs[MULTI_MAX_BUFFER_LIST];
				buffer_desc *record_descs[MULTI_MAX_BUFFER_LIST];
				memset(playback_descs, 0, sizeof(playback_descs));
				memset(record_descs, 0, sizeof(record_descs));

				if (playbackBuffers < 0
					|| playbackBuffers > MULTI_MAX_BUFFER_LIST
					|| recordBuffers < 0
					|| recordBuffers > MULTI_MAX_BUFFER_LIST)
					return B_BAD_VALUE;

				if (!IS_USER_ADDRESS(list.playback_buffers)
					|| user_memcpy(playback_descs, list.playback_buffers,
						sizeof(buffer_desc*) * playbackBuffers)
						< B_OK
					|| !IS_USER_ADDRESS(list.record_buffers)
					|| user_memcpy(record_descs, list.record_buffers,
						sizeof(buffer_desc*) * recordBuffers)
						< B_OK) {
					return B_BAD_ADDRESS;
				}

				list.playback_buffers = playback_descs;
				list.record_buffers = record_descs;
				status = get_buffers(cookie, &list);
				if (status != B_OK)
					return status;

				list.playback_buffers = original_playback_descs;
				list.record_buffers = original_record_descs;

				if (user_memcpy(arg, &list, sizeof(multi_buffer_list)) < B_OK
					|| user_memcpy(original_playback_descs, playback_descs,
						sizeof(buffer_desc*) * playbackBuffers)
						< B_OK
					|| user_memcpy(original_record_descs, record_descs,
						sizeof(buffer_desc*) * recordBuffers)
						< B_OK) {
					status = B_BAD_ADDRESS;
				}
			}

			return status;
		}
		case B_MULTI_BUFFER_EXCHANGE:
			return buffer_exchange(cookie, (multi_buffer_info*)arg);
		case B_MULTI_BUFFER_FORCE_STOP:
			return buffer_force_stop(cookie);

		case B_MULTI_GET_EVENT_INFO:
		case B_MULTI_SET_EVENT_INFO:
		case B_MULTI_GET_EVENT:
		case B_MULTI_GET_CHANNEL_FORMATS:
		case B_MULTI_SET_CHANNEL_FORMATS:
		case B_MULTI_SET_BUFFERS:
		case B_MULTI_SET_START_TIME:
			return B_ERROR;
	}

	return B_BAD_VALUE;
}

