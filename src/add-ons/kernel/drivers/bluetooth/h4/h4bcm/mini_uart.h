/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef H4BCM_MINI_UART_H
#define H4BCM_MINI_UART_H


#include <SupportDefs.h>


/*!	Where the Bluetooth controller's UART is, as the ACPI tables of the
	Raspberry Pi UEFI firmware describe it.
*/
struct mini_uart_resources {
	phys_addr_t	uart;		// the AUX block's mini UART registers
	uint32		interrupt;
	phys_addr_t	gpio;		// the GPIO block (pin functions, pulls)
	uint32		baudRate;	// the controller's initial speed
};


typedef void (*mini_uart_receive_hook)(const uint8* data, size_t length);


status_t	mini_uart_find(mini_uart_resources* resources);

status_t	mini_uart_open(const mini_uart_resources* resources, uint32 clock,
				mini_uart_receive_hook hook);
void		mini_uart_close();

status_t	mini_uart_send(const uint8* data, size_t length);
void		mini_uart_dump_state();


#endif	// H4BCM_MINI_UART_H
