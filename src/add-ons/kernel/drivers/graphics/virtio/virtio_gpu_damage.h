/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef VIRTIO_GPU_DAMAGE_H
#define VIRTIO_GPU_DAMAGE_H


#include <stdint.h>


/*!	The update thread's own state. */
typedef struct {
	int32_t	last_sequence;
	bool	was_complete;
} virtio_gpu_damage_state;


/*!	Decides whether the update thread copies the frame buffer to the host on
	this tick. \a reportingComplete is set by app_server while it reports every
	change it makes and nothing else writes the frame buffer; \a sequence
	counts those reports.
*/
static inline bool
virtio_gpu_should_refresh(bool reportingComplete, int32_t sequence,
	virtio_gpu_damage_state* state)
{
	bool changed = sequence != state->last_sequence;
	bool becameComplete = reportingComplete && !state->was_complete;
	state->last_sequence = sequence;
	state->was_complete = reportingComplete;
	return !reportingComplete || changed || becameComplete;
}


#endif	// VIRTIO_GPU_DAMAGE_H
