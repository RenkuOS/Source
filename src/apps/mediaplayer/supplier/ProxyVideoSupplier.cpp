/*
 * Copyright 2008-2010 Stephan Aßmus <superstippi@gmx.de>
 * All rights reserved. Distributed under the terms of the MIT licensce.
 */


#include "ProxyVideoSupplier.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Autolock.h>
#include <VideoOverlayIO.h>

#include "VideoTrackSupplier.h"


ProxyVideoSupplier::ProxyVideoSupplier()
	:
	fSupplierLock("video supplier lock"),
	fSupplier(NULL)
{
}


ProxyVideoSupplier::~ProxyVideoSupplier()
{
}


const media_format&
ProxyVideoSupplier::Format() const
{
	return fSupplier->Format();
}


status_t
ProxyVideoSupplier::FillBuffer(int64 startFrame, void* buffer,
	const media_raw_video_format& format, bool forceGeneration,
	bool& wasCached, renku_video_overlay_io* overlayInfo)
{
	bigtime_t now = system_time();

	BAutolock _(fSupplierLock);
//printf("ProxyVideoSupplier::FillBuffer(%lld)\n", startFrame);
	if (fSupplier == NULL)
		return B_NO_INIT;

	bool forceDecode = overlayInfo != NULL
		&& (overlayInfo->req_flags & RENKU_VIDEO_OVERLAY_REQ_FORCE_DECODE) != 0;
	if (!forceDecode && fSupplier->CurrentFrame() == startFrame + 1) {
		wasCached = true;
		return B_OK;
	}

	wasCached = false;
	status_t ret = B_OK;
	bigtime_t performanceTime = 0;
	if (forceDecode || fSupplier->CurrentFrame() != startFrame) {
		int64 frame = startFrame;
		ret = fSupplier->SeekToFrame(&frame);
		if (ret != B_OK)
			return ret;
		// Read frames until we reach the frame before the one we want to read.
		// But don't do it for too many frames, or we will take too much
		// time. When hardware zero-copy catch-up is available (discarding
		// intermediate CPU copies), allow a slightly larger catch-up window so
		// brief startup/seek hitches converge instead of stalling until the
		// next keyframe.
		const int64 kSoftwareCatchUpFrames = 5;
		bool allowZeroCopyCatchUp = overlayInfo != NULL
			&& (overlayInfo->req_flags
				& RENKU_VIDEO_OVERLAY_REQ_SKIP_CPU_COPY) != 0;
		const int64 kMaxCatchUpFrames = allowZeroCopyCatchUp ? 12
			: kSoftwareCatchUpFrames;
		if (!forceGeneration && startFrame - frame > kMaxCatchUpFrames)
			return B_TIMED_OUT;
		renku_overlay_u32_t pendingRelease = 0;
		bool firstStep = true;
		while (frame < startFrame) {
			renku_video_overlay_io discardIo;
			renku_video_overlay_io* stepOverlay = NULL;
			if (overlayInfo != NULL) {
				renku_video_overlay_init_discard_io(&discardIo, pendingRelease);
				if (firstStep && overlayInfo->in_release_count > 0) {
					uint32 count = overlayInfo->in_release_count;
					if (count > RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS)
						count = RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS;
					memcpy(discardIo.in_release_tokens,
						overlayInfo->in_release_tokens,
						count * sizeof(renku_overlay_u32_t));
					discardIo.in_release_count = count;
					overlayInfo->in_release_count = 0;
				}
				stepOverlay = &discardIo;
			}
			ret = fSupplier->ReadFrame(buffer, &performanceTime, format,
				wasCached, stepOverlay);
			if (stepOverlay != NULL) {
				if (stepOverlay->in_release_count > 0) {
					for (uint32 i = 0; i < stepOverlay->in_release_count
						&& overlayInfo->in_release_count
							< RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS; i++) {
						overlayInfo->in_release_tokens[
							overlayInfo->in_release_count++]
							= stepOverlay->in_release_tokens[i];
					}
				}
				pendingRelease = stepOverlay->out_scanout_token;
			}
			if (ret != B_OK) {
				if (overlayInfo != NULL && pendingRelease != 0
					&& overlayInfo->in_release_count
						< RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS) {
					overlayInfo->in_release_tokens[
						overlayInfo->in_release_count++] = pendingRelease;
				}
				return ret;
			}
			frame++;
			if (firstStep && !forceGeneration && stepOverlay != NULL
				&& (stepOverlay->out_flags
					& RENKU_VIDEO_OVERLAY_OUT_SKIPPED_CPU_COPY) == 0
				&& startFrame - frame > kSoftwareCatchUpFrames) {
				if (pendingRelease != 0
					&& overlayInfo->in_release_count
						< RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS) {
					overlayInfo->in_release_tokens[
						overlayInfo->in_release_count++] = pendingRelease;
				}
				return B_TIMED_OUT;
			}
			firstStep = false;
		}
		if (overlayInfo != NULL && pendingRelease != 0
			&& overlayInfo->in_release_count
				< RENKU_VIDEO_OVERLAY_MAX_RELEASE_TOKENS) {
			overlayInfo->in_release_tokens[overlayInfo->in_release_count++]
				= pendingRelease;
		}
	}

	ret = fSupplier->ReadFrame(buffer, &performanceTime, format, wasCached,
		overlayInfo);

	fProcessingLatency = system_time() - now;

	return ret;
}


void
ProxyVideoSupplier::DeleteCaches()
{
}


void
ProxyVideoSupplier::SetSupplier(VideoTrackSupplier* supplier)
{
	BAutolock _(fSupplierLock);

	fSupplier = supplier;
}

