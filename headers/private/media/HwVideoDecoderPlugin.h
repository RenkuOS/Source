/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * C ABI contract for optional hardware video decoder add-ons:
 *  - AVFrame ownership & timestamps: Host calls av_frame_unref(outFrame)
 *    before each decode/flush call. When *outFrameReady && !*outSkippedCpuCopy,
 *    plugin sets AVBufferRef-backed pixel buffers compatible with host
 *    av_frame_unref(). When *outSkippedCpuCopy (*outScanoutToken != 0), CPU
 *    buffers may be omitted; width, height, format, flags, and pts must still
 *    be set (host mirrors pts to best_effort_timestamp if unset).
 *  - Scanout tokens: Non-zero *outScanoutToken is owned by AVCodecDecoder
 *    until handed off via renku_video_overlay_io or released via
 *    renku_hw_video_release_scanout() on discard or error.
 *  - B_LAST_BUFFER_ERROR: Clean EOS or mid-stream format boundary (keeps
 *    plugin alive); any other error from decode or flush replays in software.
 */
#ifndef _RENKU_HW_VIDEO_DECODER_PLUGIN_H
#define _RENKU_HW_VIDEO_DECODER_PLUGIN_H

#include <stddef.h>
#include <stdint.h>
#include <SupportDefs.h>

struct AVFrame;

#define RENKU_HW_VIDEO_ABI_VERSION(avutilMajor, avFrameSize) \
	((((uint32)(avutilMajor)) << 16) | (((uint32)(avFrameSize)) & 0xFFFFU))

#ifdef __cplusplus
extern "C" {
#endif

uint32		renku_hw_video_abi_version(void);
void*		renku_hw_video_create(int codecId, int width, int height,
				const uint8_t* extradata, int extradataSize);
void		renku_hw_video_destroy(void* handle);
status_t	renku_hw_video_decode(void* handle, const uint8_t* data,
				size_t size, int64_t pts, bool wantBgra32, bool exportScanout,
				bool skipCpuCopy, struct AVFrame* outFrame,
				bool* outFrameReady, uint32* outScanoutToken,
				bool* outSkippedCpuCopy);
status_t	renku_hw_video_flush(void* handle, bool wantBgra32,
				bool exportScanout, bool skipCpuCopy, struct AVFrame* outFrame,
				bool* outFrameReady, uint32* outScanoutToken,
				bool* outSkippedCpuCopy);
void		renku_hw_video_reset(void* handle);
void		renku_hw_video_release_scanout(void* handle, uint32 token);
const char*	renku_hw_video_driver_name(const void* handle);

#ifdef __cplusplus
}
#endif
#endif // _RENKU_HW_VIDEO_DECODER_PLUGIN_H
