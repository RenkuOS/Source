/*
 * Copyright 2001-2008, Haiku.
 * Distributed under the terms of the MIT License.
 */
#ifndef _APPSERVER_CONFIG_H
#define _APPSERVER_CONFIG_H

// This is defined to place the server in test mode, which modifies certain things like
// system keyboard shortcuts. Note that it is possible, though senseless, to place it in
// regular mode and still use a display driver which depends on the R5 app_server
#ifndef TEST_MODE
#	define TEST_MODE 0
#endif

// Define this if you want the display driver to emulate the input server.
#if TEST_MODE
#	define ENABLE_INPUT_SERVER_EMULATION
//#	define USE_DIRECT_WINDOW_TEST_MODE
#endif

// This is the application signature of our app_server when running as a
// regular application. When running as the app_server, this is not used.
#define SERVER_SIGNATURE "application/x-vnd.haiku-app-server"

// Folder for additional window decorators
#define DECORATORS_DIR "/boot/home/config/add-ons/decorators/"

// Whether windows draw to their own buffers, which a compositor then combines
// to make up the screen, until the Appearance preferences say otherwise.
#define COMPOSITED_DESKTOP_DEFAULT false

// What the compositor adds to windows when it is used.
#define COMPOSITED_SHADOWS_DEFAULT true
#define COMPOSITED_ROUNDED_CORNERS_DEFAULT true
#define COMPOSITED_DRAG_TRANSPARENCY_DEFAULT false
#define COMPOSITED_WOBBLY_WINDOWS_DEFAULT false
#define COMPOSITED_WOBBLINESS_DEFAULT 50
// Glass: 0 is off, 1 turns window borders to glass, 2 whole windows. The
// opacity, in percent, is how much of a window is laid over the blur.
#define COMPOSITED_GLASS_DEFAULT 0
#define COMPOSITED_GLASS_OPACITY_DEFAULT 70
#define COMPOSITED_LAMP_EFFECT_DEFAULT false
#define COMPOSITED_WORKSPACE_SLIDE_DEFAULT false

// These definitions provide the server something to use for default
// system fonts.
#define DEFAULT_FONT_SIZE 12.0f

#define DEFAULT_PLAIN_FONT_FAMILY "Noto Sans"
#define DEFAULT_PLAIN_FONT_STYLE "Regular"

#define FALLBACK_PLAIN_FONT_FAMILY "Noto Sans Thai"
#define FALLBACK_PLAIN_FONT_STYLE "Regular"

#define DEFAULT_BOLD_FONT_FAMILY "Noto Sans"
#define DEFAULT_BOLD_FONT_STYLE "Bold"

#define FALLBACK_BOLD_FONT_FAMILY "Noto Sans Thai"
#define FALLBACK_BOLD_FONT_STYLE "Bold"

#define DEFAULT_FIXED_FONT_FAMILY "Noto Sans Mono"
#define DEFAULT_FIXED_FONT_STYLE "Regular"

#define FALLBACK_FIXED_FONT_FAMILY "Noto Sans Thai"
#define FALLBACK_FIXED_FONT_STYLE "Regular"

// This is the port capacity for all monitoring objects - ServerApps
// and ServerWindows
#define DEFAULT_MONITOR_PORT_SIZE 50

#endif	/* _APPSERVER_CONFIG_H */
