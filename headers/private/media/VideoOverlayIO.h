/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 *
 * Private handshake struct passed via media_decode_info::codec_data and
 * media_video_header::_reserved_[0..4] to coordinate Mode-B zero-readback
 * hardware video overlays between AVCodecDecoder and RenkuOS MediaPlayer.
 */

#ifndef _RENKU_VIDEO_OVERLAY_IO_H_
#define _RENKU_VIDEO_OVERLAY_IO_H_

#include <stdint.h>
#include <string.h>

#ifdef __HAIKU__
#include <SupportDefs.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __HAIKU__
typedef uint32 renku_overlay_u32_t;
#else
typedef uint32_t renku_overlay_u32_t;
#endif

#define RENKU_VIDEO_OVERLAY_MAGIC			0x52564F31U /* 'RVO1' */

/* Caller -> Decoder request flags */
#define RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT	(1U << 0)
#define RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY	(1U << 1)
#define RENKU_VIDEO_OVERLAY_REQ_FORCE_DECODE	(1U << 2)

/* Decoder -> Caller result flags */
#define RENKU_VIDEO_OVERLAY_OUT_SKIPPED_CPU_COPY	(1U << 0)

/* Window 3D overlay flag selecting a scanout token source */
#define RENKU_VIDEO_OVERLAY_FLAG_SCANOUT_TOKEN	(1U << 2)

#define RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS	4U

struct renku_video_overlay_io {
	renku_overlay_u32_t magic;				/* Must equal RENKU_VIDEO_OVERLAY_MAGIC */
	renku_overlay_u32_t req_flags;			/* RENKU_VIDEO_OVERLAY_REQ_* */
	renku_overlay_u32_t out_scanout_token;	/* >0 when Mode-B scanout token is exported */
	renku_overlay_u32_t out_src_width;		/* Decoded video width in pixels */
	renku_overlay_u32_t out_src_height;		/* Decoded video height in pixels */
	renku_overlay_u32_t out_flags;			/* RENKU_VIDEO_OVERLAY_OUT_* */
	renku_overlay_u32_t in_release_count;	/* Number of retired tokens to release */
	renku_overlay_u32_t in_release_tokens[RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS];
};
#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(struct renku_video_overlay_io) == 44, "size mismatch");
#else
typedef char renku_video_overlay_io_size_check[
	sizeof(struct renku_video_overlay_io) == 44 ? 1 : -1];
#endif

static inline void
renku_video_overlay_pack_reserved(renku_overlay_u32_t reserved[8],
	const struct renku_video_overlay_io* io)
{
	if (reserved == NULL)
		return;
	if (io != NULL && io->magic == RENKU_VIDEO_OVERLAY_MAGIC
		&& io->out_scanout_token != 0) {
		reserved[0] = (renku_overlay_u32_t)RENKU_VIDEO_OVERLAY_MAGIC;
		reserved[1] = (renku_overlay_u32_t)io->out_scanout_token;
		reserved[2] = (renku_overlay_u32_t)io->out_src_width;
		reserved[3] = (renku_overlay_u32_t)io->out_src_height;
		reserved[4] = (renku_overlay_u32_t)io->out_flags;
	} else {
		memset(reserved, 0, sizeof(reserved[0]) * 5);
	}
}

static inline int
renku_video_overlay_unpack_reserved(const renku_overlay_u32_t reserved[8],
	struct renku_video_overlay_io* out_io)
{
	if (reserved == NULL || out_io == NULL)
		return 0;
	if ((renku_overlay_u32_t)reserved[0] != (renku_overlay_u32_t)RENKU_VIDEO_OVERLAY_MAGIC
		|| reserved[1] == 0) {
		return 0;
	}
	memset(out_io, 0, sizeof(*out_io));
	out_io->magic = (renku_overlay_u32_t)RENKU_VIDEO_OVERLAY_MAGIC;
	out_io->out_scanout_token = reserved[1];
	out_io->out_src_width = reserved[2];
	out_io->out_src_height = reserved[3];
	out_io->out_flags = reserved[4];
	return 1;
}

static inline int
renku_video_overlay_should_clear_on_fallback(int can_mode_b,
	int apply_succeeded)
{
	/* Keep a successfully registered Mode-B overlay armed while waiting for
	 * app_server's compositor to promote it asynchronously on the next frame;
	 * clearing it immediately on active == false tears down the overlay before
	 * promotion can occur. */
	return (can_mode_b != 0 && apply_succeeded != 0) ? 0 : 1;
}

static inline void
renku_video_overlay_init_discard_io(struct renku_video_overlay_io* io,
	renku_overlay_u32_t release_token)
{
	if (io == NULL)
		return;
	memset(io, 0, sizeof(*io));
	io->magic = (renku_overlay_u32_t)RENKU_VIDEO_OVERLAY_MAGIC;
	io->req_flags = (renku_overlay_u32_t)(
		RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT
		| RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY);
	if (release_token != 0) {
		io->in_release_count = 1;
		io->in_release_tokens[0] = release_token;
	}
}

#ifdef __cplusplus
}
#endif

#endif /* _RENKU_VIDEO_OVERLAY_IO_H_ */
