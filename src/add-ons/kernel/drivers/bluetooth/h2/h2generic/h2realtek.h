/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _H2REALTEK_H_
#define _H2REALTEK_H_


#include <USB3.h>

#include "h2generic.h"


bool realtek_needs_firmware(const usb_device_descriptor* descriptor);
status_t realtek_load_firmware(bt_usb_dev* bdev);


#endif
