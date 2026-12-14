/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _ACPI_EC_H
#define _ACPI_EC_H


#include <module.h>


#define ACPI_EC_MODULE_NAME "bus_managers/acpi/ec/v1"


typedef struct acpi_ec_module_info {
	module_info info;

	status_t	(*read)(uint8 address, uint8* value);
	status_t	(*write)(uint8 address, uint8 value);
} acpi_ec_module_info;


#endif	/* _ACPI_EC_H */
