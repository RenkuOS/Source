/*
 * Copyright 2007-2009, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Stefano Ceccherini <stefano.ceccherini@gmail.com>
 */
#ifndef _INTERFACE_PRIVATE_H
#define _INTERFACE_PRIVATE_H


#include <GraphicsDefs.h>
#include <SupportDefs.h>


void _init_global_fonts_();
extern "C" status_t _fini_interface_kit_();


class BFont;
class BString;


namespace BPrivate {

bool		get_mode_parameter(uint32 mode, int32& width, int32& height,
				uint32& colorSpace);
int32		get_bytes_per_row(color_space colorSpace, int32 width);

void		get_workspaces_layout(uint32* _columns, uint32* _rows);
void		set_workspaces_layout(uint32 columns, uint32 rows);

float		get_workspace_ui_scale(int32 workspace);
void		set_workspace_ui_scale(int32 workspace, float scale);

bool		get_control_look(BString& path);
status_t	set_control_look(const BString& path);
bool		update_control_look();

float		compose_spacing(float spacing, float itemSpacing);

const BFont*	menu_font();
bool		update_system_fonts();

status_t	lock_screen_session();
status_t	unlock_screen_session();
bool		is_screen_session_locked();

}	// namespace BPrivate

extern "C" {
status_t	renku_lock_screen_session(void);
status_t	renku_unlock_screen_session(void);
bool		renku_is_screen_session_locked(void);
}


#endif	// _INTERFACE_PRIVATE_H
