/*
 * Copyright 2020, Jérôme Duval, jerome.duval@gmail.com.
 *
 * Distributed under the terms of the MIT License.
 */
#ifndef _PCH_I2C_H
#define _PCH_I2C_H


#include "pch_i2c_hardware.h"

extern "C" {
#	include "acpi.h"
}

#include <condition_variable.h>
#include <i2c.h>
#include <lock.h>


//#define TRACE_PCH_I2C
#ifdef TRACE_PCH_I2C
#	define TRACE(x...) dprintf("\33[33mpch_i2c_pci:\33[0m " x)
#else
#	define TRACE(x...) ;
#endif
#define TRACE_ALWAYS(x...)	dprintf("\33[33mpch_i2c_pci:\33[0m " x)
#define ERROR(x...)			dprintf("\33[33mpch_i2c_pci:\33[0m " x)
#define CALLED(x...)		TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


#define PCH_I2C_ACPI_DEVICE_MODULE_NAME "busses/i2c/pch_i2c/acpi/driver_v1"
#define PCH_I2C_PCI_DEVICE_MODULE_NAME "busses/i2c/pch_i2c/pci/driver_v1"
#define PCH_I2C_FDT_DEVICE_MODULE_NAME "busses/i2c/pch_i2c/fdt/driver_v1"
#define PCH_I2C_SIM_MODULE_NAME "busses/i2c/pch_i2c/device/v1"


#define write32(address, data) \
	(*reinterpret_cast<volatile uint32*>(address) = (data))
#define read32(address) \
	(*reinterpret_cast<volatile uint32*>(address))



extern device_manager_info* gDeviceManager;
extern i2c_for_controller_interface* gI2c;
extern acpi_module_info* gACPI;
extern driver_module_info gPchI2cAcpiDevice;
extern driver_module_info gPchI2cPciDevice;
extern driver_module_info gPchI2cFdtDevice;


status_t pch_i2c_acpi_std_ops(int32 op, ...);
acpi_status pch_i2c_scan_bus_callback(acpi_handle object, uint32 nestingLevel,
	void *context, void** returnValue);


enum pch_version {
	PCH_NONE,
	PCH_EMAG,
	PCH_HASWELL,
	PCH_ATOM,
	PCH_BRASWELL,
	PCH_SKYLAKE,
	PCH_APL,
	PCH_CANNONLAKE,
	PCH_TIGERLAKE,
	PCH_GEMINILAKE,
	PCH_JASPERLAKE
};


struct pch_i2c_crs {
	uint16	i2c_addr;
	uint32	irq;
	uint8	irq_triggering;
	uint8	irq_polarity;
	uint8	irq_shareable;
	uint32	bus_speed;

	uint32	addr_bas;
	uint32	addr_len;

	// ACPICA uses the same fields for IRQ and ExtendedIRQ, but their
	// interrupt numbers have different widths. An empty descriptor
	// supplies no line and must not overwrite a previously valid IRQ.
	template<typename Interrupt>
	void SetInterrupt(const Interrupt& descriptor)
	{
		if (descriptor.InterruptCount == 0)
			return;
		irq = descriptor.Interrupts[0];
		irq_triggering = descriptor.Triggering;
		irq_polarity = descriptor.Polarity;
		irq_shareable = descriptor.Shareable;
	}
};


typedef enum {
	PCH_I2C_IRQ_LEGACY,
	PCH_I2C_IRQ_MSI,
	PCH_I2C_IRQ_MSI_X_SHARED
} pch_i2c_irq_type;


typedef struct {
	phys_addr_t base_addr;
	uint64 map_size;
	uint32 irq;
	i2c_bus sim;

	device_node* node;
	device_node* driver_node;

	pch_version version;

	area_id registersArea;
	addr_t registers;
	uint32 capabilities;

	uint16 ss_hcnt;
	uint16 ss_lcnt;
	uint16 fs_hcnt;
	uint16 fs_lcnt;
	uint16 hs_hcnt;
	uint16 hs_lcnt;
	uint32 sda_hold_time;

	uint8 tx_fifo_depth;
	uint8 rx_fifo_depth;

	uint32 masterConfig;

	// transfer
	// The caller owns busy through cleanup. The IRQ only reports completion.
	spinlock irq_lock;
	int32	busy;
	int32	stopped;
	ConditionVariable wait_read, wait_write, wait_busy;
	i2c_op	op;
	void*	buffer;
	size_t	length;
	uint32	flags;
	int32	error;
	uint32	abort_source;	// IC_TX_ABRT_SOURCE of the last abort

	mutex	lock;
	status_t (*scan_bus)(i2c_bus_cookie cookie);

	// The bus is shared with the P-Unit (ACPI _SEM returns 1): every
	// transfer has to hold the P-Unit semaphore.
	bool	punit_semaphore;

	// Called once the controller is ready for transfers, and before it is
	// shut down (for the ACPI GenericSerialBus operation region).
	void	(*bus_started)(void* cookie);
	void	(*bus_stopping)(void* cookie);
	void*	bus_hook_cookie;
} pch_i2c_sim_info;


status_t pch_i2c_transfer(pch_i2c_sim_info* bus, i2c_op op,
	i2c_addr slaveAddress, const void* cmdBuffer, size_t cmdLength,
	void* dataBuffer, size_t dataLength);


#endif // _PCH_I2C_H
