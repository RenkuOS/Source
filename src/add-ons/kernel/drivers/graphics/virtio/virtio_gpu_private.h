/*
 * Copyright 2023, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2026, the RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef VIRTIO_GPU_PRIVATE_H
#define VIRTIO_GPU_PRIVATE_H


#include <graphic_driver.h>

#include <lock.h>
#include <util/DoublyLinkedList.h>
#include <virtio.h>
#include <virtio_info.h>

#include "viogpu.h"


#define DEVICE_NAME				"virtio_gpu"
//#define TRACE_VIRTIO_GPU
#ifdef TRACE_VIRTIO_GPU
#	define TRACE(x...) dprintf(DEVICE_NAME ": " x)
#else
#	define TRACE(x...) ;
#endif
#define ERROR(x...)			dprintf("\33[33m" DEVICE_NAME ":\33[0m " x)
#define CALLED() 			TRACE("CALLED %s\n", __PRETTY_FUNCTION__)


// how many commands can be with the device at the same time
#define VIRTIO_GPU_COMMAND_COUNT	16


struct virtio_gpu_command : DoublyLinkedListLinkImpl<virtio_gpu_command> {
	addr_t					buffer;			// one page
	phys_addr_t				physicalAddress;
	sem_id					done;
};

typedef DoublyLinkedList<virtio_gpu_command> virtio_gpu_command_list;


struct virtio_gpu_driver_info {
	device_node*			node;
	::virtio_device			virtio_device;
	virtio_device_interface*	virtio;

	uint64 					features;

	::virtio_queue			controlQueue;
	mutex					commandLock;	// the state of the display
	area_id					commandArea;
	virtio_gpu_command		commands[VIRTIO_GPU_COMMAND_COUNT];
	spinlock				commandListLock;	// freeCommands
	virtio_gpu_command_list	freeCommands;
	sem_id					freeCommandCount;
	int64					fenceId;

	::virtio_queue			cursorQueue;

	int						displayResourceId;
	uint32					framebufferWidth;
	uint32					framebufferHeight;
	area_id					framebufferArea;
	addr_t					framebuffer;
	size_t					framebufferSize;
	uint32					displayWidth;
	uint32					displayHeight;

	thread_id				updateThread;
	bool					updateThreadRunning;

	area_id					sharedArea;
	virtio_gpu_shared_info* sharedInfo;

	// The display is set up on the first open and torn down after the last
	// handle is freed; app_server and any accelerant clones share it.
	mutex					openLock;
	int32					openCount;
	char					deviceName[64];	// as published, for clones
};


struct virtio_gpu_handle {
	virtio_gpu_driver_info*		info;
};


#endif	// VIRTIO_GPU_PRIVATE_H
