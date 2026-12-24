/*
** Copyright 2004, Axel Dörfler, axeld@pinc-software.de. All rights reserved.
** Distributed under the terms of the MIT License.
*/
#ifndef CONSOLE_H
#define CONSOLE_H


#include <boot/platform/generic/text_console.h>
#include <efi/protocol/console-control.h>


status_t console_init(void);
uint32 console_check_boot_keys(void);
void set_console_control_mode(efi_console_control_screen_mode mode);


#endif	/* CONSOLE_H */
