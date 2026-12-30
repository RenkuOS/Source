/*
 * SPDX-License-Identifier: MIT
 *
 * ThorVG configuration for the SVG translator. This replaces the config.h
 * that upstream generates with Meson for the features enabled here.
 */

#ifndef _TVG_CONFIG_H_
#define _TVG_CONFIG_H_

#define THORVG_VERSION_STRING "1.1.4"
#define THORVG_CPU_ENGINE_SUPPORT 1
#define THORVG_PARTIAL_RENDER_SUPPORT 1
#define THORVG_SVG_LOADER_SUPPORT 1

#endif
