/*
 * Copyright 2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
 * Copyright 2011, Rene Gollent, rene@gollent.com. All rights reserved.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef VIDEO_H
#define VIDEO_H


class Menu;
class MenuItem;

bool video_mode_hook(Menu *menu, MenuItem *item);
Menu *video_mode_menu();

/*!	Sets the final graphics mode for the kernel without drawing the splash,
	and asks the kernel to show its debug output on that screen. Used when the
	boot debug output option is set, where the splash is skipped.
*/
void video_switch_to_debug_screen();

#endif	/* VIDEO_H */
