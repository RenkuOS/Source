/*
 * Copyright 2005-2008, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */
#ifndef _WINDOW_INFO_H_
#define _WINDOW_INFO_H_


#include <Rect.h>
#include <SupportDefs.h>


class BBitmap;

struct window_info {
	team_id		team;
	int32		server_token;

	int32		thread;
	int32		client_token;
	int32		client_port;
	uint32		workspaces;

	int32		layer;	// see ServerWindow::GetInfo()
	uint32		feel;
	uint32		flags;
	int32		window_left;
	int32		window_top;
	int32		window_right;
	int32		window_bottom;

	int32		show_hide_level;
	bool		is_mini;
} _PACKED;

struct client_window_info : window_info {
	float		tab_height;
	float		border_size;
	char		name[0];
} _PACKED;

enum window_action {
	B_MINIMIZE_WINDOW,
	B_BRING_TO_FRONT
};


// Private BeOS compatible window API

void do_window_action(int32 window_id, int32 action, BRect zoomRect, bool zoom);
client_window_info* get_window_info(int32 token);
int32* get_token_list(team_id app, int32 *count);
void do_bring_to_front_team(BRect zoomRect, team_id app, bool zoom);
void do_minimize_team(BRect zoomRect, team_id app, bool zoom);

// Haiku additions

class BWindow;

namespace BPrivate {

status_t get_application_order(int32 workspace, team_id** _apps, int32* _count);
status_t get_window_order(int32 workspace, int32** _tokens, int32* _count);

// RenkuOS: for a window that draws its own title bar. Called while the primary
// mouse button is held down on it, the window follows the pointer until the
// button is released, as if dragged by a title tab. On any error the window
// stays put, and the caller moves it itself.
status_t begin_window_drag(BWindow* window);

// RenkuOS: the window's contents, as the compositor has them, scaled into
// the bitmap, which must be B_RGB32 or B_RGBA32 and known to app_server.
enum {
	// keep the aspect ratio and never scale up, at the left top of the bitmap
	WINDOW_PREVIEW_FIT			= 0x01,
	// include the tab and the border
	WINDOW_PREVIEW_DECORATOR	= 0x02
};

status_t get_window_preview(int32 windowToken, BBitmap* bitmap,
	uint32 flags = 0, BRect* _used = NULL);
// RenkuOS: while this application wants it, hidden windows and windows on
// other workspaces keep their last picture for get_window_preview().
status_t keep_window_previews(bool keep);

// RenkuOS: compositor-native live window zoom/repositioning transform.
struct window_transform_spec {
	int32	window_token;
	BRect	target_frame;
	uint8	alpha;
	uint8	_reserved[3];
	int32	z_order;
};

// RenkuOS: smoothly animate and render normal desktop windows at scaled
// compositor target frames without resizing or redrawing them. Passing
// count == 0 restores all transforms owned by the calling team over durationMs.
status_t set_window_transforms(const window_transform_spec* specs,
	int32 count, uint32 durationMs = 0);

// RenkuOS: Mission Control & Window Snapping window actions by server token.
status_t set_window_workspaces(int32 windowToken, uint32 workspaces);
status_t snap_window(int32 windowToken, BRect outerFrame);

}	// namespace BPrivate


#endif	// _WINDOW_INFO_H_
