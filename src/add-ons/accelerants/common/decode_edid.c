/*
 * Copyright 2003, Thomas Kurschel. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 */


/*!
	Part of DDC driver

	EDID decoder.

	The EDID information is tightly packed; this file takes care of
	converting it to a usable structure.
*/


#include "edid.h"

#include <KernelExport.h>

#include <ctype.h>
#include <string.h>


//
// from hereon a bunch of decoders follow for each EDID section
//

static void
decode_vendor(edid1_vendor *vendor, const edid1_vendor_raw *raw)
{
	vendor->manufacturer[0] = raw->c1 + '@';
	vendor->manufacturer[1] = ((raw->c2_high << 3) | raw->c2_low) + '@';
	vendor->manufacturer[2] = raw->c3 + '@';
	vendor->manufacturer[3] = 0;
	vendor->prod_id = B_LENDIAN_TO_HOST_INT16(raw->prod_id);
	vendor->serial = B_LENDIAN_TO_HOST_INT32(raw->serial);
	vendor->week = raw->week;
	vendor->year = raw->year + 1990;
}


static void
decode_version(edid1_version *version, const edid1_version_raw *raw)
{
	version->version = raw->version;
	version->revision = raw->revision;
}


static void
decode_display(edid1_display *display, const edid1_display_raw *raw)
{
	// We need to dig into one of the union to get the first
	// bit which should always align. then we can pick the right
	// data structure to parse.
	display->input_type = raw->analog_params.input_type;

	if (display->input_type != 0) {
		// digital
		display->digital_params.bit_depth = 0;
		if (raw->digital_params.bit_depth > 0 && raw->digital_params.bit_depth < 7)
			display->digital_params.bit_depth = raw->digital_params.bit_depth * 2 + 4;
		display->digital_params.interface = raw->digital_params.interface;
	} else {
		// analog
		display->analog_params.input_voltage = raw->analog_params.input_voltage;
		display->analog_params.setup = raw->analog_params.setup;
		display->analog_params.sep_sync = raw->analog_params.sep_sync;
		display->analog_params.comp_sync = raw->analog_params.comp_sync;
		display->analog_params.sync_on_green = raw->analog_params.sync_on_green;
		display->analog_params.sync_serr = raw->analog_params.sync_serr;
	}

	display->h_size = raw->h_size;
	display->v_size = raw->v_size;
	display->gamma = raw->gamma;

	display->dpms_standby = raw->dpms_standby;
	display->dpms_suspend = raw->dpms_suspend;
	display->dpms_off = raw->dpms_off;
	display->display_type = raw->display_type;
	display->std_colour_space = raw->std_colour_space;
	display->preferred_timing_mode = raw->preferred_timing_mode;
	display->gtf_supported = raw->gtf_supported;

	display->red_x = ((uint16)raw->red_x << 2) | raw->red_x_low;
	display->red_y = ((uint16)raw->red_y << 2) | raw->red_y_low;
	display->green_x = ((uint16)raw->green_x << 2) | raw->green_x_low;
	display->green_y = ((uint16)raw->green_y << 2) | raw->green_y_low;
	display->blue_x = ((uint16)raw->blue_x << 2) | raw->blue_x_low;
	display->blue_y = ((uint16)raw->blue_y << 2) | raw->blue_y_low;
	display->white_x = ((uint16)raw->white_x << 2) | raw->white_x_low;
	display->white_y = ((uint16)raw->white_y << 2) | raw->white_y_low;
}


static void
decode_std_timing(edid1_std_timing *timing, const edid1_std_timing_raw *raw,
	bool ratio0Is16x10)
{
	timing->h_size = (raw->timing.h_size + 31) * 8;
	timing->ratio = raw->timing.ratio;

	switch (raw->timing.ratio) {
		case 0:
			// 16:10 since EDID 1.3, 1:1 before it (E-EDID A.2, table 3.19,
			// note 2, p. 31)
			if (ratio0Is16x10)
				timing->v_size = timing->h_size * 10 / 16;
			else
				timing->v_size = timing->h_size;
			break;

		case 1:
			timing->v_size = timing->h_size * 3 / 4;
			break;

		case 2:
			timing->v_size = timing->h_size * 4 / 5;
			break;

		case 3:
			timing->v_size = timing->h_size * 9 / 16;
			break;
	}
	timing->refresh = raw->timing.refresh + 60;
	timing->id = raw->id;
}


static void
decode_whitepoint(edid1_whitepoint *whitepoint, const edid1_whitepoint_raw *raw)
{
	whitepoint[0].index = raw->index1;
	whitepoint[0].white_x = ((uint16)raw->white_x1 << 2) | raw->white_x1_low;
	whitepoint[0].white_y = ((uint16)raw->white_y1 << 2) | raw->white_y1_low;
	whitepoint[0].gamma = raw->gamma1;

	whitepoint[1].index = raw->index2;
	whitepoint[1].white_x = ((uint16)raw->white_x2 << 2) | raw->white_x2_low;
	whitepoint[1].white_y = ((uint16)raw->white_y2 << 2) | raw->white_y2_low;
	whitepoint[1].gamma = raw->gamma2;
}


static void
decode_detailed_timing(edid1_detailed_timing *timing,
	const edid1_detailed_timing_raw *raw)
{
	timing->pixel_clock = raw->pixel_clock;
	timing->h_active = ((uint16)raw->h_active_high << 8) | raw->h_active;
	timing->h_blank = ((uint16)raw->h_blank_high << 8) | raw->h_blank;
	timing->v_active = ((uint16)raw->v_active_high << 8) | raw->v_active;
	timing->v_blank = ((uint16)raw->v_blank_high << 8) | raw->v_blank;
	timing->h_sync_off = ((uint16)raw->h_sync_off_high << 8) | raw->h_sync_off;
	timing->h_sync_width = ((uint16)raw->h_sync_width_high << 8) | raw->h_sync_width;
	timing->v_sync_off = ((uint16)raw->v_sync_off_high << 4) | raw->v_sync_off;
	timing->v_sync_width = ((uint16)raw->v_sync_width_high << 4) | raw->v_sync_width;
	timing->h_size = ((uint16)raw->h_size_high << 8) | raw->h_size;
	timing->v_size = ((uint16)raw->v_size_high << 8) | raw->v_size;
	timing->h_border = raw->h_border;
	timing->v_border = raw->v_border;
	timing->interlaced = raw->interlaced;
	timing->stereo = raw->stereo;
	timing->sync = raw->sync;
	timing->misc = raw->misc;
}


//! copy string until 0xa, removing trailing spaces
static void
copy_str(char *dest, const uint8 *src, size_t len)
{
	uint32 i;

	// copy until 0xa
	for (i = 0; i < len; i++) {
		if (*src == 0xa)
			break;
		if (!isgraph(*src) && *src != 0x20)
			break;
		*dest++ = *src++;
	}

	// remove trailing spaces
	while (i-- > 0) {
		if (*(dest - 1) != ' ')
			break;

		dest--;
	}

	*dest = '\0';
}


static void
decode_detailed_monitor(edid1_detailed_monitor *monitor,
	const edid1_detailed_monitor_raw *raw, bool enableExtra,
	bool ratio0Is16x10)
{
	int i, j;

	for (i = 0; i < EDID1_NUM_DETAILED_MONITOR_DESC; ++i, ++monitor, ++raw) {

		// workaround: normally, all four bytes must be zero for detailed
		// description, but at least some Formac monitors violate that:
		// they have some additional info that start at zero_4(!),
		// so even if only the first two _or_ the other two bytes are
		// zero, we accept it as a monitor description block
		if (enableExtra
			&& ((raw->extra.zero_0[0] == 0 && raw->extra.zero_0[1] == 0)
				|| (raw->extra.zero_0[2] == 0 && raw->extra.zero_4 == 0))) {
			monitor->monitor_desc_type = raw->extra.monitor_desc_type;

			switch (raw->extra.monitor_desc_type) {
				case EDID1_SERIAL_NUMBER:
					copy_str(monitor->data.serial_number, 
						raw->extra.data.serial_number, EDID1_EXTRA_STRING_LEN);
					break;

				case EDID1_ASCII_DATA:
					copy_str(monitor->data.ascii_data, 
						raw->extra.data.ascii_data, EDID1_EXTRA_STRING_LEN);
					break;

				case EDID1_MONITOR_RANGES:
					monitor->data.monitor_range = raw->extra.data.monitor_range;
					break;

				case EDID1_MONITOR_NAME:
					copy_str(monitor->data.monitor_name, 
						raw->extra.data.monitor_name, EDID1_EXTRA_STRING_LEN);
					break;

				case EDID1_ADD_COLOUR_POINTER:
					decode_whitepoint(monitor->data.whitepoint, 
						&raw->extra.data.whitepoint);
					break;

				case EDID1_ADD_STD_TIMING:
					for (j = 0; j < EDID1_NUM_EXTRA_STD_TIMING; ++j) {
						decode_std_timing(&monitor->data.std_timing[j],
							&raw->extra.data.std_timing[j], ratio0Is16x10);
					}
					break;
			}
		} else if (raw->detailed_timing.pixel_clock > 0) {
			monitor->monitor_desc_type = EDID1_IS_DETAILED_TIMING;
			decode_detailed_timing(&monitor->data.detailed_timing,
				&raw->detailed_timing);
		}
	}
}


/*!	Returns whether a CTA data block is the HDMI vendor-specific data block:
	tag 3, at least 5 bytes, and IEEE OUI 0x000C03 (HDMI 1.4a section 8.3.2
	and table 8-15, pp. 146-147).
*/
static bool
is_hdmi_vsdb(const cta_data_block *dataBlock)
{
	return dataBlock->tag_code == 3 && dataBlock->length >= 5
		&& dataBlock->vendor_specific.ouinum0 == 0x03
		&& dataBlock->vendor_specific.ouinum1 == 0x0c
		&& dataBlock->vendor_specific.ouinum2 == 0x00;
}


static void
decode_cta_block(edid1_info *edid, const cta_raw *raw)
{
	const uint8 *block = (const uint8 *)raw;
	unsigned int i, j;
	bool hdmiKept = false;

	edid->cta_block.tag = raw->tag;
	edid->cta_block.revision = raw->revision;
	edid->cta_block.num_native_detailed = raw->num_native_detailed;
	edid->cta_block.ycbcr422_supported = raw->ycbcr422;
	edid->cta_block.ycbcr444_supported = raw->ycbcr444;
	edid->cta_block.audio_supported = raw->audio;
	edid->cta_block.underscan = raw->underscan;
	edid->cta_block.num_data_blocks = 0;

	// Byte 2 is the offset of the first detailed timing descriptor. The
	// data blocks lie between byte 4 and that offset, and the descriptors
	// end before the checksum in byte 127. An offset of 0 means the block
	// has neither (CEA-861-D section 7.5).
	if (raw->offset < 4 || raw->offset > EDID1_BLOCK_SIZE - 1)
		return;

	// The data block collection exists from revision 3 on. Only 8 data
	// blocks fit in edid1_info, whose layout drivers share with their
	// kernel side. If the HDMI vendor block comes after the 8th, it takes
	// the last slot, so edid_is_hdmi_sink() still finds it.
	for (i = 4; raw->revision >= 3 && i < raw->offset;) {
		const cta_data_block *dataBlock = (const cta_data_block *)&block[i];
		unsigned int size = dataBlock->length + 1;
		unsigned int count = edid->cta_block.num_data_blocks;
		if (i + size > raw->offset)
			break;
		if (count < B_COUNT_OF(edid->cta_block.data_blocks)) {
			memcpy(&edid->cta_block.data_blocks[count], dataBlock, size);
			edid->cta_block.num_data_blocks++;
			if (is_hdmi_vsdb(dataBlock))
				hdmiKept = true;
		} else if (!hdmiKept && is_hdmi_vsdb(dataBlock)) {
			memcpy(&edid->cta_block.data_blocks[count - 1], dataBlock, size);
			hdmiKept = true;
		}
		i += size;
	}

	for (i = raw->offset, j = 0;
		i + sizeof(edid1_detailed_timing_raw) <= EDID1_BLOCK_SIZE - 1
			&& j < B_COUNT_OF(edid->cta_block.detailed_timing);
		i += sizeof(edid1_detailed_timing_raw), j++) {
		const edid1_detailed_timing_raw *timing
			= (const edid1_detailed_timing_raw *)&block[i];
		if (timing->pixel_clock == 0)
			break;
		decode_detailed_timing(&edid->cta_block.detailed_timing[j], timing);
	}
}


static void
decode_displayid_block(edid1_info *edid, const displayid_raw *raw)
{
	edid->displayid_block.tag = raw->tag;
	edid->displayid_block.version = raw->version;
	edid->displayid_block.extension_count = raw->extension_count;
}


//	#pragma mark -


static bool
block_checksum_ok(const uint8 *block)
{
	uint8 sum = 0;
	int i;

	for (i = 0; i < EDID1_BLOCK_SIZE; i++)
		sum += block[i];

	return sum == 0;
}


//!	Decodes the 128-byte base block only.
void
edid_decode(edid1_info *edid, const edid1_raw *raw)
{
	bool ratio0Is16x10;
	int i;
	memset(edid, 0, sizeof(edid1_info));

	decode_vendor(&edid->vendor, &raw->vendor);
	decode_version(&edid->version, &raw->version);
	decode_display(&edid->display, &raw->display);

	edid->established_timing = raw->established_timing;

	ratio0Is16x10 = edid->version.version > 1
		|| (edid->version.version == 1 && edid->version.revision >= 3);

	for (i = 0; i < EDID1_NUM_STD_TIMING; ++i) {
		decode_std_timing(&edid->std_timing[i], &raw->std_timing[i],
			ratio0Is16x10);
	}

	decode_detailed_monitor(edid->detailed_monitor, raw->detailed_monitor,
		edid->version.version == 1 && edid->version.revision >= 1,
		ratio0Is16x10);

	edid->num_sections = raw->num_sections;
}


/*!	Decodes the base block and the extension blocks that follow it in
	\a raw. \a blockCount is the number of 128-byte blocks the buffer
	holds, including the base block. Extension blocks beyond it, or with a
	bad checksum, are skipped.
*/
void
edid_decode_blocks(edid1_info *edid, const edid1_raw *raw, uint32 blockCount)
{
	uint32 i;

	edid_decode(edid, raw);

	for (i = 1; i < blockCount && i <= edid->num_sections; i++) {
		const uint8 *block = (const uint8 *)&raw[i];
		if (!block_checksum_ok(block))
			continue;

		switch (block[0]) {
			case 0x02:
				// HDMI capabilities are in the first CTA extension
				// (HDMI 1.4a section 8.3.2, p. 146)
				if (edid->cta_block.tag == 0)
					decode_cta_block(edid, (const cta_raw *)block);
				break;
			case 0x70:
				if (edid->displayid_block.tag == 0) {
					decode_displayid_block(edid,
						(const displayid_raw *)block);
				}
				break;
		}
	}
}


/*!	Returns whether the first CTA extension holds an HDMI vendor-specific
	data block: tag 3, at least 5 bytes, and IEEE OUI 0x000C03 (HDMI 1.4a
	section 8.3.2 and table 8-15, pp. 146-147). decode_cta_block() keeps
	that block even when the extension has more data blocks than fit.
*/
bool
edid_is_hdmi_sink(const edid1_info *edid)
{
	unsigned int i;

	if (edid->cta_block.tag != 0x02)
		return false;

	for (i = 0; i < edid->cta_block.num_data_blocks; i++) {
		if (is_hdmi_vsdb(&edid->cta_block.data_blocks[i]))
			return true;
	}

	return false;
}
