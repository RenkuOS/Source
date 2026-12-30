/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _ACPI_EC_H
#define _ACPI_EC_H


#include <ACPI.h>
#include <module.h>


#define ACPI_EC_MODULE_NAME "bus_managers/acpi/ec/v1"


struct acpi_ec_cookie;
typedef struct acpi_ec_cookie* acpi_ec_handle;


typedef struct acpi_ec_module_info {
	module_info info;

	// Acquire/release hold the target EC's lock (and ACPI _GLK) across
	// multi-byte transactions (e.g. ACPI 13.9 SMBus sequences). Passing
	// ecHandle == NULL selects the first registered live EC.
	status_t	(*acquire)(acpi_handle ecHandle, acpi_ec_handle* _ec);
	void		(*release)(acpi_ec_handle ec);
	status_t	(*read_locked)(acpi_ec_handle ec, uint8 address, uint8* value);
	status_t	(*write_locked)(acpi_ec_handle ec, uint8 address, uint8 value);

	// Convenience single-byte helpers.
	status_t	(*read)(acpi_handle ecHandle, uint8 address, uint8* value);
	status_t	(*write)(acpi_handle ecHandle, uint8 address, uint8 value);
} acpi_ec_module_info;


#endif	/* _ACPI_EC_H */
