/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT license.
 * SPDX-License-Identifier: MIT
 */
#ifndef I2C_HID_INPUT_READY_LINE_H
#define I2C_HID_INPUT_READY_LINE_H


#include <ACPI.h>
#include <OS.h>


// The interrupt line of an I2C HID device, read as a level. The device
// asserts the line while an input report is ready. Some devices return
// their last report again when the host reads the input register while
// no report is ready.
class InputReadyLine {
public:
								InputReadyLine();
								~InputReadyLine();

			// With allowInterrupt, a device without a GPIO interrupt may
			// use a plain one, which requires BeginRead() and EndRead().
			status_t			Init(acpi_module_info* acpi,
									acpi_handle device,
									bool allowInterrupt = false);

			bool				IsAsserted() const;

			// Whether the line is an interrupt, whose edges can be missed.
			bool				IsInterrupt() const
									{ return fIrq >= 0; }

			// For a line that is an interrupt rather than a GPIO pad: call
			// BeginRead() before reading the input register, and EndRead()
			// after it, whether the read worked or not.
			void				BeginRead();
			void				EndRead();

private:
			status_t			_InitInterrupt(acpi_module_info* acpi,
									acpi_handle device);
	static	int32				_Interrupt(void* data);

			area_id				fArea;
			volatile uint32*	fPadConfig;
			uint32				fStateMask;
			bool				fActiveLow;

			int32				fIrq;
			bool				fLevelTriggered;
			int32				fAsserted;
};


#endif // I2C_HID_INPUT_READY_LINE_H
