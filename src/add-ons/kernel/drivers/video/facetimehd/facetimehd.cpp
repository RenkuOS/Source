/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "facetimehd_priv.h"

#include <util/AutoLock.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define FACETIMEHD_DRIVER_MODULE_NAME	"drivers/video/facetimehd/driver_v1"
#define FACETIMEHD_DEVICE_MODULE_NAME	"drivers/video/facetimehd/device_v1"


static device_manager_info* sDeviceManager;


static status_t
fthd_ensure_firmware_ready(FthdDevice* dev)
{
	if (dev->fwLoaded)
		return B_OK;

	if (!dev->hwInitialized) {
		fthd_iommu_clear_all(dev);
		dev->iommuAlloc.Init(S2_IOMMU_PAGE_COUNT, 1);

		status_t status = fthd_hw_init(dev);
		if (status != B_OK)
			return status;
		dev->hwInitialized = true;
	}

	status_t status = fthd_isp_boot(dev);
	if (status != B_OK)
		return status;

	fthd_hw_irq_enable(dev);

	status = fthd_isp_firmware_start(dev);
	if (status != B_OK) {
		fthd_hw_irq_disable(dev);
		fthd_isp_uninit(dev);
		return status;
	}

	dev->fwLoaded = true;
	return B_OK;
}


struct FthdHandle {
	FthdDevice*	dev;
};


static status_t
fthd_start_streaming_locked(FthdDevice* dev, FthdHandle* owner)
{
	if (dev->streaming)
		return (dev->streamOwner == owner) ? B_OK : B_BUSY;

	status_t status = fthd_ensure_firmware_ready(dev);
	if (status != B_OK)
		return status;

	status = fthd_dma_alloc_buffers(dev);
	if (status != B_OK)
		return status;

	status = fthd_isp_start_channel(dev);
	if (status != B_OK) {
		fthd_dma_free_buffers(dev);
		return status;
	}

	dev->streaming = true;
	dev->streamOwner = owner;
	status = fthd_dma_queue_all_buffers(dev);
	if (status != B_OK) {
		dev->streaming = false;
		dev->streamOwner = NULL;
		fthd_isp_stop_channel(dev);
		fthd_dma_free_buffers(dev);
		return status;
	}

	FTHD_TRACE("streaming started (%" B_PRIu32 "x%" B_PRIu32 " YUYV @ %"
		B_PRIu32 " fps)\n", dev->activeWidth, dev->activeHeight,
		dev->frameRateQ8 / FTHD_FPS_SCALE);
	return B_OK;
}


static status_t
fthd_stop_streaming_locked(FthdDevice* dev)
{
	if (!dev->streaming)
		return B_OK;

	dev->streaming = false;
	dev->streamOwner = NULL;
	/* Wake any readers blocked on frameReadySem so they observe !streaming */
	release_sem_etc(dev->frameReadySem, FTHD_FRAME_BUFFERS,
		B_DO_NOT_RESCHEDULE);
	status_t status = fthd_isp_stop_channel(dev);
	snooze(50000);
	fthd_dma_free_buffers(dev);
	FTHD_TRACE("streaming stopped\n");
	return status;
}


static status_t
fthd_map_bar(FthdDevice* dev, uint8 barIndex, const char* name,
	area_id* outArea, volatile uint8** outAddr, size_t* outSize)
{
	phys_addr_t base = dev->pciInfo.u.h0.base_registers[barIndex];
	size_t size = dev->pciInfo.u.h0.base_register_sizes[barIndex];

	if ((dev->pciInfo.u.h0.base_register_flags[barIndex]
			& PCI_address_type) == PCI_address_type_64) {
		base |= (phys_addr_t)dev->pciInfo.u.h0.base_registers[barIndex + 1]
			<< 32;
	}

	if (base == 0 || size == 0) {
		FTHD_ERROR("BAR %u (%s) is unmapped or zero-sized\n", barIndex, name);
		return B_ERROR;
	}

	void* mapped = NULL;
	area_id area = map_physical_memory(name, base, size, B_ANY_KERNEL_ADDRESS,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &mapped);
	if (area < 0) {
		FTHD_ERROR("failed to map BAR %u (%s): %s\n", barIndex, name,
			strerror(area));
		return area;
	}

	*outArea = area;
	*outAddr = (volatile uint8*)mapped;
	*outSize = size;
	return B_OK;
}


/* #pragma mark - Device Module (file operations) */


static status_t
fthd_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
fthd_uninit_device(void* deviceCookie)
{
	(void)deviceCookie;
}


static status_t
fthd_open(void* deviceCookie, const char* path, int openMode, void** _cookie)
{
	FthdDevice* dev = (FthdDevice*)deviceCookie;
	FthdHandle* handle = (FthdHandle*)calloc(1, sizeof(FthdHandle));
	if (handle == NULL)
		return B_NO_MEMORY;
	handle->dev = dev;

	MutexLocker locker(dev->lock);

	dev->openCount++;
	if (!dev->fwLoaded) {
		/* Attempt firmware bring-up; non-fatal on open so tools can query status */
		status_t status = fthd_ensure_firmware_ready(dev);
		if (status != B_OK) {
			FTHD_TRACE("deferred firmware load on open: %s\n",
				strerror(status));
		}
	}

	*_cookie = handle;
	return B_OK;
}


static status_t
fthd_close(void* cookie)
{
	FthdHandle* handle = (FthdHandle*)cookie;
	if (handle == NULL)
		return B_BAD_VALUE;
	FthdDevice* dev = handle->dev;
	MutexLocker locker(dev->lock);

	if (dev->openCount > 0)
		dev->openCount--;
	if (dev->streaming && (dev->openCount == 0 || dev->streamOwner == handle))
		fthd_stop_streaming_locked(dev);

	return B_OK;
}


static status_t
fthd_free(void* cookie)
{
	free(cookie);
	return B_OK;
}


static status_t
fthd_read(void* cookie, off_t pos, void* buffer, size_t* _length)
{
	FthdHandle* handle = (FthdHandle*)cookie;
	FthdDevice* dev = handle->dev;
	(void)pos;

	if (buffer == NULL || _length == NULL || *_length == 0)
		return B_BAD_VALUE;
	if (!fthd_is_user_range(buffer, *_length)) {
		*_length = 0;
		return B_BAD_ADDRESS;
	}

	{
		MutexLocker locker(dev->lock);
		if (!dev->streaming) {
			status_t status = fthd_start_streaming_locked(dev, handle);
			if (status != B_OK) {
				*_length = 0;
				return status;
			}
		}
	}

	facetimehd_frame frame;
	memset(&frame, 0, sizeof(frame));
	frame.data = buffer;
	frame.buffer_size = *_length;
	frame.timeout = 2000000;

	status_t status = fthd_dma_dequeue_frame(dev, &frame, false);
	if (status != B_OK) {
		*_length = 0;
		return status;
	}

	*_length = frame.bytes_used;
	return B_OK;
}


static status_t
fthd_write(void* cookie, off_t pos, const void* buffer, size_t* _length)
{
	(void)cookie;
	(void)pos;
	(void)buffer;
	*_length = 0;
	return B_READ_ONLY_DEVICE;
}


static status_t
fthd_ioctl(void* cookie, uint32 op, void* buffer, size_t length)
{
	FthdHandle* handle = (FthdHandle*)cookie;
	FthdDevice* dev = handle->dev;

	switch (op) {
		case FACETIMEHD_GET_INFO:
		{
			if (buffer == NULL || length < sizeof(facetimehd_info))
				return B_BAD_VALUE;
			if (!fthd_is_user_range(buffer, sizeof(facetimehd_info)))
				return B_BAD_ADDRESS;
			MutexLocker locker(dev->lock);
			facetimehd_info info;
			memset(&info, 0, sizeof(info));
			info.sensor_width = dev->sensorWidth;
			info.sensor_height = dev->sensorHeight;
			info.sensor_id0 = dev->sensorId0;
			info.sensor_id1 = dev->sensorId1;
			info.active_width = dev->activeWidth;
			info.active_height = dev->activeHeight;
			info.frame_rate = dev->frameRateQ8 / FTHD_FPS_SCALE;
			info.firmware_loaded = dev->fwLoaded ? 1 : 0;
			info.streaming = dev->streaming ? 1 : 0;
			return user_memcpy(buffer, &info, sizeof(info));
		}

		case FACETIMEHD_GET_FORMAT:
		{
			if (buffer == NULL || length < sizeof(facetimehd_format))
				return B_BAD_VALUE;
			if (!fthd_is_user_range(buffer, sizeof(facetimehd_format)))
				return B_BAD_ADDRESS;
			MutexLocker locker(dev->lock);
			facetimehd_format fmt;
			fmt.width = dev->activeWidth;
			fmt.height = dev->activeHeight;
			fmt.bytes_per_line = dev->bytesPerLine;
			fmt.frame_size = dev->frameSize;
			fmt.pixel_format = FACETIMEHD_PIX_FMT_YUYV;
			fmt.frame_rate = dev->frameRateQ8 / FTHD_FPS_SCALE;
			return user_memcpy(buffer, &fmt, sizeof(fmt));
		}

		case FACETIMEHD_SET_FORMAT:
		{
			if (buffer == NULL || length < sizeof(facetimehd_format))
				return B_BAD_VALUE;
			if (!fthd_is_user_range(buffer, sizeof(facetimehd_format)))
				return B_BAD_ADDRESS;
			facetimehd_format fmt;
			if (user_memcpy(&fmt, buffer, sizeof(fmt)) != B_OK)
				return B_BAD_ADDRESS;

			MutexLocker locker(dev->lock);
			if (dev->streaming)
				return B_BUSY;

			fthd_clamp_format(dev->sensorWidth, dev->sensorHeight,
				&fmt.width, &fmt.height, &fmt.bytes_per_line, &fmt.frame_size);
			fmt.pixel_format = FACETIMEHD_PIX_FMT_YUYV;

			uint32 fps = fthd_clamp_fps(fmt.frame_rate);
			fmt.frame_rate = fps;

			dev->activeWidth = fmt.width;
			dev->activeHeight = fmt.height;
			dev->bytesPerLine = fmt.bytes_per_line;
			dev->frameSize = fmt.frame_size;
			dev->frameRateQ8 = fps * FTHD_FPS_SCALE;

			return user_memcpy(buffer, &fmt, sizeof(fmt));
		}

		case FACETIMEHD_LOAD_FIRMWARE:
		{
			MutexLocker locker(dev->lock);
			return fthd_ensure_firmware_ready(dev);
		}

		case FACETIMEHD_START_STREAMING:
		{
			MutexLocker locker(dev->lock);
			return fthd_start_streaming_locked(dev, handle);
		}

		case FACETIMEHD_STOP_STREAMING:
		{
			MutexLocker locker(dev->lock);
			if (dev->streaming && dev->streamOwner != NULL
				&& dev->streamOwner != handle) {
				return B_BUSY;
			}
			return fthd_stop_streaming_locked(dev);
		}

		case FACETIMEHD_DEQUEUE_FRAME:
		{
			if (buffer == NULL || length < sizeof(facetimehd_frame))
				return B_BAD_VALUE;
			if (!fthd_is_user_range(buffer, sizeof(facetimehd_frame)))
				return B_BAD_ADDRESS;
			facetimehd_frame frame;
			if (user_memcpy(&frame, buffer, sizeof(frame)) != B_OK)
				return B_BAD_ADDRESS;
			if (!fthd_is_user_range(frame.data, frame.buffer_size))
				return B_BAD_ADDRESS;

			{
				MutexLocker locker(dev->lock);
				if (dev->streaming && dev->streamOwner != NULL
					&& dev->streamOwner != handle) {
					return B_BUSY;
				}
			}

			status_t status = fthd_dma_dequeue_frame(dev, &frame, false);
			if (status != B_OK)
				return status;
			return user_memcpy(buffer, &frame, sizeof(frame));
		}

		case FACETIMEHD_GET_CONTROL:
		{
			if (buffer == NULL || length < sizeof(facetimehd_control))
				return B_BAD_VALUE;
			if (!fthd_is_user_range(buffer, sizeof(facetimehd_control)))
				return B_BAD_ADDRESS;
			facetimehd_control ctrl;
			if (user_memcpy(&ctrl, buffer, sizeof(ctrl)) != B_OK)
				return B_BAD_ADDRESS;

			MutexLocker locker(dev->lock);
			switch (ctrl.id) {
				case FACETIMEHD_CTRL_BRIGHTNESS:
					ctrl.value = dev->brightness;
					break;
				case FACETIMEHD_CTRL_CONTRAST:
					ctrl.value = dev->contrast;
					break;
				case FACETIMEHD_CTRL_SATURATION:
					ctrl.value = dev->saturation;
					break;
				case FACETIMEHD_CTRL_HUE:
					ctrl.value = dev->hue;
					break;
				case FACETIMEHD_CTRL_AUTO_WHITE_BALANCE:
					ctrl.value = dev->autoWhiteBalance;
					break;
				case FACETIMEHD_CTRL_EXPOSURE_AUTO_PRIORITY:
					ctrl.value = dev->exposureAutoPriority;
					break;
				default:
					return B_BAD_VALUE;
			}
			return user_memcpy(buffer, &ctrl, sizeof(ctrl));
		}

		case FACETIMEHD_SET_CONTROL:
		{
			if (buffer == NULL || length < sizeof(facetimehd_control))
				return B_BAD_VALUE;
			if (!fthd_is_user_range(buffer, sizeof(facetimehd_control)))
				return B_BAD_ADDRESS;
			facetimehd_control ctrl;
			if (user_memcpy(&ctrl, buffer, sizeof(ctrl)) != B_OK)
				return B_BAD_ADDRESS;

			MutexLocker locker(dev->lock);
			return fthd_isp_set_control(dev, ctrl.id, ctrl.value);
		}

		default:
			return B_DEV_INVALID_IOCTL;
	}
}


/* #pragma mark - Driver Module (PCI probe / lifecycle) */


static float
fthd_supports_device(device_node* parent)
{
	const char* bus = NULL;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			!= B_OK || strcmp(bus, "pci") != 0) {
		return 0.0f;
	}

	uint16 vendorID = 0;
	uint16 deviceID = 0;
	if (sDeviceManager->get_attr_uint16(parent, B_DEVICE_VENDOR_ID, &vendorID,
			false) != B_OK
		|| sDeviceManager->get_attr_uint16(parent, B_DEVICE_ID, &deviceID,
			false) != B_OK) {
		return 0.0f;
	}

	if (vendorID == PCI_VENDOR_BROADCOM && deviceID == PCI_DEVICE_BCM1570)
		return 0.9f;

	return 0.0f;
}


static status_t
fthd_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{ B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{ .string = "Apple FaceTime HD Camera (BCM1570)" } },
		{ NULL }
	};
	return sDeviceManager->register_node(parent, FACETIMEHD_DRIVER_MODULE_NAME,
		attrs, NULL, NULL);
}


static status_t
fthd_init_driver(device_node* node, void** _driverCookie)
{
	FthdDevice* dev = (FthdDevice*)calloc(1, sizeof(FthdDevice));
	if (dev == NULL)
		return B_NO_MEMORY;

	dev->node = node;
	dev->s2IoArea = -1;
	dev->s2MemArea = -1;
	dev->ispIoArea = -1;
	dev->irqWorkSem = -1;
	dev->irqWorkerThread = -1;
	dev->irqEnabled = 0;
	dev->frameReadySem = -1;
	for (uint32 i = 0; i < FTHD_FRAME_BUFFERS; i++)
		dev->buffers[i].area = -1;
	dev->ddrModel = 4;
	dev->ddrSpeed = 450;
	dev->activeWidth = FACETIMEHD_DEFAULT_WIDTH;
	dev->activeHeight = FACETIMEHD_DEFAULT_HEIGHT;
	dev->bytesPerLine = FACETIMEHD_DEFAULT_WIDTH * 2;
	dev->frameSize = FACETIMEHD_DEFAULT_WIDTH * FACETIMEHD_DEFAULT_HEIGHT * 2;
	dev->frameRateQ8 = FTHD_FPS_MAX;
	dev->brightness = 128;
	dev->contrast = 128;
	dev->saturation = 128;
	dev->hue = 128;
	dev->autoWhiteBalance = 1;
	dev->exposureAutoPriority = 0;

	B_INITIALIZE_SPINLOCK(&dev->ioLock);
	B_INITIALIZE_SPINLOCK(&dev->frameQueueLock);
	mutex_init(&dev->lock, "facetimehd lock");
	mutex_init(&dev->cmdLock, "facetimehd cmd");
	mutex_init(&dev->allocLock, "facetimehd alloc");
	mutex_init(&dev->irqWorkerLock, "facetimehd irq worker");

	device_node* parent = sDeviceManager->get_parent_node(node);
	status_t status = sDeviceManager->get_driver(parent,
		(driver_module_info**)&dev->pci, (void**)&dev->pciDevice);
	sDeviceManager->put_node(parent);
	if (status != B_OK)
		goto err_mutex;

	dev->pci->get_pci_info(dev->pciDevice, &dev->pciInfo);

	/* Enable memory space & bus mastering, clear INTx disable */
	{
		uint16 cmd = dev->pci->read_pci_config(dev->pciDevice, PCI_command, 2);
		cmd |= PCI_command_memory | PCI_command_master;
		cmd &= ~PCI_command_int_disable;
		dev->pci->write_pci_config(dev->pciDevice, PCI_command, 2, cmd);
	}

	/* Disable ASPM/CLKPM to prevent streaming hangs on BCM1570 */
	fthd_hw_disable_aspm(dev);

	status = fthd_map_bar(dev, FTHD_BAR_S2_IO, "facetimehd s2_io",
		&dev->s2IoArea, &dev->s2Io, &dev->s2IoSize);
	if (status != B_OK)
		goto err_mutex;

	status = fthd_map_bar(dev, FTHD_BAR_S2_MEM, "facetimehd s2_mem",
		&dev->s2MemArea, &dev->s2Mem, &dev->s2MemSize);
	if (status != B_OK)
		goto err_bars;

	status = fthd_map_bar(dev, FTHD_BAR_ISP_IO, "facetimehd isp_io",
		&dev->ispIoArea, &dev->ispIo, &dev->ispIoSize);
	if (status != B_OK)
		goto err_bars;

	dev->irqWorkSem = create_sem(0, "facetimehd irq work");
	dev->frameReadySem = create_sem(0, "facetimehd frame ready");
	if (dev->irqWorkSem < 0 || dev->frameReadySem < 0) {
		status = B_NO_MEMORY;
		goto err_sems;
	}

	dev->stopWorker = false;
	dev->irqWorkerThread = spawn_kernel_thread(fthd_irq_worker,
		"facetimehd irq", B_REAL_TIME_PRIORITY, dev);
	if (dev->irqWorkerThread < 0) {
		status = dev->irqWorkerThread;
		goto err_sems;
	}
	resume_thread(dev->irqWorkerThread);

	/* Prefer MSI; fall back to legacy PCI interrupt line */
	dev->irq = dev->pciInfo.u.h0.interrupt_line;
	if (dev->pci->get_msi_count(dev->pciDevice) >= 1) {
		uint32 msiVector = 0;
		if (dev->pci->configure_msi(dev->pciDevice, 1, &msiVector) == B_OK
			&& dev->pci->enable_msi(dev->pciDevice) == B_OK) {
			dev->irq = msiVector;
			dev->msiEnabled = true;
			FTHD_TRACE("enabled MSI (vector %" B_PRIu32 ")\n", dev->irq);
		}
	}

	if (dev->irq != 0 && dev->irq != 0xff) {
		status = install_io_interrupt_handler(dev->irq, fthd_irq_handler, dev,
			0);
		if (status != B_OK) {
			FTHD_ERROR("failed to install IRQ handler on %" B_PRIu32 ": %s\n",
				dev->irq, strerror(status));
			goto err_irq;
		}
		dev->irqInstalled = true;
	} else {
		FTHD_ERROR("no valid IRQ/MSI assigned\n");
		status = B_ERROR;
		goto err_irq;
	}

	FTHD_TRACE("attached BCM1570 PCI:%u:%u:%u (S2_IO=%" B_PRIuSIZE
		", S2_MEM=%" B_PRIuSIZE ", ISP_IO=%" B_PRIuSIZE ")\n",
		dev->pciInfo.bus, dev->pciInfo.device, dev->pciInfo.function,
		dev->s2IoSize, dev->s2MemSize, dev->ispIoSize);

	*_driverCookie = dev;
	return B_OK;

err_irq:
	if (dev->msiEnabled) {
		dev->pci->disable_msi(dev->pciDevice);
		dev->pci->unconfigure_msi(dev->pciDevice);
	}
	dev->stopWorker = true;
	delete_sem(dev->irqWorkSem);
	dev->irqWorkSem = -1;
	wait_for_thread(dev->irqWorkerThread, NULL);
err_sems:
	if (dev->irqWorkSem >= 0)
		delete_sem(dev->irqWorkSem);
	if (dev->frameReadySem >= 0)
		delete_sem(dev->frameReadySem);
err_bars:
	if (dev->ispIoArea >= 0)
		delete_area(dev->ispIoArea);
	if (dev->s2MemArea >= 0)
		delete_area(dev->s2MemArea);
	if (dev->s2IoArea >= 0)
		delete_area(dev->s2IoArea);
err_mutex:
	mutex_destroy(&dev->irqWorkerLock);
	mutex_destroy(&dev->allocLock);
	mutex_destroy(&dev->cmdLock);
	mutex_destroy(&dev->lock);
	free(dev);
	return status;
}


static void
fthd_uninit_driver(void* driverCookie)
{
	FthdDevice* dev = (FthdDevice*)driverCookie;
	if (dev == NULL)
		return;

	{
		MutexLocker locker(dev->lock);
		if (dev->streaming)
			fthd_stop_streaming_locked(dev);

		if (dev->fwLoaded)
			fthd_isp_powerdown(dev);
	}

	if (dev->irqInstalled) {
		fthd_hw_irq_disable(dev);
		remove_io_interrupt_handler(dev->irq, fthd_irq_handler, dev);
		dev->irqInstalled = false;
	}

	dev->stopWorker = true;
	if (dev->irqWorkSem >= 0) {
		delete_sem(dev->irqWorkSem);
		dev->irqWorkSem = -1;
	}
	if (dev->irqWorkerThread >= 0)
		wait_for_thread(dev->irqWorkerThread, NULL);

	if (dev->fwLoaded || dev->hwInitialized) {
		fthd_isp_uninit(dev);
		fthd_hw_deinit(dev);
	}

	if (dev->msiEnabled) {
		dev->pci->disable_msi(dev->pciDevice);
		dev->pci->unconfigure_msi(dev->pciDevice);
	}

	if (dev->frameReadySem >= 0)
		delete_sem(dev->frameReadySem);
	if (dev->ispIoArea >= 0)
		delete_area(dev->ispIoArea);
	if (dev->s2MemArea >= 0)
		delete_area(dev->s2MemArea);
	if (dev->s2IoArea >= 0)
		delete_area(dev->s2IoArea);

	mutex_destroy(&dev->irqWorkerLock);
	mutex_destroy(&dev->allocLock);
	mutex_destroy(&dev->cmdLock);
	mutex_destroy(&dev->lock);
	free(dev);
}


static status_t
fthd_register_child_devices(void* cookie)
{
	FthdDevice* dev = (FthdDevice*)cookie;
	return sDeviceManager->publish_device(dev->node,
		FACETIMEHD_DEVICE_PREFIX "/0", FACETIMEHD_DEVICE_MODULE_NAME);
}


static driver_module_info sFaceTimeHDDriverModule = {
	{
		FACETIMEHD_DRIVER_MODULE_NAME,
		0,
		NULL
	},
	fthd_supports_device,
	fthd_register_device,
	fthd_init_driver,
	fthd_uninit_driver,
	fthd_register_child_devices,
	NULL,	// rescan
	NULL,	// removed
};


static device_module_info sFaceTimeHDDeviceModule = {
	{
		FACETIMEHD_DEVICE_MODULE_NAME,
		0,
		NULL
	},
	fthd_init_device,
	fthd_uninit_device,
	NULL,	// remove
	fthd_open,
	fthd_close,
	fthd_free,
	fthd_read,
	fthd_write,
	NULL,	// io
	fthd_ioctl,
	NULL,	// select
	NULL,	// deselect
};


module_dependency module_dependencies[] = {
	{ B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager },
	{}
};


module_info* modules[] = {
	(module_info*)&sFaceTimeHDDriverModule,
	(module_info*)&sFaceTimeHDDeviceModule,
	NULL
};
