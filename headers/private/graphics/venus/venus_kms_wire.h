/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Mode-B Single-GPU Zero-Copy KMS Display & VRAM Compositor wire protocol
 * shared between RenkuOS app_server (VenusHWInterface), libvenus_transport.so,
 * gpu_microvm, and the Linux GPU microVM daemon (venus_guestd).
 */

#ifndef _RENKU_VENUS_KMS_WIRE_H_
#define _RENKU_VENUS_KMS_WIRE_H_

#include <stdint.h>
#include <stddef.h>

#include "venus_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VENUS_KMS_MAX_OUTPUTS		4U
#define VENUS_KMS_MAX_MODES		16U
#define VENUS_KMS_MAX_OVERLAYS		8U
#define VENUS_KMS_MAX_CURSOR_DIM	64U

/* Output flags */
#define VENUS_KMS_OUT_CONNECTED		(1U << 0)
#define VENUS_KMS_OUT_ACTIVE		(1U << 1)
#define VENUS_KMS_OUT_VRR_CAPABLE	(1U << 2)
#define VENUS_KMS_OUT_VRR_ENABLED	(1U << 3)
#define VENUS_KMS_OUT_VIRTUAL		(1U << 4) /* Headless/virtual KMS output */
#define VENUS_KMS_OUT_GAMMA_LUT		(1U << 5) /* Hardware CRTC GAMMA_LUT supported */
#define VENUS_KMS_OUT_CTM		(1U << 6) /* Hardware CRTC 3x3 CTM supported */
#define VENUS_KMS_OUT_HDR_CAPABLE	(1U << 7) /* Connector HDR_OUTPUT_METADATA supported */
#define VENUS_KMS_OUT_10BIT_SCANOUT	(1U << 8) /* Primary plane supports XRGB2101010 */

/* DPMS states (matches Haiku B_DPMS_*) */
#define VENUS_KMS_DPMS_ON		1U
#define VENUS_KMS_DPMS_STAND_BY		2U
#define VENUS_KMS_DPMS_SUSPEND		4U
#define VENUS_KMS_DPMS_OFF		8U
#define VENUS_KMS_DPMS_REDUCED_ON	16U	/* Clamshell: internal panel off, external active */

/* Overlay flags */
#define VENUS_KMS_OVERLAY_ALPHA_BLEND		(1U << 0)
#define VENUS_KMS_OVERLAY_SRC_VRAM_VK		(1U << 1) /* vk_image_id resides in VRAM */
#define VENUS_KMS_OVERLAY_SRC_SCANOUT_TOKEN	(1U << 2) /* vk_image_id is blob scanout_token */
#define VENUS_KMS_OVERLAY_FMT_RGBA8888		(1U << 3) /* source is RGBA8888 (swizzle to BGRA8888) */

/* Present flags */
#define VENUS_KMS_PRESENT_VSYNC		(1U << 0)
#define VENUS_KMS_PRESENT_READBACK_CRC	(1U << 1) /* Verification/test readback */

/* Power state commands */
#define VENUS_POWER_CMD_SUSPEND		1U
#define VENUS_POWER_CMD_RESUME		2U
#define VENUS_POWER_CMD_QUERY		3U

struct venus_kms_mode {
	uint32_t width;
	uint32_t height;
	uint32_t refresh_mhz;	/* e.g. 60000 = 60.000 Hz, 120000 = 120 Hz */
	uint32_t pixel_clock_khz;
	uint16_t h_sync_start;
	uint16_t h_sync_end;
	uint16_t h_total;
	uint16_t v_sync_start;
	uint16_t v_sync_end;
	uint16_t v_total;
	uint32_t flags;		/* bit 0 = preferred */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_kms_mode) == 32,
	"venus_kms_mode size mismatch");

struct venus_kms_output_info {
	uint32_t output_id;
	uint32_t connector_id;
	uint32_t flags;		/* VENUS_KMS_OUT_* */
	uint32_t dpms_state;	/* VENUS_KMS_DPMS_* */
	uint32_t phys_width_mm;
	uint32_t phys_height_mm;
	uint32_t scale_percent;	/* 100 = 1x, 200 = 2x HiDPI */
	uint32_t mode_count;
	char name[32];		/* e.g. "DP-1", "HDMI-A-1", "Virtual-0" */
	struct venus_kms_mode current_mode;
	struct venus_kms_mode modes[VENUS_KMS_MAX_MODES];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_kms_output_info) == 64 + 32 + 512,
	"venus_kms_output_info size mismatch");

struct venus_rsp_kms_get_config {
	uint32_t output_count;
	uint32_t primary_output;
	uint32_t drm_active;	/* 1 if real Linux DRM/KMS scanout active */
	uint32_t vram_composite_active;
	char driver_name[32];	/* e.g. "amdgpu", "i915", "xe", "nouveau", "virtual" */
	struct venus_kms_output_info outputs[VENUS_KMS_MAX_OUTPUTS];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_rsp_kms_get_config)
	== 48 + VENUS_KMS_MAX_OUTPUTS * sizeof(struct venus_kms_output_info),
	"venus_rsp_kms_get_config size mismatch");

struct venus_cmd_kms_set_mode {
	uint32_t output_id;
	uint32_t width;
	uint32_t height;
	uint32_t refresh_mhz;
	uint32_t dpms_state;	/* 0 = unchanged, else VENUS_KMS_DPMS_* */
	uint32_t vrr_enable;	/* 0 = off, 1 = on, 0xFFFFFFFF = unchanged */
	uint32_t brightness_milli; /* 0 = unchanged, 1..1001 = 0.0..1.0 */
	uint32_t reserved;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_kms_set_mode) == 32,
	"venus_cmd_kms_set_mode size mismatch");

/* Zero-copy 3D Vulkan swapchain overlay composited directly in GPU VRAM */
struct venus_kms_overlay_rect {
	uint32_t vk_image_id;	/* RVKS VkImage ID resident in GPU VRAM */
	uint32_t flags;		/* VENUS_KMS_OVERLAY_* */
	int32_t dst_x;
	int32_t dst_y;
	uint32_t dst_w;
	uint32_t dst_h;
	uint32_t src_w;
	uint32_t src_h;
	uint32_t z_order;
	uint32_t owner_ch;	/* 0 = auto/shareable lookup, 1..VENUS_MAX_CLIENT_CHANNELS (1..4) */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_kms_overlay_rect) == 40,
	"venus_kms_overlay_rect size mismatch");

struct venus_cmd_kms_present_frame {
	uint32_t output_id;
	uint32_t flags;		/* VENUS_KMS_PRESENT_* */
	uint32_t desktop_resource_id;
	uint32_t desktop_format;/* VENUS_PIXEL_FORMAT_BGRA8888 */
	uint64_t desktop_shm_offset;
	uint32_t desktop_width;
	uint32_t desktop_height;
	uint32_t desktop_stride;
	uint32_t dirty_x;
	uint32_t dirty_y;
	uint32_t dirty_w;	/* 0 = full surface */
	uint32_t dirty_h;	/* 0 = full surface */
	uint32_t overlay_count;
	uint64_t frame_seq;
	uint64_t readback_shm_offset; /* Optional when READBACK_CRC set */
	struct venus_kms_overlay_rect overlays[VENUS_KMS_MAX_OVERLAYS];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_kms_present_frame)
	== 72 + VENUS_KMS_MAX_OVERLAYS * sizeof(struct venus_kms_overlay_rect),
	"venus_cmd_kms_present_frame size mismatch");

struct venus_rsp_kms_present_frame {
	uint64_t frame_seq;
	uint64_t composite_time_ns;
	uint64_t vblank_time_ns;
	uint32_t composited_crc32;
	uint32_t overlays_composited;
	uint32_t used_vram_gpu;	/* 1 if composited on GPU VRAM */
	uint32_t drm_flipped;	/* 1 if scanned out via real DRM/KMS */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_rsp_kms_present_frame) == 40,
	"venus_rsp_kms_present_frame size mismatch");

struct venus_cmd_kms_set_cursor {
	uint32_t output_id;
	uint32_t visible;
	int32_t x;
	int32_t y;
	int32_t hot_x;
	int32_t hot_y;
	uint32_t width;
	uint32_t height;
	uint32_t cursor_resource_id;
	uint32_t reserved;
	uint64_t cursor_shm_offset;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_kms_set_cursor) == 48,
	"venus_cmd_kms_set_cursor size mismatch");

struct venus_cmd_power_state {
	uint32_t command;	/* VENUS_POWER_CMD_* */
	uint32_t flags;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_power_state) == 8,
	"venus_cmd_power_state size mismatch");

struct venus_rsp_power_state {
	uint32_t suspended;	/* 1 if GPU microVM is quiesced */
	uint32_t active_contexts;
	uint64_t transition_ns;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_rsp_power_state) == 16,
	"venus_rsp_power_state size mismatch");

/* Asynchronous KMS hotplug notification (Guest -> Host Channel 0) */
struct venus_evt_kms_hotplug {
	uint64_t hotplug_seq;	/* Monotonic hotplug sequence number */
	uint32_t output_count;	/* Number of outputs in updated config (0..4) */
	uint32_t connected_mask;/* Bitmask of connected output_ids */
	uint32_t active_mask;	/* Bitmask of active output_ids */
	uint32_t primary_output;/* Primary output_id */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_evt_kms_hotplug) == 24,
	"venus_evt_kms_hotplug size mismatch");

/* Loopback-only TDD hotplug simulation command (rejected on PCI transport) */
#define VENUS_KMS_HOTPLUG_TEST_ADD	1U
#define VENUS_KMS_HOTPLUG_TEST_REMOVE	2U
#define VENUS_KMS_HOTPLUG_TEST_REPROBE	3U

struct venus_cmd_kms_hotplug_test {
	uint32_t action;	/* VENUS_KMS_HOTPLUG_TEST_* */
	uint32_t output_id;	/* Target output_id (for REMOVE) */
	uint32_t width;		/* Preferred mode width (for ADD) */
	uint32_t height;	/* Preferred mode height (for ADD) */
	uint32_t refresh_mhz;	/* Preferred refresh in mHz (0 = 60000) */
	uint32_t flags;		/* Optional VENUS_KMS_OUT_* flags */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_kms_hotplug_test) == 24,
	"venus_cmd_kms_hotplug_test size mismatch");

/* Hardware Color Management & HDR (GAMMA_LUT / CTM / HDR_OUTPUT_METADATA / 10-bit) */
#define VENUS_KMS_GAMMA_LUT_ENTRIES	256U

#define VENUS_KMS_COLOR_SET_GAMMA	(1U << 0) /* Apply gamma_x1000 / color_temp_k / lut */
#define VENUS_KMS_COLOR_SET_CTM		(1U << 1) /* Apply 3x3 S31.32 ctm[9] */
#define VENUS_KMS_COLOR_SET_HDR		(1U << 2) /* Apply CTA-861.3 hdr metadata */
#define VENUS_KMS_COLOR_SET_10BIT	(1U << 3) /* Toggle XRGB2101010 10-bit scanout */
#define VENUS_KMS_COLOR_RESET		(1U << 4) /* Reset output to identity SDR 8-bit */
#define VENUS_KMS_COLOR_VALID_FLAGS	0x1FU

/* CTA-861.3 EOTF values (matches Linux HDMI_EOTF_*) */
#define VENUS_HDR_EOTF_TRADITIONAL_SDR	0U
#define VENUS_HDR_EOTF_TRADITIONAL_HDR	1U
#define VENUS_HDR_EOTF_SMPTE_ST2084	2U /* HDR10 PQ */
#define VENUS_HDR_EOTF_BT2100_HLG	3U /* Hybrid Log-Gamma */

/* Matches Linux struct drm_color_lut (16-bit per channel, 8 bytes/entry) */
struct venus_kms_gamma_entry {
	uint16_t red;
	uint16_t green;
	uint16_t blue;
	uint16_t reserved;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_kms_gamma_entry) == 8,
	"venus_kms_gamma_entry size mismatch");

/* CTA-861.3 static HDR10 mastering display & content light level metadata */
struct venus_kms_hdr_metadata {
	uint32_t enabled;		/* 0 = SDR, 1 = HDR active */
	uint32_t eotf;			/* VENUS_HDR_EOTF_* */
	uint16_t display_primaries_x[3];/* R, G, B in 0.00002 units (0..50000) */
	uint16_t display_primaries_y[3];/* R, G, B in 0.00002 units (0..50000) */
	uint16_t white_point_x;		/* D65 = 15635 */
	uint16_t white_point_y;		/* D65 = 16450 */
	uint16_t max_display_mastering_luminance; /* cd/m^2 (nits) */
	uint16_t min_display_mastering_luminance; /* 0.0001 cd/m^2 */
	uint16_t max_cll;		/* Max Content Light Level (nits) */
	uint16_t max_fall;		/* Max Frame-Average Light Level (nits) */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_kms_hdr_metadata) == 32,
	"venus_kms_hdr_metadata size mismatch");

struct venus_cmd_kms_set_color {
	uint32_t output_id;		/* Target output (0..VENUS_KMS_MAX_OUTPUTS-1) */
	uint32_t flags;			/* VENUS_KMS_COLOR_* bitmask */
	uint32_t color_temp_k;		/* 0 = unchanged, 1000..10000 K (6500 = D65) */
	uint32_t gamma_x1000;		/* 0 = unchanged, 500..3000 (1000 = linear) */
	uint32_t enable_10bit;		/* 0 = 8-bit XRGB8888, 1 = 10-bit XRGB2101010 */
	uint32_t lut_count;		/* 0 = parametric, 256 = use custom lut[] */
	uint64_t ctm[9];		/* Linux DRM S31.32 sign-magnitude 3x3 matrix */
	struct venus_kms_hdr_metadata hdr;
	struct venus_kms_gamma_entry lut[VENUS_KMS_GAMMA_LUT_ENTRIES];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_kms_set_color)
	== 24 + 72 + 32 + (256 * 8),
	"venus_cmd_kms_set_color size mismatch");

/* HDMI / DisplayPort Digital Audio Bridge (Guest ALSA <-> Host media_server) */
#define VENUS_AUDIO_MAX_DEVICES		4U
#define VENUS_AUDIO_MAX_WRITE_BYTES	32768U

#define VENUS_AUDIO_FMT_S16_LE		1U
#define VENUS_AUDIO_FMT_S32_LE		2U
#define VENUS_AUDIO_FMT_F32_LE		3U

#define VENUS_AUDIO_RATE_44100		(1U << 0)
#define VENUS_AUDIO_RATE_48000		(1U << 1)
#define VENUS_AUDIO_RATE_96000		(1U << 2)
#define VENUS_AUDIO_RATE_192000		(1U << 3)

#define VENUS_AUDIO_WRITE_FLAG_DRAIN	(1U << 0)
#define VENUS_AUDIO_WRITE_FLAG_DROP	(1U << 1)
#define VENUS_AUDIO_WRITE_VALID_FLAGS	0x03U

struct venus_audio_device_info {
	uint32_t device_id;		/* Opaque PCM ID returned by AUDIO_QUERY */
	uint32_t alsa_card;		/* Linux ALSA card index */
	uint32_t alsa_device;		/* Linux ALSA PCM device index */
	uint32_t connected;		/* 1 if HDMI/DP monitor ELD present (or virtual) */
	uint32_t max_channels;		/* 2..8 */
	uint32_t rates_mask;		/* VENUS_AUDIO_RATE_* bitmask */
	char name[48];			/* e.g. "HDMI/DP 0 (card0,dev3)" */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_audio_device_info) == 72,
	"venus_audio_device_info size mismatch");

struct venus_rsp_audio_query {
	uint32_t device_count;
	uint32_t active_stream_id;
	uint32_t hw_audio_active;	/* 1 if real Linux ALSA PCM devices found */
	uint32_t reserved;
	struct venus_audio_device_info devices[VENUS_AUDIO_MAX_DEVICES];
};
VENUS_STATIC_ASSERT(sizeof(struct venus_rsp_audio_query) == 16 + (4 * 72),
	"venus_rsp_audio_query size mismatch");

struct venus_cmd_audio_open {
	uint32_t device_id;
	uint32_t sample_rate;		/* 44100, 48000, 96000, 192000 */
	uint32_t channels;		/* 2, 6, 8 */
	uint32_t format;		/* VENUS_AUDIO_FMT_* */
	uint32_t period_frames;		/* Desired period size (256..4096, 0 = default 512) */
	uint32_t reserved;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_audio_open) == 24,
	"venus_cmd_audio_open size mismatch");

struct venus_rsp_audio_open {
	uint32_t stream_id;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t format;
	uint32_t period_frames;
	uint32_t buffer_frames;
	uint32_t latency_us;
	uint32_t reserved;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_rsp_audio_open) == 32,
	"venus_rsp_audio_open size mismatch");

struct venus_cmd_audio_write {
	uint32_t stream_id;
	uint32_t frames;		/* Number of interleaved audio frames */
	uint32_t byte_length;		/* Inline PCM bytes following this header */
	uint32_t flags;			/* VENUS_AUDIO_WRITE_FLAG_* */
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_audio_write) == 16,
	"venus_cmd_audio_write size mismatch");

struct venus_rsp_audio_write {
	uint32_t frames_written;
	uint32_t delay_frames;
	uint32_t xrun_count;
	uint32_t reserved;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_rsp_audio_write) == 16,
	"venus_rsp_audio_write size mismatch");

struct venus_cmd_audio_close {
	uint32_t stream_id;
	uint32_t reserved;
};
VENUS_STATIC_ASSERT(sizeof(struct venus_cmd_audio_close) == 8,
	"venus_cmd_audio_close size mismatch");

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VENUS_KMS_WIRE_H_ */
