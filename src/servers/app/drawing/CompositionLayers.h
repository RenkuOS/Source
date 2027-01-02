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


/* Portable copies of capability flags so host tests need no Haiku headers. */
#define RENKU_LAYER_CAP_ALPHA			0x01U
#define RENKU_LAYER_CAP_SCALING			0x02U
#define RENKU_LAYER_CAP_CLIP_REGION		0x04U
#define RENKU_LAYER_CAP_UNDERLAY		0x08U
#define RENKU_LAYER_FLAG_UNDERLAY		0x10U
#define RENKU_LAYER_MAX_CLIP_RECTS		64U
#define RENKU_CAPTURE_MAX_WIDTH			7680U
#define RENKU_CAPTURE_MAX_HEIGHT		4320U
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


#endif	// COMPOSITION_LAYERS_H
