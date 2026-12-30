/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors
 * All rights reserved.
 */

#include <assert.h>
#include <stdio.h>
#include <stdint.h>

#include "VideoOverlayIO.h"

struct mock_app_server {
	uint32_t registered_token;
	int active;
};

static int
mock_set_window_3d_overlay(struct mock_app_server* srv, uint32_t token,
	int* out_active)
{
	srv->registered_token = token;
	if (token == 0)
		srv->active = 0;
	*out_active = srv->active;
	return 1;
}

static void
mock_compositor_tick(struct mock_app_server* srv)
{
	srv->active = (srv->registered_token != 0) ? 1 : 0;
}

static void
test_async_compositor_promotion_succeeds(void)
{
	struct mock_app_server srv = { 0, 0 };
	int active = 0;
	int apply_ok = 0;

	/* Frame 1: registers token 101; compositor has not run yet so active=0. */
	apply_ok = mock_set_window_3d_overlay(&srv, 101U, &active);
	assert(apply_ok == 1);
	assert(active == 0);
	if (renku_video_overlay_should_clear_on_fallback(1, apply_ok))
		mock_set_window_3d_overlay(&srv, 0U, &active);

	/* Compositor runs asynchronously between frame 1 and frame 2. */
	mock_compositor_tick(&srv);

	/* Frame 2: registers token 102; compositor must have promoted the layer. */
	apply_ok = mock_set_window_3d_overlay(&srv, 102U, &active);
	assert(apply_ok == 1);
	assert(active == 1);
}

static void
test_clears_when_ineligible_or_apply_failed(void)
{
	assert(renku_video_overlay_should_clear_on_fallback(0, 0) == 1);
	assert(renku_video_overlay_should_clear_on_fallback(0, 1) == 1);
	assert(renku_video_overlay_should_clear_on_fallback(1, 0) == 1);
	assert(renku_video_overlay_should_clear_on_fallback(1, 1) == 0);
}

static void
test_discard_catchup_io_skips_cpu_copy_and_releases_prev(void)
{
	struct renku_video_overlay_io io;
	renku_video_overlay_init_discard_io(&io, 0U);
	assert(io.magic == RENKU_VIDEO_OVERLAY_MAGIC);
	assert((io.req_flags & RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT) != 0U);
	assert((io.req_flags & RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY) != 0U);
	assert(io.in_release_count == 0U);

	renku_video_overlay_init_discard_io(&io, 777U);
	assert(io.magic == RENKU_VIDEO_OVERLAY_MAGIC);
	assert((io.req_flags & RENKU_VIDEO_OVERLAY_REQ_EXPORT_SCANOUT) != 0U);
	assert((io.req_flags & RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY) != 0U);
	assert(io.in_release_count == 1U);
	assert(io.in_release_tokens[0] == 777U);
}

static void
test_pack_and_unpack_reserved(void)
{
	renku_overlay_u32_t reserved[8];
	struct renku_video_overlay_io in;
	struct renku_video_overlay_io out;

	memset(reserved, 0xAA, sizeof(reserved));
	renku_video_overlay_pack_reserved(reserved, NULL);
	assert(renku_video_overlay_unpack_reserved(reserved, &out) == 0);
	assert(renku_video_overlay_unpack_reserved(NULL, &out) == 0);
	assert(renku_video_overlay_unpack_reserved(reserved, NULL) == 0);

	memset(&in, 0, sizeof(in));
	in.magic = RENKU_VIDEO_OVERLAY_MAGIC;
	in.out_scanout_token = 4242U;
	in.out_src_width = 1920U;
	in.out_src_height = 1080U;
	in.out_flags = RENKU_VIDEO_OVERLAY_OUT_SKIPPED_CPU_COPY;
	renku_video_overlay_pack_reserved(reserved, &in);
	assert(renku_video_overlay_unpack_reserved(reserved, &out) == 1);
	assert(out.magic == RENKU_VIDEO_OVERLAY_MAGIC);
	assert(out.out_scanout_token == 4242U);
	assert(out.out_src_width == 1920U);
	assert(out.out_src_height == 1080U);
	assert(out.out_flags == RENKU_VIDEO_OVERLAY_OUT_SKIPPED_CPU_COPY);

	/* Bad magic or zero token must be rejected. */
	reserved[0] ^= 1U;
	assert(renku_video_overlay_unpack_reserved(reserved, &out) == 0);
	reserved[0] = RENKU_VIDEO_OVERLAY_MAGIC;
	reserved[1] = 0U;
	assert(renku_video_overlay_unpack_reserved(reserved, &out) == 0);
}

int
main(void)
{
	test_async_compositor_promotion_succeeds();
	test_clears_when_ineligible_or_apply_failed();
	test_discard_catchup_io_skips_cpu_copy_and_releases_prev();
	test_pack_and_unpack_reserved();
	printf("video_overlay_modeb_test: PASS\n");
	return 0;
}
