/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */

/*
 * Host unit test with a fake accelerant for composition layers validation,
 * team ownership enforcement, capability checks, and atomic commit.
 * Build and run on Linux from the top of the tree:
 *
 *   g++ -std=c++17 -O2 -Wall -Wextra -Werror \
 *     -Isrc/servers/app/drawing \
 *     src/tests/servers/app/CompositionLayersTest.cpp \
 *     -o /tmp/CompositionLayersTest && /tmp/CompositionLayersTest
 */


#include "CompositionLayers.h"

#include <stdio.h>
#include <string.h>


static const int32_t kOK = 0;
static const int32_t kNotSupported = -2;
static const int32_t kBadValue = -3;
static const int32_t kPerm = -4;

static int sFailures = 0;
static int sChecks = 0;


#define CHECK(cond) \
	do { \
		sChecks++; \
		if (!(cond)) { \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
				#cond); \
			sFailures++; \
		} \
	} while (false)


struct FakeAccelerant {
	uint64_t	validHandle;
	int32_t		validOwnerTeam;
	uint32_t	commitCalls;
	uint32_t	lastCommittedCount;
	uint64_t	sequence;
};


static int32_t
FakeValidate(uint64_t buffer, int32_t team, void* cookie)
{
	FakeAccelerant* acc = (FakeAccelerant*)cookie;
	if (buffer != 0 && buffer == acc->validHandle && team == acc->validOwnerTeam)
		return kOK;
	return kPerm;
}


static int32_t
FakeCommit(const composition_layer_desc* layers, uint32_t count,
	uint64_t* sequence, void* cookie)
{
	(void)layers;
	FakeAccelerant* acc = (FakeAccelerant*)cookie;
	acc->commitCalls++;
	acc->lastCommittedCount = count;
	acc->sequence++;
	if (sequence != NULL)
		*sequence = acc->sequence;
	return kOK;
}


static composition_layer_desc
MakeValidLayer(uint64_t handle)
{
	composition_layer_desc layer;
	memset(&layer, 0, sizeof(layer));
	layer.size = sizeof(layer);
	layer.buffer = handle;
	layer.source = { 0, 0, 639, 479 };
	layer.destination = { 100, 100, 739, 579 };
	layer.visible = NULL;
	layer.visible_count = 0;
	layer.z_order = 1;
	layer.alpha = 255;
	layer.flags = 0;
	return layer;
}


static void
TestHookPresenceRequirement()
{
	CHECK(!composition_layers_hooks_usable(false, false, false));
	CHECK(!composition_layers_hooks_usable(true, true, false));
	CHECK(!composition_layers_hooks_usable(true, false, true));
	CHECK(!composition_layers_hooks_usable(false, true, true));
	CHECK(composition_layers_hooks_usable(true, true, true));
}


static void
TestClearAllLayersWithCountZero()
{
	FakeAccelerant acc = { 0x100, 42, 0, 99, 0 };
	composition_layer_caps caps = { 4, 0 };
	uint64_t seq = 0;

	int32_t rc = composition_layers_commit(&caps, 1920, 1080,
		sizeof(composition_layer_desc), NULL, NULL, 0, FakeValidate, FakeCommit,
		&acc, &seq, kNotSupported, kBadValue, kPerm);
	CHECK(rc == kOK);
	CHECK(acc.commitCalls == 1);
	CHECK(acc.lastCommittedCount == 0);
	CHECK(seq == 1);
}


static void
TestRejectsUnauthorizedTeamWithoutCommitting()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps caps = { 4, 0 };
	composition_layer_desc layer = MakeValidLayer(0x100);
	int32_t wrongTeam = 99;

	int32_t rc = composition_layers_commit(&caps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &wrongTeam, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm);
	CHECK(rc == kPerm);
	CHECK(acc.commitCalls == 0);
}


static void
TestRejectsZeroHandleAndTooManyLayersAndZeroCap()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps zeroCaps = { 0, 0 };
	composition_layer_caps oneCap = { 1, 0 };
	composition_layer_desc layers[2] = { MakeValidLayer(0x100), MakeValidLayer(0x100) };
	int32_t teams[2] = { 42, 42 };

	// max_layers == 0 -> unsupported
	CHECK(composition_layers_commit(&zeroCaps, 1920, 1080,
		sizeof(composition_layer_desc), NULL, NULL, 0, FakeValidate, FakeCommit,
		&acc, NULL, kNotSupported, kBadValue, kPerm) == kNotSupported);

	// count > max_layers -> bad value
	CHECK(composition_layers_commit(&oneCap, 1920, 1080,
		sizeof(composition_layer_desc), layers, teams, 2, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);

	// handle == 0 -> bad value
	layers[0].buffer = 0;
	CHECK(composition_layers_commit(&oneCap, 1920, 1080,
		sizeof(composition_layer_desc), &layers[0], &teams[0], 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(acc.commitCalls == 0);
}


static void
TestCapabilityEnforcementAndBounds()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps basicCaps = { 4, 0 };
	composition_layer_caps fullCaps = {
		4,
		RENKU_LAYER_CAP_ALPHA | RENKU_LAYER_CAP_SCALING | RENKU_LAYER_CAP_CLIP_REGION
	};
	int32_t team = 42;

	// Alpha < 255 rejected without CAP_ALPHA, accepted with it.
	composition_layer_desc layer = MakeValidLayer(0x100);
	layer.alpha = 200;
	CHECK(composition_layers_commit(&basicCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);

	// Scaling rejected without CAP_SCALING, accepted with it.
	layer = MakeValidLayer(0x100);
	layer.destination = { 0, 0, 1279, 959 };
	CHECK(composition_layers_commit(&basicCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);

	// Out-of-bounds destination rejected even with full caps.
	layer = MakeValidLayer(0x100);
	layer.destination = { 1500, 0, 2000, 479 };
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);

	// Clip region requires CAP_CLIP_REGION, non-NULL pointer, and valid rects.
	composition_rect clip = { 100, 100, 500, 400 };
	composition_rect badClip = { 100, 100, 2000, 400 };
	layer = MakeValidLayer(0x100);
	layer.visible = &clip;
	layer.visible_count = 1;
	CHECK(composition_layers_commit(&basicCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);
	layer.visible = &badClip;
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	layer.visible = NULL;
	CHECK(composition_layers_commit(&fullCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
}


static void
TestUnderlayCapabilityAndFlag()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps noUnderlayCaps = {
		4, RENKU_LAYER_CAP_ALPHA | RENKU_LAYER_CAP_SCALING
	};
	composition_layer_caps underlayCaps = {
		4, RENKU_LAYER_CAP_ALPHA | RENKU_LAYER_CAP_SCALING
			| RENKU_LAYER_CAP_UNDERLAY
	};
	int32_t team = 42;

	composition_layer_desc layer = MakeValidLayer(0x100);
	layer.flags = RENKU_LAYER_FLAG_UNDERLAY;

	CHECK(composition_layers_commit(&noUnderlayCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(acc.commitCalls == 0);

	CHECK(composition_layers_commit(&underlayCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);
	CHECK(acc.commitCalls == 1);
}


static void
TestCaptureRequestValidation()
{
	uint32_t dummyBuf[4] = {};
	const composition_rect full1080 = { 0, 0, 1919, 1079 };
	const composition_rect full8k = { 0, 0, 7679, 4319 };
	const composition_rect subRect = { 100, 200, 131, 231 };

	CHECK(composition_capture_request_valid(40, 40, dummyBuf, 1920 * 4,
		1920, 1080, full1080, 1920, 1080, true));
	CHECK(composition_capture_request_valid(40, 40, dummyBuf, 7680 * 4,
		7680, 4320, full8k, 7680, 4320, true));
	/* Sub-rectangle capture (e.g. Magnify reading a 32x32 region). */
	CHECK(composition_capture_request_valid(40, 40, dummyBuf, 32 * 4,
		32, 32, subRect, 2880, 1800, true));

	/* Mismatched width/height or out-of-bounds source rectangle rejected. */
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 32 * 4,
		64, 32, subRect, 2880, 1800, true));
	const composition_rect oobRect = { 1900, 0, 1920, 31 };
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 21 * 4,
		21, 32, oobRect, 1920, 1080, true));
	const composition_rect invertedRect = { 200, 100, 100, 200 };
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 32 * 4,
		32, 32, invertedRect, 1920, 1080, true));

	CHECK(!composition_capture_request_valid(16, 40, dummyBuf, 1920 * 4,
		1920, 1080, full1080, 1920, 1080, true));
	CHECK(!composition_capture_request_valid(40, 40, NULL, 1920 * 4,
		1920, 1080, full1080, 1920, 1080, true));
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 1920 * 4,
		0, 1080, full1080, 1920, 1080, true));
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 1920 * 4,
		1920, 0, full1080, 1920, 1080, true));
	const composition_rect tooWide = { 0, 0, 7680, 1079 };
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 7681 * 4,
		7681, 1080, tooWide, 8192, 4320, true));
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 1920 * 4 - 4,
		1920, 1080, full1080, 1920, 1080, true));
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 0xFFFFFFFFU,
		1920, 1080, full1080, 1920, 1080, true));
	CHECK(!composition_capture_request_valid(40, 40, dummyBuf, 1920 * 4,
		1920, 1080, full1080, 1920, 1080, false));
}


static void
TestAlphaPunchAndPremultipliedSrcOver()
{
	/* Legacy B_RGB32 copy forces alpha = 0xFF */
	uint32_t src[2] = { 0x00112233U, 0x7F445566U };
	uint32_t dst[2] = { 0, 0 };
	composition_copy_opaque_span(dst, src, 2);
	CHECK(dst[0] == 0xFF112233U);
	CHECK(dst[1] == 0xFF445566U);

	/* Underlay punch writes transparent 0x00000000 */
	composition_punch_underlay_span(dst, 2);
	CHECK(dst[0] == 0x00000000U);
	CHECK(dst[1] == 0x00000000U);

	/* Black shadow (alpha=100) over punched hole -> premul (0,0,0,100) */
	uint8_t px[4] = { 0, 0, 0, 0 };
	composition_blend_over_premul(px, 0, 0, 0, 100);
	CHECK(px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 100);

	/* Composite that shadow over underlay pixel (200, 100, 50) */
	uint8_t out[4] = { 0, 0, 0, 0 };
	const uint8_t underlay[4] = { 200, 100, 50, 255 };
	composition_composite_desktop_over_underlay(out, px, underlay);
	CHECK(out[0] == (uint8_t)((200 * 155 + 127) / 255));
	CHECK(out[1] == (uint8_t)((100 * 155 + 127) / 255));
	CHECK(out[2] == (uint8_t)((50 * 155 + 127) / 255));
	CHECK(out[3] == 255);

	/* Translucent white menu (240,240,240, a=200) over punched hole */
	uint8_t menuPx[4] = { 0, 0, 0, 0 };
	composition_blend_over_premul(menuPx, 240, 240, 240, 200);
	CHECK(menuPx[0] == 188 && menuPx[3] == 200);
	const uint8_t u100[4] = { 100, 100, 100, 255 };
	composition_composite_desktop_over_underlay(out, menuPx, u100);
	CHECK(out[0] == (uint8_t)(188 + (100 * 55 + 127) / 255));

	/* Shadow over opaque background preserves alpha = 255 */
	uint8_t opaquePx[4] = { 200, 100, 50, 255 };
	composition_blend_over_premul(opaquePx, 0, 0, 0, 100);
	CHECK(opaquePx[3] == 255);
	CHECK(opaquePx[0] == (uint8_t)((200 * 155 + 127) / 255));
}


static void
TestCopyOpaqueSpanVectorizedAndUnaligned()
{
	/* Verify all alignments mod 16 and lengths (0..33) with guard sentinels. */
	static const size_t kLengths[] = { 0, 1, 2, 3, 4, 5, 7, 8, 15, 16, 17, 33 };
	const uint32_t kGuard = 0xDEADBEEFU;
	uint32_t srcBuf[64];
	uint32_t dstBuf[64];

	for (size_t i = 0; i < 64; i++)
		srcBuf[i] = (uint32_t)((i * 0x010203U) & 0x00FFFFFFU)
			| (uint32_t)((i & 0x7FU) << 24);

	for (size_t srcOff = 0; srcOff < 4; srcOff++) {
		for (size_t dstOff = 0; dstOff < 4; dstOff++) {
			for (size_t li = 0; li < sizeof(kLengths) / sizeof(kLengths[0]);
				li++) {
				size_t len = kLengths[li];
				for (size_t i = 0; i < 64; i++)
					dstBuf[i] = kGuard;

				composition_copy_opaque_span(dstBuf + 1 + dstOff,
					srcBuf + 1 + srcOff, len);

				CHECK(dstBuf[dstOff] == kGuard);
				CHECK(dstBuf[1 + dstOff + len] == kGuard);
				for (size_t i = 0; i < len; i++) {
					uint32_t expected = srcBuf[1 + srcOff + i] | 0xFF000000U;
					CHECK(dstBuf[1 + dstOff + i] == expected);
				}
			}
		}
	}
}


static void
TestOverlayTokenOnlyFastPath()
{
	/* Token swap on already-active overlay with identical geometry -> sync only */
	CHECK(composition_overlay_sync_only(100, 200, true, true));
	/* Same non-zero token re-registered -> sync only (pokes zero-wake idle) */
	CHECK(composition_overlay_sync_only(100, 100, true, true));
	/* First activation (oldId == 0) or deactivation (newId == 0) -> full composite */
	CHECK(!composition_overlay_sync_only(0, 200, true, true));
	CHECK(!composition_overlay_sync_only(100, 0, true, true));
	/* Geometry changed -> full composite */
	CHECK(!composition_overlay_sync_only(100, 200, false, true));
	CHECK(!composition_overlay_sync_only(100, 100, false, true));
	/* Not yet promoted active -> full composite */
	CHECK(!composition_overlay_sync_only(100, 200, true, false));
	CHECK(!composition_overlay_sync_only(100, 100, true, false));
}


static void
TestEffectiveLayerLimit()
{
	/* Caps at driver max_layers when smaller than compositor limit (e.g. 1) */
	CHECK(composition_effective_layer_limit(32, 32, 1) == 1);
	CHECK(composition_effective_layer_limit(32, 32, 0) == 0);
	/* Caps at maxOut / maxCompositor when driver supports more */
	CHECK(composition_effective_layer_limit(16, 32, 64) == 16);
	CHECK(composition_effective_layer_limit(64, 32, 64) == 32);
}


static void
TestDeferredLayerPresentCapabilityAndFlag()
{
	FakeAccelerant acc = { 0x100, 42, 0, 0, 0 };
	composition_layer_caps noDeferCaps = {
		4, RENKU_LAYER_CAP_ALPHA | RENKU_LAYER_CAP_SCALING
			| RENKU_LAYER_CAP_UNDERLAY
	};
	composition_layer_caps deferCaps = {
		4, RENKU_LAYER_CAP_ALPHA | RENKU_LAYER_CAP_SCALING
			| RENKU_LAYER_CAP_UNDERLAY | RENKU_LAYER_CAP_DEFER_PRESENT
	};
	int32_t team = 42;

	composition_layer_desc layer = MakeValidLayer(0x100);
	layer.flags = RENKU_LAYER_FLAG_UNDERLAY | RENKU_LAYER_FLAG_DEFER_PRESENT;

	/* Without CAP_DEFER_PRESENT, DEFER_PRESENT flag is rejected */
	CHECK(composition_layers_commit(&noDeferCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kBadValue);
	CHECK(acc.commitCalls == 0);

	/* With CAP_DEFER_PRESENT, DEFER_PRESENT flag commits cleanly */
	CHECK(composition_layers_commit(&deferCaps, 1920, 1080,
		sizeof(composition_layer_desc), &layer, &team, 1, FakeValidate,
		FakeCommit, &acc, NULL, kNotSupported, kBadValue, kPerm) == kOK);
	CHECK(acc.commitCalls == 1);

	/* Defer decision helper only enables atomic deferral when desktop damage
	 * and non-empty layers coincide on a capable accelerant. */
	CHECK(composition_should_defer_layer_present(true, true, 1, deferCaps.flags));
	CHECK(!composition_should_defer_layer_present(false, true, 1, deferCaps.flags));
	CHECK(!composition_should_defer_layer_present(true, false, 1, deferCaps.flags));
	CHECK(!composition_should_defer_layer_present(true, true, 0, deferCaps.flags));
	CHECK(!composition_should_defer_layer_present(true, true, 1, noDeferCaps.flags));
}


static void
TestLayerCaptureRequestValidation()
{
	uint32_t dummyBuf[4] = {};

	CHECK(RENKU_LAYER_CAP_CAPTURE == 0x20U);

	/* Valid requests: 1x1, typical Mission Control preview with larger parent
	 * bitmap stride, and max 4096x4096. */
	CHECK(composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		4, 1, 1, true));
	CHECK(composition_layer_capture_request_valid(56, 56, 0xFFFFFFFFULL,
		dummyBuf, 600 * 4, 480, 320, true));
	CHECK(composition_layer_capture_request_valid(56, 56, 7ULL, dummyBuf,
		4096 * 4, 4096, 4096, true));

	/* Reject bad size, zero/overflow handle, null buffer, bad color space,
	 * bad dimensions, too-small stride, and byte overflow. */
	CHECK(!composition_layer_capture_request_valid(40, 56, 42ULL, dummyBuf,
		480 * 4, 480, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 0ULL, dummyBuf,
		480 * 4, 480, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 0x100000000ULL,
		dummyBuf, 480 * 4, 480, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, NULL,
		480 * 4, 480, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		480 * 4, 480, 320, false));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		480 * 4, 0, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		480 * 4, 480, 0, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		4097 * 4, 4097, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		480 * 4, 480, 4097, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		480 * 4 - 4, 480, 320, true));
	CHECK(!composition_layer_capture_request_valid(56, 56, 42ULL, dummyBuf,
		0xFFFFFFFFU, 480, 320, true));
}


static void
TestPreviewOverlayRectMapping()
{
	int32_t x = -1, y = -1, w = -1, h = -1;

	/* 1. Borderless / content-only preview: overlay == content -> full rect. */
	CHECK(composition_preview_overlay_rect(
		100, 50, 1280, 720,
		100, 50, 1379, 769,
		512, 288,
		&x, &y, &w, &h));
	CHECK(x == 0 && y == 0 && w == 512 && h == 288);

	/* 2. Decorated window (5px borders, 21px top tab) scaled down:
	 * inward rounding guarantees zero bleed onto decorator tab or borders. */
	CHECK(composition_preview_overlay_rect(
		100, 50, 1210, 826,
		105, 71, 1304, 870,
		484, 330,
		&x, &y, &w, &h));
	CHECK(x == 2 && y == 9 && w == 480 && h == 319);

	/* 3. High-DPI 2560x1440 decorated window scaled to small card 320x183:
	 * borders and tab remain strictly preserved. */
	CHECK(composition_preview_overlay_rect(
		0, 0, 2570, 1466,
		5, 21, 2564, 1460,
		320, 183,
		&x, &y, &w, &h));
	CHECK(x == 1 && y == 3 && x + w == 319 && y + h == 182);

	/* 4. Sub-view 3D overlay (e.g. video player canvas below a toolbar)
	 * with negative desktop window coordinates. */
	CHECK(composition_preview_overlay_rect(
		-200, -100, 1000, 500,
		-100, 0, 699, 349,
		500, 250,
		&x, &y, &w, &h));
	CHECK(x == 50 && y == 50 && w == 400 && h == 175);

	/* 5. Overlay extending beyond content gets clipped cleanly. */
	CHECK(composition_preview_overlay_rect(
		100, 100, 400, 200,
		0, 50, 600, 400,
		200, 100,
		&x, &y, &w, &h));
	CHECK(x == 0 && y == 0 && w == 200 && h == 100);

	/* 6. Disjoint, inverted, non-positive, or NULL outputs fail cleanly. */
	CHECK(!composition_preview_overlay_rect(
		100, 100, 400, 200,
		600, 100, 700, 200,
		200, 100,
		&x, &y, &w, &h));
	CHECK(!composition_preview_overlay_rect(
		100, 100, 400, 200,
		200, 100, 150, 200,
		200, 100,
		&x, &y, &w, &h));
	CHECK(!composition_preview_overlay_rect(
		100, 100, 0, 200,
		100, 100, 100, 100,
		200, 100,
		&x, &y, &w, &h));
	CHECK(!composition_preview_overlay_rect(
		100, 100, 400, 200,
		100, 100, 200, 200,
		0, 100,
		&x, &y, &w, &h));
	CHECK(!composition_preview_overlay_rect(
		100, 100, 400, 200,
		100, 100, 200, 200,
		200, 100,
		NULL, &y, &w, &h));
}


static void
TestForceOpaqueRectSubregion()
{
	/* 8x4 parent bitmap filled with transparent sentinel pixels (alpha=0x12). */
	uint32_t pixels[4][8];
	for (uint32_t row = 0; row < 4; row++) {
		for (uint32_t col = 0; col < 8; col++)
			pixels[row][col] = 0x12000000U | (row << 8) | col;
	}

	/* Force opaque only on inner 5x2 rect starting at (x=2, y=1). */
	uint8_t* sub = (uint8_t*)&pixels[1][2];
	composition_force_opaque_rect(sub, 8 * 4, 5, 2);

	for (uint32_t row = 0; row < 4; row++) {
		for (uint32_t col = 0; col < 8; col++) {
			bool inside = (row >= 1 && row < 3 && col >= 2 && col < 7);
			uint32_t expected = (inside ? 0xFF000000U : 0x12000000U)
				| (row << 8) | col;
			CHECK(pixels[row][col] == expected);
		}
	}
}


int
main()
{
	TestHookPresenceRequirement();
	TestClearAllLayersWithCountZero();
	TestRejectsUnauthorizedTeamWithoutCommitting();
	TestRejectsZeroHandleAndTooManyLayersAndZeroCap();
	TestCapabilityEnforcementAndBounds();
	TestUnderlayCapabilityAndFlag();
	TestCaptureRequestValidation();
	TestAlphaPunchAndPremultipliedSrcOver();
	TestCopyOpaqueSpanVectorizedAndUnaligned();
	TestOverlayTokenOnlyFastPath();
	TestEffectiveLayerLimit();
	TestDeferredLayerPresentCapabilityAndFlag();
	TestLayerCaptureRequestValidation();
	TestPreviewOverlayRectMapping();
	TestForceOpaqueRectSubregion();

	printf("%d of %d checks failed\n", sFailures, sChecks);
	return sFailures == 0 ? 0 : 1;
}
