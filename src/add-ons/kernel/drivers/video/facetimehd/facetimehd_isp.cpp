/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

#include "facetimehd_priv.h"

#include <ACPI.h>
#include <FindDirectory.h>
#include <PCI.h>
#include <smbios.h>
#include <util/AutoLock.h>

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>


#define FTHD_FW_MAX_FILE_SIZE	(8 * 1024 * 1024)


static status_t
fthd_load_file(const char* name, uint8** outData, size_t* outSize)
{
	static const directory_which kDirectories[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_USER_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY,
	};

	int fd = -1;
	char path[B_PATH_NAME_LENGTH];

	for (size_t i = 0; i < B_COUNT_OF(kDirectories) && fd < 0; i++) {
		char base[B_PATH_NAME_LENGTH];
		if (find_directory(kDirectories[i], -1, false, base, sizeof(base))
				!= B_OK) {
			continue;
		}
		snprintf(path, sizeof(path), "%s/firmware/facetimehd/%s", base, name);
		fd = open(path, O_RDONLY);
	}

	if (fd < 0)
		return B_ENTRY_NOT_FOUND;

	off_t size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	if (size <= 0 || size > FTHD_FW_MAX_FILE_SIZE) {
		close(fd);
		return B_BAD_DATA;
	}

	uint8* data = (uint8*)malloc((size_t)size);
	if (data == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}

	ssize_t totalRead = 0;
	while (totalRead < size) {
		ssize_t n = read(fd, data + totalRead, (size_t)(size - totalRead));
		if (n <= 0) {
			free(data);
			close(fd);
			return B_IO_ERROR;
		}
		totalRead += n;
	}
	close(fd);

	FTHD_TRACE("loaded %s (%" B_PRIdOFF " bytes)\n", path, size);
	*outData = data;
	*outSize = (size_t)size;
	return B_OK;
}


struct FthdPciHop {
	uint8	device;
	uint8	function;
};


static bool
fthd_acpi_find_cmpe(acpi_module_info* acpi, const char* base, int depth,
	int maxDepth, char* outPath, size_t outSize)
{
	if (base == NULL || depth >= maxDepth)
		return false;

	char entry[128];
	void* counter = NULL;
	for (;;) {
		status_t status = acpi->get_next_entry(ACPI_TYPE_ANY, base, entry,
			sizeof(entry), &counter);
		if (status == B_NO_MEMORY)
			continue;
		if (status != B_OK)
			break;

		uint32 type = acpi->get_object_type(entry);
		if (type == ACPI_TYPE_METHOD) {
			if (fthd_acpi_is_cmpe_path(entry)) {
				strlcpy(outPath, entry, outSize);
				return true;
			}
		} else if (type == ACPI_TYPE_DEVICE || type == ACPI_TYPE_ANY) {
			if (fthd_acpi_find_cmpe(acpi, entry, depth + 1, maxDepth,
					outPath, outSize)) {
				return true;
			}
		}
	}
	return false;
}


static bool
fthd_build_pci_hop_chain(const pci_info& leafInfo, FthdPciHop* chain,
	size_t maxHops, size_t* _count, uint8* _rootBus)
{
	if (maxHops == 0)
		return false;

	chain[0].device = leafInfo.device;
	chain[0].function = leafInfo.function;
	size_t count = 1;
	uint8 curBus = leafInfo.bus;

	if (curBus != 0) {
		pci_module_info* pciBus = NULL;
		if (get_module(B_PCI_MODULE_NAME, (module_info**)&pciBus) != B_OK)
			return false;

		pci_info info;
		while (curBus != 0 && count < maxHops) {
			bool foundBridge = false;
			for (long idx = 0; pciBus->get_nth_pci_info(idx, &info) == B_OK;
					idx++) {
				if ((info.header_type & PCI_header_type_mask)
						== PCI_header_type_PCI_to_PCI_bridge
					&& info.u.h1.secondary_bus == curBus
					&& info.bus != curBus) {
					chain[count].device = info.device;
					chain[count].function = info.function;
					count++;
					curBus = info.bus;
					foundBridge = true;
					break;
				}
			}
			if (!foundBridge)
				break;
		}
		put_module(B_PCI_MODULE_NAME);
	}

	if (curBus != 0)
		return false;

	*_count = count;
	*_rootBus = curBus;
	return true;
}


static acpi_handle
fthd_acpi_find_pci_root(acpi_module_info* acpi, uint8 rootBus)
{
	static const char* kRootHids[] = { "PNP0A08", "PNP0A03" };
	char rootPath[128];

	for (size_t h = 0; h < B_COUNT_OF(kRootHids); h++) {
		for (uint32 idx = 0; acpi->get_device(kRootHids[h], idx, rootPath,
				sizeof(rootPath)) == B_OK; idx++) {
			acpi_handle handle = NULL;
			if (acpi->get_handle(NULL, rootPath, &handle) != B_OK
				|| handle == NULL) {
				continue;
			}
			acpi_object_type bbn;
			memset(&bbn, 0, sizeof(bbn));
			uint64 busNum = 0;
			if (acpi->evaluate_object(handle, "_BBN", NULL, &bbn,
					sizeof(bbn)) == B_OK
				&& bbn.object_type == ACPI_TYPE_INTEGER) {
				busNum = bbn.integer.integer;
			}
			if (busNum == rootBus)
				return handle;
		}
	}

	if (rootBus == 0) {
		acpi_handle handle = NULL;
		if (acpi->get_handle(NULL, "\\_SB_.PCI0", &handle) == B_OK)
			return handle;
	}
	return NULL;
}


static acpi_handle
fthd_acpi_find_child_adr(acpi_module_info* acpi, acpi_handle parent,
	uint8 device, uint8 function)
{
	acpi_handle child = NULL;
	while (acpi->get_next_object(ACPI_TYPE_DEVICE, parent, &child) == B_OK) {
		acpi_object_type adr;
		memset(&adr, 0, sizeof(adr));
		if (acpi->evaluate_object(child, "_ADR", NULL, &adr, sizeof(adr)) != B_OK
			|| adr.object_type != ACPI_TYPE_INTEGER) {
			continue;
		}
		uint32 devNum = (uint32)((adr.integer.integer >> 16) & 0xffff);
		uint32 funcNum = (uint32)(adr.integer.integer & 0xffff);
		if (devNum == device && (funcNum == function || funcNum == 0xffff))
			return child;
	}
	return NULL;
}


static void
fthd_acpi_enable_sensor(FthdDevice* dev)
{
	FthdPciHop chain[8];
	size_t hopCount = 0;
	uint8 rootBus = 0;
	if (!fthd_build_pci_hop_chain(dev->pciInfo, chain, B_COUNT_OF(chain),
			&hopCount, &rootBus)) {
		return;
	}

	acpi_module_info* acpi = NULL;
	if (get_module(B_ACPI_MODULE_NAME, (module_info**)&acpi) != B_OK)
		return;

	acpi_handle curHandle = fthd_acpi_find_pci_root(acpi, rootBus);
	if (curHandle == NULL) {
		put_module(B_ACPI_MODULE_NAME);
		return;
	}

	// Descend intermediate PCIe bridges by _ADR to the camera's parent port.
	for (size_t i = hopCount - 1; i >= 1; i--) {
		curHandle = fthd_acpi_find_child_adr(acpi, curHandle,
			chain[i].device, chain[i].function);
		if (curHandle == NULL) {
			put_module(B_ACPI_MODULE_NAME);
			return;
		}
	}

	// Match the camera's own ACPI companion node under that bridge (or scope
	// to the matched bridge node if the child lacks _ADR) — never walk root.
	acpi_handle leafHandle = fthd_acpi_find_child_adr(acpi, curHandle,
		chain[0].device, chain[0].function);
	acpi_handle scopeHandle = leafHandle != NULL ? leafHandle : curHandle;
	int searchDepth = leafHandle != NULL ? 2 : 3;

	char scopePath[256];
	acpi_data pathData;
	pathData.pointer = scopePath;
	pathData.length = sizeof(scopePath);
	scopePath[0] = '\0';
	if (acpi->ns_handle_to_pathname(scopeHandle, &pathData) != B_OK) {
		put_module(B_ACPI_MODULE_NAME);
		return;
	}
	scopePath[sizeof(scopePath) - 1] = '\0';

	char path[256];
	bool found = false;
	if (fthd_acpi_find_cmpe(acpi, scopePath, 0, searchDepth, path,
			sizeof(path))) {
		acpi_object_type arg;
		memset(&arg, 0, sizeof(arg));
		arg.object_type = ACPI_TYPE_INTEGER;
		arg.integer.integer = 1;

		acpi_objects args;
		args.count = 1;
		args.pointer = &arg;

		status_t status = acpi->evaluate_method(NULL, path, &args, NULL);
		if (status == B_OK) {
			FTHD_TRACE("enabled sensor CMOS via ACPI %s\n", path);
			found = true;
		} else {
			FTHD_TRACE("ACPI %s evaluation returned %s, continuing\n", path,
				strerror(status));
		}
	}

	put_module(B_ACPI_MODULE_NAME);
	if (!found)
		FTHD_TRACE("ACPI CMPE method not found under %s, continuing\n",
			scopePath);

	snooze(100000);
}


static bool
fthd_is_macbook_air()
{
	smbios_module_info* smbios = NULL;
	if (get_module(SMBIOS_MODULE_NAME, (module_info**)&smbios) != B_OK)
		return false;

	bool match = smbios->match_vendor_product("Apple Inc.", "MacBookAir");
	put_module(SMBIOS_MODULE_NAME);
	return match;
}


static inline uint32
ring_entry_offset(FthdChannel* chan, uint32 index)
{
	return chan->offset + index * FTHD_RING_ENTRY_SIZE;
}


static void
fthd_ring_init(FthdDevice* dev, FthdChannel* chan)
{
	chan->ringIdx = 0;
	if (chan->type == FTHD_CHAN_TYPE_H2T) {
		cpu_status state = disable_interrupts();
		acquire_spinlock(&chan->lock);
		for (uint32 i = 0; i < chan->size; i++) {
			uint32 entry = ring_entry_offset(chan, i);
			fthd_mem_write(dev, entry + FTHD_RING_OFF_ADDR_FLAGS, 1);
			fthd_mem_write(dev, entry + FTHD_RING_OFF_REQ_SIZE, 0);
			fthd_mem_write(dev, entry + FTHD_RING_OFF_RESP_SIZE, 0);
		}
		release_spinlock(&chan->lock);
		restore_interrupts(state);
	}
}


status_t
fthd_ring_send(FthdDevice* dev, FthdChannel* chan, uint32 dataOffset,
	uint32 reqSize, uint32 respSize, uint32* outEntry)
{
	if (chan == NULL || chan->size == 0)
		return B_NO_INIT;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&chan->lock);

	uint32 entry = ring_entry_offset(chan, chan->ringIdx);
	if (++chan->ringIdx >= chan->size)
		chan->ringIdx = 0;

	uint32 flags = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS);
	bool ownedByHost = ((flags & 1) != 0) ^ (chan->type != FTHD_CHAN_TYPE_H2T);
	if (!ownedByHost) {
		release_spinlock(&chan->lock);
		restore_interrupts(state);
		return B_WOULD_BLOCK;
	}

	fthd_mem_write(dev, entry + FTHD_RING_OFF_REQ_SIZE, reqSize);
	fthd_mem_write(dev, entry + FTHD_RING_OFF_RESP_SIZE, respSize);
	fthd_wmb();
	fthd_mem_write(dev, entry + FTHD_RING_OFF_ADDR_FLAGS,
		dataOffset | (chan->type == FTHD_CHAN_TYPE_H2T ? 0u : 1u));

	release_spinlock(&chan->lock);

	acquire_spinlock(&dev->ioLock);
	fthd_isp_write(dev, ISP_IRQ_DOORBELL, 0x10u << chan->source);
	release_spinlock(&dev->ioLock);
	restore_interrupts(state);

	if (outEntry != NULL)
		*outEntry = entry;
	return B_OK;
}


uint32
fthd_ring_receive(FthdDevice* dev, FthdChannel* chan)
{
	if (chan == NULL || chan->size == 0)
		return (uint32)-1;

	cpu_status state = disable_interrupts();
	acquire_spinlock(&chan->lock);

	uint32 entry = ring_entry_offset(chan, chan->ringIdx);
	uint32 flags = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS);
	bool ready = ((flags & 1) != 0) ^ (chan->type != FTHD_CHAN_TYPE_H2T);
	if (!ready) {
		release_spinlock(&chan->lock);
		restore_interrupts(state);
		return (uint32)-1;
	}

	if (chan->type == FTHD_CHAN_TYPE_H2T) {
		if (++chan->ringIdx >= chan->size)
			chan->ringIdx = 0;
	}

	release_spinlock(&chan->lock);
	restore_interrupts(state);
	return entry;
}


status_t
fthd_ring_wait(FthdDevice* dev, FthdChannel* chan, uint32 entry,
	bigtime_t timeoutUs)
{
	bigtime_t deadline = system_time() + timeoutUs;

	for (;;) {
		uint32 flags = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS);
		bool done = ((flags & 1) != 0) ^ (chan->type != FTHD_CHAN_TYPE_H2T);
		if (done)
			return B_OK;

		bigtime_t remaining = deadline - system_time();
		if (remaining <= 0) {
			FTHD_ERROR("channel %s timeout waiting for entry 0x%" B_PRIx32 "\n",
				chan->name, entry);
			return B_TIMED_OUT;
		}

		bigtime_t waitSlice = remaining > 50000 ? 50000 : remaining;
		acquire_sem_etc(chan->readySem, 1, B_RELATIVE_TIMEOUT, waitSlice);
	}
}


static void
fthd_handle_shared_malloc(FthdDevice* dev, FthdChannel* chan, uint32 entry)
{
	uint32 reqSize = fthd_mem_read(dev, entry + FTHD_RING_OFF_REQ_SIZE);
	uint32 address = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS)
		& ~3u;

	if (address != 0) {
		if (address < 64
			|| !fthd_mem_range_valid(dev, address - 64, sizeof(uint32))) {
			FTHD_ERROR("sharedmalloc invalid free address 0x%" B_PRIx32 "\n",
				address);
			return;
		}
		uint32 allocBase = 0;
		fthd_mem_copy_from(dev, &allocBase, address - 64, sizeof(allocBase));
		{
			MutexLocker allocLocker(dev->allocLock);
			dev->memAlloc.Free(allocBase);
		}
		fthd_ring_send(dev, chan, 0, 0, 0, NULL);
	} else if (reqSize > 0) {
		if (reqSize > 0x04000000u) {
			FTHD_ERROR("sharedmalloc oversized request %" B_PRIu32 "\n",
				reqSize);
			return;
		}
		uint32 allocBase = 0;
		bool ok;
		{
			MutexLocker allocLocker(dev->allocLock);
			ok = dev->memAlloc.Alloc(reqSize + 64, &allocBase);
		}
		if (!ok) {
			FTHD_ERROR("sharedmalloc failed for %" B_PRIu32 " bytes\n",
				reqSize);
			return;
		}
		fthd_mem_copy_to(dev, allocBase, &allocBase, sizeof(allocBase));
		fthd_ring_send(dev, chan, allocBase + 64, 0, 0, NULL);
	}
}


static void
fthd_handle_terminal(FthdDevice* dev, FthdChannel* chan, uint32 entry)
{
	uint32 reqSize = fthd_mem_read(dev, entry + FTHD_RING_OFF_REQ_SIZE);
	uint32 address = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS)
		& ~3u;

	if (address != 0 && reqSize > 0) {
		char msg[256];
		if (reqSize >= sizeof(msg))
			reqSize = sizeof(msg) - 1;
		if (fthd_mem_range_valid(dev, address, reqSize)) {
			fthd_mem_copy_from(dev, msg, address, reqSize);
			msg[reqSize] = '\0';
			FTHD_TRACE("FW: %s", msg);
		}
	}
	fthd_ring_send(dev, chan, 0, 0, 0, NULL);
}


static void
fthd_handle_buf_t2h(FthdDevice* dev, FthdChannel* chan, uint32 entry)
{
	uint32 respSize = fthd_mem_read(dev, entry + FTHD_RING_OFF_RESP_SIZE);
	uint32 address = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS);

	if ((address & 1) != 0)
		return;

	fthd_dma_handle_t2h(dev, address & ~3u);
	fthd_ring_send(dev, chan, (respSize & 0x10000000u) ? address : 0u,
		0, 0x80000000u, NULL);
}


static void
fthd_dispatch_channel(FthdDevice* dev, FthdChannel* chan)
{
	if (chan == dev->chanIo || chan == dev->chanBufH2T
		|| chan == dev->chanDebug) {
		release_sem_etc(chan->readySem, 1, B_DO_NOT_RESCHEDULE);
		return;
	}

	uint32 entry;
	while ((entry = fthd_ring_receive(dev, chan)) != (uint32)-1) {
		if (chan == dev->chanSharedMalloc)
			fthd_handle_shared_malloc(dev, chan, entry);
		else if (chan == dev->chanTerminal)
			fthd_handle_terminal(dev, chan, entry);
		else if (chan == dev->chanBufT2H)
			fthd_handle_buf_t2h(dev, chan, entry);
		else if (chan == dev->chanIoT2H)
			fthd_ring_send(dev, chan, 0, 0, 0, NULL);
	}
}


int32
fthd_irq_handler(void* data)
{
	FthdDevice* dev = (FthdDevice*)data;

	if (atomic_get(&dev->irqEnabled) == 0)
		return B_UNHANDLED_INTERRUPT;

	acquire_spinlock(&dev->ioLock);
	uint32 pending = fthd_isp_read(dev, ISP_IRQ_STATUS);
	release_spinlock(&dev->ioLock);

	if ((pending & ISP_IRQ_PENDING_MASK) == 0)
		return B_UNHANDLED_INTERRUPT;

	/* Mask at PCI level until worker processes pending IRQs */
	dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_MASK, 4, 0);
	release_sem_etc(dev->irqWorkSem, 1, B_DO_NOT_RESCHEDULE);
	return B_INVOKE_SCHEDULER;
}


int32
fthd_irq_worker(void* data)
{
	FthdDevice* dev = (FthdDevice*)data;

	while (!dev->stopWorker) {
		status_t status = acquire_sem(dev->irqWorkSem);
		if (status != B_OK || dev->stopWorker)
			break;

		MutexLocker workerLocker(dev->irqWorkerLock);
		if (dev->stopWorker || atomic_get(&dev->irqEnabled) == 0)
			continue;

		int iterations = 0;
		while (iterations++ < 500 && !dev->stopWorker
				&& atomic_get(&dev->irqEnabled) != 0) {
			cpu_status state = disable_interrupts();
			acquire_spinlock(&dev->ioLock);
			uint32 pending = fthd_isp_read(dev, ISP_IRQ_STATUS);
			release_spinlock(&dev->ioLock);
			restore_interrupts(state);

			if ((pending & ISP_IRQ_PENDING_MASK) == 0)
				break;

			dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_MASK,
				4, 0);

			state = disable_interrupts();
			acquire_spinlock(&dev->ioLock);
			fthd_isp_write(dev, ISP_IRQ_CLEAR, pending);
			release_spinlock(&dev->ioLock);
			restore_interrupts(state);

			dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_ACK,
				4, FTHD_PCI_CFG_IRQ_ENABLE_BIT);

			for (uint32 i = 0; i < dev->numChannels; i++) {
				FthdChannel* chan = dev->channels[i];
				if (chan == NULL || chan->source > 3)
					continue;
				if (((0x10u << chan->source) & pending) == 0)
					continue;
				fthd_dispatch_channel(dev, chan);
			}
		}

		if (iterations >= 500) {
			FTHD_ERROR("IRQ stuck, leaving interrupts masked\n");
		} else if (!dev->stopWorker && atomic_get(&dev->irqEnabled) != 0) {
			dev->pci->write_pci_config(dev->pciDevice, FTHD_PCI_CFG_IRQ_MASK,
				4, FTHD_PCI_CFG_IRQ_ENABLE_BIT);
		}
	}

	return 0;
}


static status_t
fthd_isp_cmd(FthdDevice* dev, uint16 opcode, void* payload, uint32 reqLen,
	uint32* respLen)
{
	MutexLocker cmdLocker(dev->cmdLock);

	uint32 maxPayload = reqLen;
	if (respLen != NULL && *respLen > maxPayload)
		maxPayload = *respLen;
	uint32 allocLen = maxPayload + sizeof(fthd_isp_cmd_hdr);

	uint32 reqOffset = 0;
	{
		MutexLocker allocLocker(dev->allocLock);
		if (!dev->memAlloc.Alloc(allocLen, &reqOffset))
			return B_NO_MEMORY;
	}

	fthd_isp_cmd_hdr hdr;
	hdr.reserved = 0;
	hdr.opcode = opcode;
	hdr.status = 0;

	fthd_mem_copy_to(dev, reqOffset, &hdr, sizeof(hdr));
	if (reqLen > 0 && payload != NULL) {
		fthd_mem_copy_to(dev, reqOffset + sizeof(hdr), payload, reqLen);
	}

	uint32 entry = 0;
	uint32 wireRespLen = (respLen != NULL ? *respLen : 0) + sizeof(hdr);
	status_t status = fthd_ring_send(dev, dev->chanIo, reqOffset,
		reqLen + sizeof(hdr), wireRespLen, &entry);
	if (status != B_OK) {
		MutexLocker allocLocker(dev->allocLock);
		dev->memAlloc.Free(reqOffset);
		return status;
	}

	if (opcode == CISP_CMD_POWER_DOWN) {
		/* Leave reqOffset quarantined until ISP reset/uninit. */
		return B_OK;
	}

	status = fthd_ring_wait(dev, dev->chanIo, entry, 2000000);
	if (status != B_OK) {
		if (respLen != NULL)
			*respLen = 0;
		/* Firmware still owns the ring entry and may write a late response;
		 * keep reqOffset quarantined in memAlloc until ISP reset. */
		FTHD_ERROR("command 0x%04x timed out; quarantining S2 buffer 0x%"
			B_PRIx32 "\n", opcode, reqOffset);
		return status;
	}

	fthd_mem_copy_from(dev, &hdr, reqOffset, sizeof(hdr));
	uint32 addrFlags = fthd_mem_read(dev, entry + FTHD_RING_OFF_ADDR_FLAGS);
	if (respLen != NULL && *respLen > 0 && payload != NULL) {
		uint32 respAddr = addrFlags & ~3u;
		if (respAddr <= 0xffffffffu - (uint32)sizeof(hdr)) {
			uint32 respOff = respAddr + (uint32)sizeof(hdr);
			if (fthd_mem_range_valid(dev, respOff, *respLen))
				fthd_mem_copy_from(dev, payload, respOff, *respLen);
		}
	}

	{
		MutexLocker allocLocker(dev->allocLock);
		dev->memAlloc.Free(reqOffset);
	}

	return (hdr.status == 0) ? B_OK : B_IO_ERROR;
}


static status_t
fthd_cmd_ch_only(FthdDevice* dev, uint16 opcode, uint32 channel)
{
	fthd_cmd_u32 cmd;
	cmd.value = channel;
	uint32 len = sizeof(cmd);
	return fthd_isp_cmd(dev, opcode, &cmd, sizeof(cmd), &len);
}


static status_t
fthd_cmd_ch_u32(FthdDevice* dev, uint16 opcode, uint32 channel, uint32 value)
{
	struct fthd_cmd_ch_u32 cmd;
	cmd.channel = channel;
	cmd.value = value;
	uint32 len = sizeof(cmd);
	return fthd_isp_cmd(dev, opcode, &cmd, sizeof(cmd), &len);
}


static status_t
fthd_cmd_ch_u16(FthdDevice* dev, uint16 opcode, uint32 channel, uint16 value)
{
	struct fthd_cmd_ch_u16 cmd;
	cmd.channel = channel;
	cmd.value = value;
	cmd.reserved = 0;
	uint32 len = sizeof(cmd);
	return fthd_isp_cmd(dev, opcode, &cmd, sizeof(cmd), &len);
}


static FthdChannel*
fthd_find_channel(FthdDevice* dev, const char* name)
{
	for (uint32 i = 0; i < dev->numChannels; i++) {
		if (dev->channels[i] != NULL
			&& strcasecmp(dev->channels[i]->name, name) == 0) {
			return dev->channels[i];
		}
	}
	return NULL;
}


static void
fthd_free_channels(FthdDevice* dev)
{
	for (uint32 i = 0; i < dev->numChannels; i++) {
		if (dev->channels[i] != NULL) {
			if (dev->channels[i]->readySem >= 0)
				delete_sem(dev->channels[i]->readySem);
			free(dev->channels[i]);
			dev->channels[i] = NULL;
		}
	}
	dev->numChannels = 0;
	dev->chanTerminal = NULL;
	dev->chanDebug = NULL;
	dev->chanSharedMalloc = NULL;
	dev->chanIo = NULL;
	dev->chanBufH2T = NULL;
	dev->chanBufT2H = NULL;
	dev->chanIoT2H = NULL;
}


static status_t
fthd_parse_channels(FthdDevice* dev, uint32 tableOffset, uint32 numChannels)
{
	if (numChannels == 0 || numChannels > FTHD_MAX_CHANNELS)
		return B_BAD_DATA;

	dev->numChannels = numChannels;
	for (uint32 i = 0; i < numChannels; i++) {
		uint32 delta = i * 256u;
		if (tableOffset > 0xffffffffu - delta) {
			fthd_free_channels(dev);
			return B_BAD_DATA;
		}
		uint32 descOff = tableOffset + delta;
		if (!fthd_mem_range_valid(dev, descOff, sizeof(fthd_isp_chan_desc))) {
			fthd_free_channels(dev);
			return B_BAD_DATA;
		}
		fthd_isp_chan_desc desc;
		fthd_mem_copy_from(dev, &desc, descOff, sizeof(desc));

		if (!fthd_channel_ring_valid(dev->s2MemSize, desc.offset, desc.size)) {
			FTHD_ERROR("channel %" B_PRIu32 " has out-of-range ring "
				"(offset=0x%" B_PRIx32 ", size=%" B_PRIu32 ")\n",
				i, desc.offset, desc.size);
			fthd_free_channels(dev);
			return B_BAD_DATA;
		}

		FthdChannel* chan = (FthdChannel*)calloc(1, sizeof(FthdChannel));
		if (chan == NULL) {
			fthd_free_channels(dev);
			return B_NO_MEMORY;
		}
		strlcpy(chan->name, desc.name, sizeof(chan->name));
		chan->type = desc.type;
		chan->source = desc.source;
		chan->size = desc.size;
		chan->offset = desc.offset;
		B_INITIALIZE_SPINLOCK(&chan->lock);
		chan->readySem = create_sem(0, chan->name);
		if (chan->readySem < 0) {
			free(chan);
			fthd_free_channels(dev);
			return B_NO_MEMORY;
		}
		dev->channels[i] = chan;
	}

	dev->chanTerminal = fthd_find_channel(dev, "TERMINAL");
	dev->chanDebug = fthd_find_channel(dev, "DEBUG");
	dev->chanSharedMalloc = fthd_find_channel(dev, "SHAREDMALLOC");
	dev->chanIo = fthd_find_channel(dev, "IO");
	dev->chanBufH2T = fthd_find_channel(dev, "BUF_H2T");
	dev->chanBufT2H = fthd_find_channel(dev, "BUF_T2H");
	dev->chanIoT2H = fthd_find_channel(dev, "IO_T2H");

	if (dev->chanTerminal == NULL || dev->chanDebug == NULL
		|| dev->chanSharedMalloc == NULL || dev->chanIo == NULL
		|| dev->chanBufH2T == NULL || dev->chanBufT2H == NULL
		|| dev->chanIoT2H == NULL) {
		FTHD_ERROR("missing required ISP IPC channels\n");
		fthd_free_channels(dev);
		return B_IO_ERROR;
	}

	return B_OK;
}


static status_t
fthd_isp_boot_stage2(FthdDevice* dev)
{
	int retries;
	for (retries = 0; retries < 1000; retries++) {
		if ((fthd_isp_read(dev, ISP_IRQ_STATUS) & ISP_IRQ_PENDING_MASK) != 0)
			break;
		snooze(10000);
	}
	if (retries >= 1000) {
		FTHD_ERROR("ISP firmware wake timeout\n");
		return B_TIMED_OUT;
	}

	fthd_isp_write(dev, ISP_IRQ_CLEAR, 0xffffffffu);

	uint32 numChannels = fthd_isp_read(dev, ISP_FW_CHAN_CTRL);
	uint32 rawQueueSize = fthd_isp_read(dev, ISP_FW_QUEUE_CTRL);
	if (rawQueueSize == 0xffffffffu) {
		FTHD_ERROR("ISP firmware reported invalid queue size\n");
		return B_BAD_DATA;
	}
	uint32 queueSize = rawQueueSize + 1;
	uint32 heapSize = fthd_isp_read(dev, ISP_FW_HEAP_SIZE);

	FTHD_TRACE("ISP woke: %" B_PRIu32 " channels, queue %" B_PRIu32
		" bytes, heap %" B_PRIu32 " bytes\n",
		numChannels, queueSize, heapSize);

	if (numChannels == 0 || numChannels > FTHD_MAX_CHANNELS)
		return B_IO_ERROR;

	{
		MutexLocker allocLocker(dev->allocLock);
		if (!dev->memAlloc.Alloc(queueSize, &dev->fwQueueOffset))
			return B_NO_MEMORY;
	}

	if (heapSize == 0) {
		FTHD_ERROR("ISP firmware reported zero heap size\n");
		return B_IO_ERROR;
	}

	if (heapSize < B_PAGE_SIZE)
		heapSize = B_PAGE_SIZE;
	if (heapSize > FTHD_FW_MAX_HEAP_SIZE) {
		FTHD_ERROR("ISP heap request too large: %" B_PRIu32 "\n", heapSize);
		return B_NO_MEMORY;
	}

	{
		MutexLocker allocLocker(dev->allocLock);
		if (!dev->memAlloc.Alloc(heapSize, &dev->fwHeapOffset)
			|| !dev->memAlloc.Alloc(sizeof(fthd_isp_fw_args),
				&dev->fwArgsOffset)) {
			return B_NO_MEMORY;
		}
	}

	fthd_isp_write(dev, ISP_FW_CHAN_CTRL, 0);
	fthd_isp_write(dev, ISP_FW_QUEUE_CTRL, dev->fwQueueOffset);
	fthd_isp_write(dev, ISP_FW_SIZE, FTHD_S2_FW_REGION_SIZE);
	fthd_isp_write(dev, ISP_FW_HEAP_SIZE, 0x10000000u - FTHD_S2_FW_REGION_SIZE);
	fthd_isp_write(dev, ISP_FW_HEAP_ADDR, dev->fwHeapOffset);
	fthd_isp_write(dev, ISP_FW_HEAP_SIZE2, heapSize);

	fthd_isp_fw_args fwArgs;
	fwArgs.version = 2;
	fwArgs.fw_arg = 0;
	fwArgs.full_stats_mode = 0;
	fthd_mem_copy_to(dev, dev->fwArgsOffset, &fwArgs, sizeof(fwArgs));
	fthd_isp_write(dev, ISP_REG_C301C, dev->fwArgsOffset);

	/* Ring doorbell to advance firmware stage 2 */
	fthd_isp_write(dev, ISP_IRQ_DOORBELL, 0x10);

	for (retries = 0; retries < 1000; retries++) {
		if ((fthd_isp_read(dev, ISP_IRQ_STATUS) & ISP_IRQ_PENDING_MASK) != 0)
			break;
		snooze(10000);
	}
	if (retries >= 1000) {
		FTHD_ERROR("ISP stage 2 IRQ timeout\n");
		return B_TIMED_OUT;
	}

	uint32 tableOffset = fthd_isp_read(dev, ISP_FW_CHAN_CTRL);
	status_t status = fthd_parse_channels(dev, tableOffset, numChannels);
	if (status != B_OK)
		return status;

	fthd_ring_init(dev, dev->chanTerminal);
	fthd_ring_init(dev, dev->chanIo);
	fthd_ring_init(dev, dev->chanDebug);
	fthd_ring_init(dev, dev->chanBufH2T);
	fthd_ring_init(dev, dev->chanBufT2H);
	fthd_ring_init(dev, dev->chanSharedMalloc);
	fthd_ring_init(dev, dev->chanIoT2H);

	fthd_isp_write(dev, ISP_FW_HEAP_SIZE, ISP_HANDSHAKE_MAGIC);
	for (retries = 0; retries < 1000; retries++) {
		if (fthd_isp_read(dev, ISP_FW_HEAP_SIZE) == 0)
			break;
		snooze(10000);
	}
	if (retries >= 1000) {
		FTHD_ERROR("ISP magic handshake timeout\n");
		return B_TIMED_OUT;
	}

	return B_OK;
}


status_t
fthd_isp_boot(FthdDevice* dev)
{
	uint8* fwData = NULL;
	size_t fwSize = 0;
	status_t status = fthd_load_file("firmware.bin", &fwData, &fwSize);
	if (status != B_OK) {
		FTHD_ERROR("firmware.bin not found in data/firmware/facetimehd/\n");
		return status;
	}

	if (fwSize > FTHD_S2_FW_REGION_SIZE) {
		FTHD_ERROR("firmware.bin too large (%" B_PRIuSIZE " bytes)\n", fwSize);
		free(fwData);
		return B_BAD_DATA;
	}

	/* Initialize S2 MEM allocator and reserve first 8 MiB at offset 0 for firmware */
	{
		MutexLocker allocLocker(dev->allocLock);
		uint32 memSize = (uint32)dev->s2MemSize;
		if (memSize > 0x08000000u)
			memSize = 0x08000000u;
		dev->memAlloc.Init(memSize, B_PAGE_SIZE);
		if (!dev->memAlloc.Alloc(FTHD_S2_FW_REGION_SIZE, &dev->fwMemOffset)
			|| dev->fwMemOffset != 0) {
			free(fwData);
			return B_NO_MEMORY;
		}
	}

	fthd_mem_copy_to(dev, dev->fwMemOffset, fwData, fwSize);
	free(fwData);

	fthd_acpi_enable_sensor(dev);

	fthd_isp_write(dev, ISP_FW_CHAN_CTRL, 0);
	fthd_isp_write(dev, ISP_FW_QUEUE_CTRL, 0);
	fthd_isp_write(dev, ISP_FW_SIZE, 0);
	fthd_isp_write(dev, ISP_FW_HEAP_SIZE, 0);
	fthd_isp_write(dev, ISP_FW_HEAP_ADDR, 0);
	fthd_isp_write(dev, ISP_FW_HEAP_SIZE2, 0);
	fthd_isp_write(dev, ISP_REG_C3018, 0);
	fthd_isp_write(dev, ISP_REG_C301C, 0);
	fthd_isp_write(dev, ISP_IRQ_CLEAR, 0xffffffffu);

	for (uint32 off = ISP_FW_CHAN_START; off <= ISP_FW_CHAN_END; off += 8) {
		fthd_isp_write(dev, off, 0xffffffffu);
		fthd_isp_write(dev, off + 4, 0);
	}

	/* Release ISP core from reset */
	fthd_isp_write(dev, ISP_REG_40008, 0x80000000u);
	fthd_isp_write(dev, ISP_REG_40004, 0x1);

	status = fthd_isp_boot_stage2(dev);
	if (status != B_OK) {
		fthd_isp_uninit(dev);
		return status;
	}

	FTHD_TRACE("ISP firmware booted successfully\n");
	return B_OK;
}


static status_t
fthd_load_calibration_setfile(FthdDevice* dev)
{
	const char* filename = fthd_select_calibration_file(dev->sensorId0,
		dev->sensorId1, fthd_is_macbook_air());
	if (filename == NULL) {
		FTHD_TRACE("no calibration set file for sensor %04x/%04x\n",
			dev->sensorId0, dev->sensorId1);
		return B_OK;
	}

	uint8* data = NULL;
	size_t size = 0;
	status_t status = fthd_load_file(filename, &data, &size);
	if (status != B_OK) {
		FTHD_TRACE("calibration file %s not found, continuing without it\n",
			filename);
		return B_OK;
	}

	uint32 offset = 0;
	{
		MutexLocker allocLocker(dev->allocLock);
		if (!dev->memAlloc.Alloc((uint32)size, &offset)) {
			free(data);
			return B_NO_MEMORY;
		}
	}

	fthd_mem_copy_to(dev, offset, data, size);
	free(data);

	dev->setFileOffset = offset;
	dev->hasSetFile = true;

	fthd_cmd_set_file cmd;
	cmd.reserved = 0;
	cmd.addr = offset;
	cmd.length = (uint32)size;
	status = fthd_isp_cmd(dev, CISP_CMD_CH_SET_FILE_LOAD, &cmd, sizeof(cmd),
		NULL);
	if (status != B_OK) {
		FTHD_TRACE("set file %s load command failed (%s), continuing\n",
			filename, strerror(status));
	} else {
		FTHD_TRACE("applied calibration set file %s\n", filename);
	}
	return B_OK;
}


static status_t
fthd_query_sensor_resolution(FthdDevice* dev)
{
	fthd_cmd_ch_cam_config cmd;
	status_t status = B_OK;

	for (uint32 i = 0; i < dev->sensorCount; i++) {
		memset(&cmd, 0, sizeof(cmd));
		cmd.channel = i;
		uint32 len = sizeof(cmd);
		status = fthd_isp_cmd(dev, CISP_CMD_CH_CAMERA_CONFIG_GET, &cmd,
			sizeof(cmd), &len);
		if (status != B_OK)
			break;

		if (i == 0) {
			uint32 w = (uint32)cmd.data[0] | ((uint32)cmd.data[1] << 8);
			uint32 h = (uint32)cmd.data[2] | ((uint32)cmd.data[3] << 8);
			if (w > 0 && h > 0) {
				dev->sensorWidth = w;
				dev->sensorHeight = h;
				FTHD_TRACE("detected sensor native resolution %" B_PRIu32
					"x%" B_PRIu32 "\n", w, h);
			}
		}
	}
	return status;
}


status_t
fthd_isp_firmware_start(FthdDevice* dev)
{
	status_t status = fthd_isp_cmd(dev, CISP_CMD_START, NULL, 0, NULL);
	if (status != B_OK)
		return status;

	fthd_cmd_u32 printCmd;
	printCmd.value = 1;
	status = fthd_isp_cmd(dev, CISP_CMD_PRINT_ENABLE, &printCmd,
		sizeof(printCmd), NULL);
	if (status != B_OK)
		return status;

	fthd_cmd_cam_config cfgCmd;
	memset(&cfgCmd, 0, sizeof(cfgCmd));
	uint32 cfgLen = sizeof(cfgCmd);
	status = fthd_isp_cmd(dev, CISP_CMD_CONFIG_GET, &cfgCmd, sizeof(cfgCmd),
		&cfgLen);
	if (status != B_OK)
		return status;

	fthd_cmd_ch_info chInfo;
	memset(&chInfo, 0, sizeof(chInfo));
	uint32 chInfoLen = sizeof(chInfo);
	status = fthd_isp_cmd(dev, CISP_CMD_CH_INFO_GET, &chInfo, sizeof(chInfo),
		&chInfoLen);
	if (status != B_OK)
		return status;

	dev->sensorId0 = chInfo.sensor_id0;
	dev->sensorId1 = chInfo.sensor_id1;
	dev->sensorCount = chInfo.sensor_count;
	FTHD_TRACE("sensor ID %04x:%04x (count %" B_PRIu32 ")\n",
		dev->sensorId0, dev->sensorId1, dev->sensorCount);

	fthd_query_sensor_resolution(dev);
	fthd_load_calibration_setfile(dev);

	/* Clamp default format to detected sensor limits */
	if (dev->sensorWidth > 0 && dev->sensorHeight > 0) {
		dev->activeWidth = dev->sensorWidth;
		dev->activeHeight = dev->sensorHeight;
	}
	fthd_clamp_format(dev->sensorWidth, dev->sensorHeight,
		&dev->activeWidth, &dev->activeHeight,
		&dev->bytesPerLine, &dev->frameSize);

	return B_OK;
}


status_t
fthd_isp_set_control(FthdDevice* dev, uint32 id, int32 value)
{
	switch (id) {
		case FACETIMEHD_CTRL_BRIGHTNESS:
			dev->brightness = fthd_clamp_control_value(value);
			return dev->fwLoaded ? fthd_cmd_ch_u32(dev,
				CISP_CMD_CH_SCALER_BRIGHTNESS_SET, 0,
				(uint32)dev->brightness) : B_OK;

		case FACETIMEHD_CTRL_CONTRAST:
			dev->contrast = fthd_clamp_control_value(value);
			return dev->fwLoaded ? fthd_cmd_ch_u32(dev,
				CISP_CMD_CH_SCALER_CONTRAST_SET, 0,
				(uint32)dev->contrast) : B_OK;

		case FACETIMEHD_CTRL_SATURATION:
			dev->saturation = fthd_clamp_control_value(value);
			return dev->fwLoaded ? fthd_cmd_ch_u32(dev,
				CISP_CMD_CH_SCALER_SATURATION_SET, 0,
				(uint32)dev->saturation) : B_OK;

		case FACETIMEHD_CTRL_HUE:
			dev->hue = fthd_clamp_control_value(value);
			return dev->fwLoaded ? fthd_cmd_ch_u32(dev,
				CISP_CMD_CH_SCALER_HUE_SET, 0, (uint32)dev->hue) : B_OK;

		case FACETIMEHD_CTRL_AUTO_WHITE_BALANCE:
			dev->autoWhiteBalance = value ? 1 : 0;
			return dev->fwLoaded ? fthd_cmd_ch_only(dev,
				dev->autoWhiteBalance ? CISP_CMD_CH_AWB_START
					: CISP_CMD_CH_AWB_STOP, 0) : B_OK;

		case FACETIMEHD_CTRL_EXPOSURE_AUTO_PRIORITY:
			dev->exposureAutoPriority = value ? 1 : 0;
			return dev->fwLoaded ? fthd_cmd_ch_u16(dev,
				CISP_CMD_CH_AE_FRAME_RATE_MIN_SET, 0,
				(uint16)fthd_ae_min_fps(dev->frameRateQ8,
					dev->exposureAutoPriority != 0)) : B_OK;

		default:
			return B_BAD_VALUE;
	}
}


status_t
fthd_isp_apply_controls(FthdDevice* dev)
{
	fthd_isp_set_control(dev, FACETIMEHD_CTRL_BRIGHTNESS, dev->brightness);
	fthd_isp_set_control(dev, FACETIMEHD_CTRL_CONTRAST, dev->contrast);
	fthd_isp_set_control(dev, FACETIMEHD_CTRL_SATURATION, dev->saturation);
	fthd_isp_set_control(dev, FACETIMEHD_CTRL_HUE, dev->hue);
	fthd_isp_set_control(dev, FACETIMEHD_CTRL_AUTO_WHITE_BALANCE,
		dev->autoWhiteBalance);
	return B_OK;
}


status_t
fthd_isp_start_channel(FthdDevice* dev)
{
	status_t status = fthd_query_sensor_resolution(dev);
	if (status != B_OK)
		return status;

	status = fthd_cmd_ch_u32(dev, CISP_CMD_CH_CAMERA_CONFIG_SELECT, 0, 0);
	if (status != B_OK)
		return status;

	uint32 cropX, cropY, cropW, cropH;
	fthd_compute_crop(dev->sensorWidth, dev->sensorHeight,
		dev->activeWidth, dev->activeHeight, &cropX, &cropY, &cropW, &cropH);

	fthd_cmd_ch_crop cropCmd;
	cropCmd.channel = 0;
	cropCmd.x = cropX;
	cropCmd.y = cropY;
	cropCmd.width = cropW;
	cropCmd.height = cropH;
	uint32 len = sizeof(cropCmd);
	status = fthd_isp_cmd(dev, CISP_CMD_CH_CROP_SET, &cropCmd, sizeof(cropCmd),
		&len);
	if (status != B_OK)
		return status;

	fthd_cmd_ch_output_config outCmd;
	memset(&outCmd, 0, sizeof(outCmd));
	outCmd.channel = 0;
	outCmd.width = dev->activeWidth;
	outCmd.height = dev->activeHeight;
	outCmd.pixel_format = FACETIMEHD_PIX_FMT_YUYV;
	outCmd.stride = dev->activeWidth * 2;
	outCmd.width_dup = dev->activeWidth;
	outCmd.flags = 0x7ff;
	len = sizeof(outCmd);
	status = fthd_isp_cmd(dev, CISP_CMD_CH_OUTPUT_CONFIG_SET, &outCmd,
		sizeof(outCmd), &len);
	if (status != B_OK)
		return status;

	status = fthd_cmd_ch_u32(dev, CISP_CMD_CH_BUFFER_RECYCLE_MODE_SET, 0, 1);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_CH_BUFFER_RECYCLE_START, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_u32(dev, CISP_CMD_APPLE_CH_AE_METERING_MODE_SET, 0, 3);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_CH_DRC_START, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_TONE_CURVE_ADAPT_START, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_u16(dev, CISP_CMD_CH_AE_SPEED_SET, 0, 60);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_u16(dev, CISP_CMD_CH_AE_STABILITY_SET, 0, 75);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_u16(dev, CISP_CMD_CH_AE_STABILITY_TO_STABLE_SET, 0, 8);
	if (status != B_OK)
		return status;

	fthd_cmd_ch_sif_format sifCmd;
	memset(&sifCmd, 0, sizeof(sifCmd));
	sifCmd.channel = 0;
	sifCmd.param1 = 1;
	sifCmd.param2 = 1;
	len = sizeof(sifCmd);
	status = fthd_isp_cmd(dev, CISP_CMD_CH_SIF_PIXEL_FORMAT_SET, &sifCmd,
		sizeof(sifCmd), &len);
	if (status != B_OK)
		return status;

	fthd_cmd_ch_err_handle errCmd;
	errCmd.channel = 0;
	errCmd.param1 = 2;
	errCmd.param2 = 1;
	len = sizeof(errCmd);
	status = fthd_isp_cmd(dev, CISP_CMD_CH_CAMERA_ERR_HANDLE_CONFIG, &errCmd,
		sizeof(errCmd), &len);
	if (status != B_OK)
		return status;

	status = fthd_cmd_ch_only(dev, CISP_CMD_CH_FACE_DETECTION_ENABLE, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_CH_FACE_DETECTION_START, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_u16(dev, CISP_CMD_CH_AE_FRAME_RATE_MAX_SET, 0,
		(uint16)dev->frameRateQ8);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_u16(dev, CISP_CMD_CH_AE_FRAME_RATE_MIN_SET, 0,
		(uint16)fthd_ae_min_fps(dev->frameRateQ8,
			dev->exposureAutoPriority != 0));
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_TEMPORAL_FILTER_START, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_MOTION_HISTORY_START, 0);
	if (status != B_OK)
		return status;
	status = fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_TEMPORAL_FILTER_ENABLE, 0);
	if (status != B_OK)
		return status;

	fthd_cmd_ch_streaming_mode streamMode;
	streamMode.channel = 0;
	streamMode.mode = 0;
	streamMode.reserved = 0;
	len = sizeof(streamMode);
	status = fthd_isp_cmd(dev, CISP_CMD_APPLE_CH_STREAMING_MODE_SET,
		&streamMode, sizeof(streamMode), &len);
	if (status != B_OK)
		return status;

	status = fthd_cmd_ch_only(dev, CISP_CMD_CH_START, 0);
	if (status != B_OK)
		return status;

	snooze(200000);
	fthd_isp_apply_controls(dev);
	return B_OK;
}


status_t
fthd_isp_stop_channel(FthdDevice* dev)
{
	status_t status = fthd_cmd_ch_only(dev, CISP_CMD_CH_STOP, 0);
	if (status != B_OK)
		return status;
	fthd_cmd_ch_only(dev, CISP_CMD_CH_BUFFER_RETURN, 0);
	fthd_cmd_ch_only(dev, CISP_CMD_CH_FACE_DETECTION_STOP, 0);
	fthd_cmd_ch_only(dev, CISP_CMD_CH_FACE_DETECTION_DISABLE, 0);
	fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_TEMPORAL_FILTER_DISABLE, 0);
	fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_MOTION_HISTORY_STOP, 0);
	return fthd_cmd_ch_only(dev, CISP_CMD_APPLE_CH_TEMPORAL_FILTER_STOP, 0);
}


void
fthd_isp_powerdown(FthdDevice* dev)
{
	if (!dev->fwLoaded)
		return;

	fthd_isp_cmd(dev, CISP_CMD_STOP, NULL, 0, NULL);
	fthd_isp_write(dev, ISP_FW_CHAN_CTRL, ISP_POWERDOWN_MARKER);
	fthd_isp_cmd(dev, CISP_CMD_POWER_DOWN, NULL, 0, NULL);

	for (int i = 0; i < 100; i++) {
		if (fthd_isp_read(dev, ISP_FW_CHAN_CTRL) == ISP_HANDSHAKE_MAGIC)
			break;
		snooze(10000);
	}
}


void
fthd_isp_uninit(FthdDevice* dev)
{
	fthd_isp_write(dev, ISP_REG_40004, 0);
	fthd_isp_write(dev, ISP_IRQ_ENABLE, 0);
	fthd_isp_write(dev, 0xc0008, 0xffffffffu);
	fthd_isp_write(dev, 0xc000c, 0xffffffffu);
	fthd_isp_write(dev, 0xc0010, 0xffffffffu);
	fthd_isp_write(dev, 0xc1004, 0);
	fthd_isp_write(dev, 0xc100c, 0xffffffffu);
	fthd_isp_write(dev, 0xc1014, 0xffffffffu);
	fthd_isp_write(dev, 0xc101c, 0xffffffffu);
	fthd_isp_write(dev, 0xc1024, 0xffffffffu);
	snooze(1000);

	for (uint32 off = 0xc0000; off <= 0xc0024; off += 4)
		fthd_isp_write(dev, off, 0);

	fthd_isp_write(dev, ISP_IRQ_CLEAR, 0xffffffffu);
	fthd_free_channels(dev);
	dev->hasSetFile = false;
	dev->fwLoaded = false;
}
