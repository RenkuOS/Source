/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 RenkuOS Contributors.
 */
#ifndef _NVMM_IGD_DISPLAY_H_
#define _NVMM_IGD_DISPLAY_H_

#include <stdbool.h>
#include <stdint.h>

/* Offsets relative to the mapped Intel display registers at BAR0 + 0x70000. */
#define NVMM_IGD_PIPE_COUNT 3U
#define NVMM_IGD_PIPE_STRIDE 0x1000U
#define NVMM_IGD_PLANE_CTL 0x180U
#define NVMM_IGD_PLANE_SURF 0x19cU
#define NVMM_IGD_CURSOR_CTL 0x080U
#define NVMM_IGD_CURSOR_BASE 0x084U
#define NVMM_IGD_PLANE_ENABLED (1U << 31)
#define NVMM_IGD_CURSOR_MODE_MASK 0x3fU

struct nvmm_igd_display_state {
	uint32_t plane[NVMM_IGD_PIPE_COUNT];
	uint32_t surface[NVMM_IGD_PIPE_COUNT];
	uint32_t cursor[NVMM_IGD_PIPE_COUNT];
	uint32_t cursor_base[NVMM_IGD_PIPE_COUNT];
	uint8_t planes;
	uint8_t cursors;
};


static inline bool
nvmm_igd_quiesce(volatile uint32_t *mmio, struct nvmm_igd_display_state *state)
{
	bool changed = false;
	if (state != 0) {
		state->planes = 0;
		state->cursors = 0;
	}
	for (uint32_t pipe = 0; pipe < NVMM_IGD_PIPE_COUNT; pipe++) {
		volatile uint32_t *reg = mmio + pipe * NVMM_IGD_PIPE_STRIDE / 4;
		uint32_t plane = reg[NVMM_IGD_PLANE_CTL / 4];
		if (plane != UINT32_MAX && (plane & NVMM_IGD_PLANE_ENABLED) != 0) {
			if (state != 0) {
				state->planes |= (uint8_t)(1U << pipe);
				state->plane[pipe] = plane;
				state->surface[pipe] = reg[NVMM_IGD_PLANE_SURF / 4];
			}
			reg[NVMM_IGD_PLANE_CTL / 4] = plane & ~NVMM_IGD_PLANE_ENABLED;
			reg[NVMM_IGD_PLANE_SURF / 4] = 0;
			changed = true;
		}
		uint32_t cursor = reg[NVMM_IGD_CURSOR_CTL / 4];
		if (cursor != UINT32_MAX && (cursor & NVMM_IGD_CURSOR_MODE_MASK) != 0) {
			if (state != 0) {
				state->cursors |= (uint8_t)(1U << pipe);
				state->cursor[pipe] = cursor;
				state->cursor_base[pipe] = reg[NVMM_IGD_CURSOR_BASE / 4];
			}
			reg[NVMM_IGD_CURSOR_CTL / 4] = 0;
			reg[NVMM_IGD_CURSOR_BASE / 4] = 0;
			changed = true;
		}
	}
	(void)mmio[NVMM_IGD_PLANE_CTL / 4];
	return changed;
}


/* Only valid while the original DMA context and display mode still hold. */
static inline void
nvmm_igd_restore(volatile uint32_t *mmio,
	const struct nvmm_igd_display_state *state)
{
	for (uint32_t pipe = 0; pipe < NVMM_IGD_PIPE_COUNT; pipe++) {
		volatile uint32_t *reg = mmio + pipe * NVMM_IGD_PIPE_STRIDE / 4;
		if ((state->planes & (1U << pipe)) != 0) {
			reg[NVMM_IGD_PLANE_CTL / 4] = state->plane[pipe];
			reg[NVMM_IGD_PLANE_SURF / 4] = state->surface[pipe];
		}
		if ((state->cursors & (1U << pipe)) != 0) {
			reg[NVMM_IGD_CURSOR_CTL / 4] = state->cursor[pipe];
			reg[NVMM_IGD_CURSOR_BASE / 4] = state->cursor_base[pipe];
		}
	}
	(void)mmio[NVMM_IGD_PLANE_CTL / 4];
}

#endif /* _NVMM_IGD_DISPLAY_H_ */
