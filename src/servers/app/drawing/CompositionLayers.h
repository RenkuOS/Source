/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef COMPOSITION_LAYERS_H
#define COMPOSITION_LAYERS_H


#ifndef __cplusplus
#	include <stdbool.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__SSE2__)
#	include <emmintrin.h>
#endif


/* Portable copies of capability flags so host tests need no Haiku headers. */
#define RENKU_LAYER_CAP_ALPHA			0x01U
#define RENKU_LAYER_CAP_SCALING			0x02U
#define RENKU_LAYER_CAP_CLIP_REGION		0x04U
#define RENKU_LAYER_CAP_UNDERLAY		0x08U
#define RENKU_LAYER_CAP_DEFER_PRESENT	0x10U
#define RENKU_LAYER_CAP_CAPTURE			0x20U
#define RENKU_LAYER_FLAG_UNDERLAY		0x10U
#define RENKU_LAYER_FLAG_DEFER_PRESENT	0x20U
#define RENKU_LAYER_MAX_CLIP_RECTS		64U
#define RENKU_CAPTURE_MAX_WIDTH			7680U
#define RENKU_CAPTURE_MAX_HEIGHT		4320U
#define RENKU_LAYER_CAPTURE_MAX_DIM		4096U
#define RENKU_CAPTURE_MAX_BYTES			(((uint64_t)128) << 20)


typedef struct {
	uint16_t	left;
	uint16_t	top;
	uint16_t	right;
	uint16_t	bottom;
} composition_rect;


typedef struct {
	uint32_t	max_layers;
	uint32_t	flags;
} composition_layer_caps;


typedef struct {
	uint32_t				size;
	uint64_t				buffer;
	composition_rect		source;
	composition_rect		destination;
	const composition_rect*	visible;
	uint32_t				visible_count;
	uint32_t				z_order;
	uint8_t					alpha;
	uint32_t				flags;
} composition_layer_desc;


typedef int32_t (*composition_validate_fn)(uint64_t buffer, int32_t team,
	void* cookie);
typedef int32_t (*composition_commit_fn)(const composition_layer_desc* layers,
	uint32_t count, uint64_t* sequence, void* cookie);


/*!	All three layer hooks must be present together. */
static inline bool
composition_layers_hooks_usable(bool hasCaps, bool hasValidate, bool hasCommit)
{
	return hasCaps && hasValidate && hasCommit;
}


/*!	Validates an inclusive rectangle against optional screen bounds (pass 0
	for unbounded, e.g. source rectangles in buffer coordinates).
*/
static inline bool
composition_rect_valid(composition_rect r, uint32_t maxWidth,
	uint32_t maxHeight)
{
	if (r.left > r.right || r.top > r.bottom)
		return false;
	if (maxWidth > 0 && (uint32_t)r.right >= maxWidth)
		return false;
	if (maxHeight > 0 && (uint32_t)r.bottom >= maxHeight)
		return false;
	return true;
}


/*!	Validates a single layer against driver capabilities and screen bounds. */
static inline bool
composition_layer_valid(const composition_layer_desc* layer, size_t minSize,
	const composition_layer_caps* caps, uint32_t screenWidth,
	uint32_t screenHeight)
{
	if (layer == NULL || caps == NULL || (size_t)layer->size < minSize)
		return false;
	if (layer->buffer == 0)
		return false;
	if (!composition_rect_valid(layer->source, 0, 0))
		return false;
	if (!composition_rect_valid(layer->destination, screenWidth, screenHeight))
		return false;

	if (layer->alpha != 255U
		&& (caps->flags & RENKU_LAYER_CAP_ALPHA) == 0) {
		return false;
	}

	uint32_t srcW = (uint32_t)(layer->source.right - layer->source.left) + 1U;
	uint32_t srcH = (uint32_t)(layer->source.bottom - layer->source.top) + 1U;
	uint32_t dstW = (uint32_t)(layer->destination.right - layer->destination.left) + 1U;
	uint32_t dstH = (uint32_t)(layer->destination.bottom - layer->destination.top) + 1U;
	if ((srcW != dstW || srcH != dstH)
		&& (caps->flags & RENKU_LAYER_CAP_SCALING) == 0) {
		return false;
	}

	if ((layer->flags & RENKU_LAYER_FLAG_UNDERLAY) != 0U
		&& (caps->flags & RENKU_LAYER_CAP_UNDERLAY) == 0U) {
		return false;
	}

	if ((layer->flags & RENKU_LAYER_FLAG_DEFER_PRESENT) != 0U
		&& (caps->flags & RENKU_LAYER_CAP_DEFER_PRESENT) == 0U) {
		return false;
	}

	if (layer->visible_count > 0) {
		if ((caps->flags & RENKU_LAYER_CAP_CLIP_REGION) == 0)
			return false;
		if (layer->visible == NULL
			|| layer->visible_count > RENKU_LAYER_MAX_CLIP_RECTS) {
			return false;
		}
		for (uint32_t i = 0; i < layer->visible_count; i++) {
			if (!composition_rect_valid(layer->visible[i], screenWidth,
					screenHeight)) {
				return false;
			}
		}
	}

	return true;
}


/*!	Validates an entire layer batch (capabilities, bounds, and per-team buffer
	ownership via \a validateFn) before invoking \a commitFn atomically.
	Returns 0 (B_OK) on success, negative error code on rejection.
*/
static inline int32_t
composition_layers_commit(const composition_layer_caps* caps,
	uint32_t screenWidth, uint32_t screenHeight, size_t minLayerSize,
	const composition_layer_desc* layers, const int32_t* ownerTeams,
	uint32_t count, composition_validate_fn validateFn,
	composition_commit_fn commitFn, void* cookie, uint64_t* sequence,
	int32_t errUnsupported, int32_t errBadValue, int32_t errPerm)
{
	if (caps == NULL || caps->max_layers == 0
		|| validateFn == NULL || commitFn == NULL) {
		return errUnsupported;
	}

	if (count > caps->max_layers)
		return errBadValue;

	if (count == 0)
		return commitFn(NULL, 0, sequence, cookie);

	if (layers == NULL || ownerTeams == NULL)
		return errBadValue;

	for (uint32_t i = 0; i < count; i++) {
		if (!composition_layer_valid(&layers[i], minLayerSize, caps,
				screenWidth, screenHeight)) {
			return errBadValue;
		}
		int32_t vrc = validateFn(layers[i].buffer, ownerTeams[i], cookie);
		if (vrc != 0)
			return vrc < 0 ? vrc : errPerm;
	}

	return commitFn(layers, count, sequence, cookie);
}


/*!	Validates an on-demand screen capture request before invoking the
	accelerant hook (checks struct version size, source rectangle bounds,
	dimensions matching the source rectangle, stride, and overflow-safe
	total byte count).
*/
static inline bool
composition_capture_request_valid(uint32_t reqSize, size_t minSize,
	const void* buffer, uint32_t bytesPerRow, uint32_t width, uint32_t height,
	composition_rect source, uint32_t screenWidth, uint32_t screenHeight,
	bool supportedColorSpace)
{
	if ((size_t)reqSize < minSize || buffer == NULL || !supportedColorSpace)
		return false;
	if (!composition_rect_valid(source, screenWidth, screenHeight))
		return false;
	uint32_t srcW = (uint32_t)(source.right - source.left) + 1U;
	uint32_t srcH = (uint32_t)(source.bottom - source.top) + 1U;
	if (width == 0U || height == 0U || width != srcW || height != srcH
		|| width > RENKU_CAPTURE_MAX_WIDTH || height > RENKU_CAPTURE_MAX_HEIGHT) {
		return false;
	}
	uint64_t minRow = (uint64_t)width * (uint64_t)4;
	if ((uint64_t)bytesPerRow < minRow)
		return false;
	uint64_t total = (uint64_t)bytesPerRow * (uint64_t)height;
	if (total == (uint64_t)0 || total > RENKU_CAPTURE_MAX_BYTES)
		return false;
	return true;
}


/*!	Validates a v3 per-layer 3D capture request (GPU-scaled readback of a
	single hardware layer buffer into a caller bitmap or sub-rectangle).
*/
static inline bool
composition_layer_capture_request_valid(uint32_t reqSize, size_t minSize,
	uint64_t layerBuffer, const void* buffer, uint32_t bytesPerRow,
	uint32_t width, uint32_t height, bool supportedColorSpace)
{
	if ((size_t)reqSize < minSize || buffer == NULL || !supportedColorSpace)
		return false;
	if (layerBuffer == (uint64_t)0 || layerBuffer > (uint64_t)0xFFFFFFFFU)
		return false;
	if (width == 0U || height == 0U
		|| width > RENKU_LAYER_CAPTURE_MAX_DIM
		|| height > RENKU_LAYER_CAPTURE_MAX_DIM) {
		return false;
	}
	uint64_t minRow = (uint64_t)width * (uint64_t)4;
	if ((uint64_t)bytesPerRow < minRow)
		return false;
	uint64_t total = (uint64_t)bytesPerRow * (uint64_t)height;
	if (total == (uint64_t)0 || total > RENKU_CAPTURE_MAX_BYTES)
		return false;
	return true;
}


/*!	Maps an inclusive 3D overlay rectangle in desktop coordinates onto the
	scaled sub-rectangle inside a [0, previewWidth) x [0, previewHeight)
	window preview bitmap. Inward rounding (ceil on inset starts, floor on
	inset ends) preserves decorator tabs, rounded cutouts, and borders without
	bleeding 3D overlay pixels outside the window content area.
*/
static inline bool
composition_preview_overlay_rect(int32_t contentLeft, int32_t contentTop,
	int32_t contentWidth, int32_t contentHeight,
	int32_t overlayLeft, int32_t overlayTop,
	int32_t overlayRight, int32_t overlayBottom,
	int32_t previewWidth, int32_t previewHeight,
	int32_t* outDstX, int32_t* outDstY,
	int32_t* outDstW, int32_t* outDstH)
{
	if (outDstX == NULL || outDstY == NULL || outDstW == NULL || outDstH == NULL)
		return false;
	if (contentWidth <= 0 || contentHeight <= 0
		|| previewWidth <= 0 || previewHeight <= 0) {
		return false;
	}
	if (overlayLeft > overlayRight || overlayTop > overlayBottom)
		return false;

	int64_t cRight = (int64_t)contentLeft + (int64_t)contentWidth - 1;
	int64_t cBottom = (int64_t)contentTop + (int64_t)contentHeight - 1;
	int64_t left = (int64_t)overlayLeft > (int64_t)contentLeft
		? (int64_t)overlayLeft : (int64_t)contentLeft;
	int64_t top = (int64_t)overlayTop > (int64_t)contentTop
		? (int64_t)overlayTop : (int64_t)contentTop;
	int64_t right = (int64_t)overlayRight < cRight
		? (int64_t)overlayRight : cRight;
	int64_t bottom = (int64_t)overlayBottom < cBottom
		? (int64_t)overlayBottom : cBottom;
	if (left > right || top > bottom)
		return false;

	int64_t relLeft = left - (int64_t)contentLeft;
	int64_t relRight = (right - (int64_t)contentLeft) + 1;
	int64_t relTop = top - (int64_t)contentTop;
	int64_t relBottom = (bottom - (int64_t)contentTop) + 1;

	int32_t dstLeft = relLeft == 0 ? 0
		: (int32_t)((relLeft * (int64_t)previewWidth + (int64_t)contentWidth - 1)
			/ (int64_t)contentWidth);
	int32_t dstRight = relRight == (int64_t)contentWidth ? previewWidth
		: (int32_t)((relRight * (int64_t)previewWidth) / (int64_t)contentWidth);
	int32_t dstTop = relTop == 0 ? 0
		: (int32_t)((relTop * (int64_t)previewHeight + (int64_t)contentHeight - 1)
			/ (int64_t)contentHeight);
	int32_t dstBottom = relBottom == (int64_t)contentHeight ? previewHeight
		: (int32_t)((relBottom * (int64_t)previewHeight) / (int64_t)contentHeight);

	if (dstLeft < 0)
		dstLeft = 0;
	if (dstLeft >= previewWidth)
		dstLeft = previewWidth - 1;
	if (dstRight <= dstLeft)
		dstRight = dstLeft + 1;
	if (dstRight > previewWidth)
		dstRight = previewWidth;

	if (dstTop < 0)
		dstTop = 0;
	if (dstTop >= previewHeight)
		dstTop = previewHeight - 1;
	if (dstBottom <= dstTop)
		dstBottom = dstTop + 1;
	if (dstBottom > previewHeight)
		dstBottom = previewHeight;

	*outDstX = dstLeft;
	*outDstY = dstTop;
	*outDstW = dstRight - dstLeft;
	*outDstH = dstBottom - dstTop;
	return *outDstW > 0 && *outDstH > 0;
}


/*!	Copies an opaque 32-bit B_RGB32 span while forcing alpha = 0xFF so legacy
	apps that leave the alpha byte zeroed stay opaque over underlay layers.
*/
static inline void
composition_copy_opaque_span(uint32_t* dst, const uint32_t* src, size_t count)
{
	size_t i = 0;
#if defined(__SSE2__)
	const __m128i alphaMask = _mm_set1_epi32((int)0xFF000000U);
	for (; i + 4 <= count; i += 4) {
		__m128i v;
		memcpy(&v, src + i, sizeof(v));
		v = _mm_or_si128(v, alphaMask);
		memcpy(dst + i, &v, sizeof(v));
	}
#endif
	for (; i < count; i++)
		dst[i] = src[i] | 0xFF000000U;
}


/*!	Forces alpha = 0xFF in-place across a BGRA32 sub-rectangle so opaque 3D
	overlay buffers (which may leave alpha zeroed for XRGB8888 scanout) render
	opaquely in RGBA32 preview bitmaps.
*/
static inline void
composition_force_opaque_rect(uint8_t* bits, uint32_t bytesPerRow,
	uint32_t width, uint32_t height)
{
	if (bits == NULL || width == 0U || height == 0U
		|| (uint64_t)bytesPerRow < (uint64_t)width * (uint64_t)4) {
		return;
	}
	bool aligned = (((uintptr_t)bits & (uintptr_t)3) == 0)
		&& ((bytesPerRow & 3U) == 0U);
	for (uint32_t y = 0U; y < height; y++) {
		uint8_t* rowBytes = bits + (size_t)y * (size_t)bytesPerRow;
		if (aligned) {
			uint32_t* row32 = (uint32_t*)rowBytes;
			composition_copy_opaque_span(row32, row32, width);
		} else {
			for (uint32_t x = 0U; x < width; x++)
				rowBytes[(size_t)x * 4U + 3U] = 0xFFU;
		}
	}
}


/*!	Punches transparent alpha (0x00000000) into the 2D desktop buffer so an
	underlay composition layer shows through cleanly.
*/
static inline void
composition_punch_underlay_span(uint32_t* dst, size_t count)
{
	for (size_t i = 0; i < count; i++)
		dst[i] = 0x00000000U;
}


/*!	Composites straight-color (b, g, r) with coverage \a alpha onto a
	premultiplied BGRA8888 destination pixel \a dst (exact associative
	SRC_OVER). When \a dst starts at (0,0,0,0), the result is premultiplied
	(b*a/255, g*a/255, r*a/255, a); when \a dst starts opaque (a=255), alpha
	stays 255.
*/
static inline void
composition_blend_over_premul(uint8_t dst[4], uint8_t b, uint8_t g, uint8_t r,
	uint8_t alpha)
{
	const uint32_t a = alpha;
	const uint32_t inv = 255U - a;
	dst[0] = (uint8_t)((b * a + dst[0] * inv + 127U) / 255U);
	dst[1] = (uint8_t)((g * a + dst[1] * inv + 127U) / 255U);
	dst[2] = (uint8_t)((r * a + dst[2] * inv + 127U) / 255U);
	dst[3] = (uint8_t)(a + (dst[3] * inv + 127U) / 255U);
}


/*!	Reference premultiplied SRC_OVER blend of 2D desktop pixel \a top over
	opaque underlay pixel \a bottom (mirrors the GPU blend shader).
*/
static inline void
composition_composite_desktop_over_underlay(uint8_t out[4],
	const uint8_t top[4], const uint8_t bottom[4])
{
	const uint32_t inv = 255U - (uint32_t)top[3];
	uint32_t b = (uint32_t)top[0] + ((uint32_t)bottom[0] * inv + 127U) / 255U;
	uint32_t g = (uint32_t)top[1] + ((uint32_t)bottom[1] * inv + 127U) / 255U;
	uint32_t r = (uint32_t)top[2] + ((uint32_t)bottom[2] * inv + 127U) / 255U;
	out[0] = (uint8_t)(b > 255U ? 255U : b);
	out[1] = (uint8_t)(g > 255U ? 255U : g);
	out[2] = (uint8_t)(r > 255U ? 255U : r);
	out[3] = 255U;
}


/*!	Returns true when an overlay registration keeps the same geometry and flags
	on an already-active hardware layer with a non-zero buffer handle (either a
	buffer-token swap or a same-token frame poke), so 2D desktop pixels are
	unchanged and Compositor can sync the layer without re-compositing 2D.
*/
static inline bool
composition_overlay_sync_only(uint32_t oldImageId, uint32_t newImageId,
	bool sameGeometryAndFlags, bool alreadyActive)
{
	return alreadyActive && sameGeometryAndFlags
		&& oldImageId != 0 && newImageId != 0;
}


/*!	Returns the maximum hardware overlay count allowed across output capacity
	\a maxOut, compositor cap \a maxCompositor, and driver capability
	\a driverMaxLayers.
*/
static inline uint32_t
composition_effective_layer_limit(uint32_t maxOut, uint32_t maxCompositor,
	uint32_t driverMaxLayers)
{
	uint32_t limit = maxOut < maxCompositor ? maxOut : maxCompositor;
	return limit < driverMaxLayers ? limit : driverMaxLayers;
}


/*!	Returns true when desktop damage and a non-empty hardware layer batch
	should be committed atomically (layers staged first with DEFER_PRESENT,
	then a single batched flush_region wakes the accelerant once).
*/
static inline bool
composition_should_defer_layer_present(bool hasDesktopDamage, bool hasOverlays,
	uint32_t overlayCount, uint32_t capsFlags)
{
	return hasDesktopDamage && hasOverlays && overlayCount > 0U
		&& (capsFlags & RENKU_LAYER_CAP_DEFER_PRESENT) != 0U;
}


#endif	// COMPOSITION_LAYERS_H
