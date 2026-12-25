/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


/*!	A block device that keeps what is written to it compressed in RAM, for
	swapping to: /dev/disk/virtual/zram/0/raw.

	Every 4 KiB page is stored on its own: pages of one repeated 32-bit value
	(mostly zeros) as just that value, others LZ4 compressed in kernel heap
	memory. A page that doesn't compress to three quarters of its size is
	refused (B_SWAP_PAGE_REFUSED): storing it would cost as much memory as it
	frees, so it had better stay where it is. Reading a page that was never
	written, or was discarded, gives zeros.

	Storing a page never waits for memory: when there is none, the write
	fails and the page stays where it was. The heap memory is reserved like
	any kernel memory, so the system's free memory goes down by what the
	stored pages really take.

	The size is set with "size <MiB>" in the "zram" driver settings file;
	by default it is a quarter of the RAM, at most 4 GiB. Once the swap
	code uses the device, nobody else may open it for writing.
*/


#include <fcntl.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>

#include <device_manager.h>
#include <driver_settings.h>
#include <Drivers.h>
#include <KernelExport.h>

#include <AutoDeleter.h>
#include <heap.h>
#include <lock.h>
#include <smp.h>
#include <thread.h>
#include <util/AutoLock.h>
#include <util/fs_trim_support.h>
#include <vm/vm.h>
#include <vm/swap_discard.h>
#include <vm/vm_page.h>

#include "dma_resources.h"
#include "io_requests.h"
#include "IORequest.h"

#include <drivers/zram.h>

#include <util/Lz4.h>


//#define TRACE_ZRAM
#ifdef TRACE_ZRAM
#	define TRACE(x...)	dprintf("zram: " x)
#else
#	define TRACE(x...)	do {} while (false)
#endif


static const char* const kDriverModuleName
	= "drivers/disk/virtual/zram/driver_v1";
static const char* const kRawDeviceModuleName
	= "drivers/disk/virtual/zram/raw/device_v1";
static const char* const kDeviceName = "disk/virtual/zram/0/raw";
	// ZRAM_DEVICE_PATH without "/dev/"

// What isn't compressible can't be stored, yet the device counts as swap
// in full: keep it small enough that this over-promise is bearable.
static const off_t kMaxDefaultSize = 4LL * 1024 * 1024 * 1024;
#ifdef B_HAIKU_32_BIT
// The pages live in the kernel heap, and B_GET_DEVICE_SIZE is a size_t.
static const off_t kMaxSize = 512LL * 1024 * 1024;
#else
static const off_t kMaxSize = 64LL * 1024 * 1024 * 1024;
#endif

// Pages that don't compress below this are refused.
static const size_t kMaxCompressedSize = B_PAGE_SIZE * 3 / 4;

static const uint32 kDMAResourceBufferCount = 16;
static const uint32 kDMAResourceBounceBufferCount = 16;


static device_manager_info* sDeviceManager;


// A stored page: NULL data with a fill value, or compressed data.
struct zram_page {
	void*	data;
	uint16	size;
	bool	stored;
	uint32	fill;
};


// What one compression needs, so that storing a page allocates nothing
// but the result. One per CPU; the lock is for a thread that gets
// preempted while using it.
struct zram_buffers {
	mutex	lock;
	uint8	page[B_PAGE_SIZE];
	uint8	compressed[kMaxCompressedSize];
	uint8	work[LZ4_WORK_MEMORY_SIZE];
};


class ZramDevice {
public:
								ZramDevice(device_node* node);
								~ZramDevice();

			status_t			Init(off_t size);
			off_t				Size() const { return fSize; }
			device_node*		Node() const { return fNode; }
			bool				IsSwap() const { return fIsSwap; }
			void				SetIsSwap() { fIsSwap = true; }

			status_t			DoIO(IORequest* request);
			status_t			Trim(fs_trim_data* trimData);
			void				Discard(off_t offset, off_t length);
	static	void				DiscardHook(void* cookie, off_t offset,
									off_t length);
			void				Dump() const;
			void				GetInfo(zram_info& info);

private:
			status_t			_DoIO(IOOperation* operation);
			status_t			_WritePage(page_num_t index,
									const generic_io_vec*& vecs,
									generic_size_t& vecOffset);
			status_t			_ReadPage(page_num_t index,
									const generic_io_vec*& vecs,
									generic_size_t& vecOffset);
			void				_FreePage(zram_page& page);

	static	status_t			_CopyVecs(uint8* buffer,
									const generic_io_vec*& vecs,
									generic_size_t& vecOffset, bool toBuffer);

private:
			device_node*		fNode;
			off_t				fSize;
			page_num_t			fPageCount;
			zram_page*			fPages;
			area_id				fPagesArea;
			mutex				fLock;
				// guards fPages and the counters
			zram_buffers*		fBuffers;
			area_id				fBuffersArea;
			int32				fBufferCount;
			DMAResource*		fDMAResource;
			sem_id				fDMABuffersSem;
				// one count for each DMA buffer

			// what is stored, for Dump()
			page_num_t			fFilledPages;
			page_num_t			fCompressedPages;
			uint64				fStoredBytes;
			uint64				fFailedWrites;
			uint64				fRefusedWrites;
			bool				fIsSwap;
};


static ZramDevice* sDevice;


ZramDevice::ZramDevice(device_node* node)
	:
	fNode(node),
	fSize(0),
	fPageCount(0),
	fPages(NULL),
	fPagesArea(-1),
	fBuffers(NULL),
	fBuffersArea(-1),
	fBufferCount(0),
	fDMAResource(NULL),
	fDMABuffersSem(-1),
	fFilledPages(0),
	fCompressedPages(0),
	fStoredBytes(0),
	fFailedWrites(0),
	fRefusedWrites(0),
	fIsSwap(false)
{
	mutex_init(&fLock, "zram pages");
}


ZramDevice::~ZramDevice()
{
	if (fPages != NULL) {
		for (page_num_t i = 0; i < fPageCount; i++)
			_FreePage(fPages[i]);
	}
	if (fBuffers != NULL) {
		for (int32 i = 0; i < fBufferCount; i++)
			mutex_destroy(&fBuffers[i].lock);
	}
	delete_area(fPagesArea);
	delete_area(fBuffersArea);
	delete fDMAResource;
	if (fDMABuffersSem >= 0)
		delete_sem(fDMABuffersSem);
	mutex_destroy(&fLock);
}


status_t
ZramDevice::Init(off_t size)
{
	fPageCount = size / B_PAGE_SIZE;
	fSize = (off_t)fPageCount * B_PAGE_SIZE;
	if (fPageCount == 0)
		return B_BAD_VALUE;

	// The page table: 16 bytes for every page, 4 MiB for 1 GiB.
	size_t tableSize = ROUNDUP(fPageCount * sizeof(zram_page), B_PAGE_SIZE);
	fPagesArea = create_area("zram page table", (void**)&fPages,
		B_ANY_KERNEL_ADDRESS, tableSize, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fPagesArea < 0)
		return fPagesArea;
	memset(fPages, 0, tableSize);

	fBufferCount = smp_get_num_cpus();
	size_t buffersSize = ROUNDUP(fBufferCount * sizeof(zram_buffers),
		B_PAGE_SIZE);
	fBuffersArea = create_area("zram buffers", (void**)&fBuffers,
		B_ANY_KERNEL_ADDRESS, buffersSize, B_FULL_LOCK,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA);
	if (fBuffersArea < 0)
		return fBuffersArea;
	for (int32 i = 0; i < fBufferCount; i++)
		mutex_init(&fBuffers[i].lock, "zram buffers");

	fDMABuffersSem = create_sem(kDMAResourceBufferCount, "zram buffers");
	if (fDMABuffersSem < 0)
		return fDMABuffersSem;

	dma_restrictions restrictions;
	memset(&restrictions, 0, sizeof(restrictions));
	fDMAResource = new(std::nothrow) DMAResource;
	if (fDMAResource == NULL)
		return B_NO_MEMORY;
	return fDMAResource->Init(restrictions, B_PAGE_SIZE,
		kDMAResourceBufferCount, kDMAResourceBounceBufferCount);
}


status_t
ZramDevice::DoIO(IORequest* request)
{
	// Lock the caller's buffer before taking a count, as nvme_disk does:
	// locking it can page it in, and if it was swapped out to this device,
	// that page-in needs a count too. Requests holding every count while
	// they wait for their own buffers would never finish.
	IOBuffer* buffer = request->Buffer();
	if (!buffer->IsMemoryLocked() && buffer->IsVirtual()) {
		status_t status = buffer->LockMemory(request->TeamID(),
			request->IsWrite());
		if (status != B_OK) {
			request->SetStatusAndNotify(status);
			return status;
		}
	}

	// A request holds one DMA buffer at a time, and only while it has one of
	// the semaphore's counts, so TranslateNext() always finds one free. Too
	// many requests at once wait here instead of failing, which for a
	// swap-in would fail the page fault. With the buffer locked, this waits
	// for other I/O to finish, never for memory.
	status_t status = acquire_sem(fDMABuffersSem);
	if (status != B_OK) {
		request->SetStatusAndNotify(status);
		return status;
	}

	// The request must be finished on every error: the page writer waits
	// for it. Refusing a page is an ordinary error here.
	while (!request->IsFinished() || request->RemainingBytes() > 0) {
		// On the stack: storing a page allocates nothing but the result.
		IOOperation operation;
		status = fDMAResource->TranslateNext(request, &operation,
			B_PAGE_SIZE * 16);
		if (status != B_OK)
			break;

		status = _DoIO(&operation);
		while (status == B_OK && !operation.Finish()) {
			operation.SetStatus(operation.Status(), 0);
			status = _DoIO(&operation);
		}

		// On an error the operation carries it to the request.
		request->OperationFinished(&operation);
		fDMAResource->RecycleBuffer(operation.Buffer());
		if (status != B_OK) {
			release_sem(fDMABuffersSem);
			request->NotifyFinished();
			return status;
		}
	}

	release_sem(fDMABuffersSem);
	if (status != B_OK) {
		request->SetStatusAndNotify(status);
		return status;
	}

	request->NotifyFinished();
	return B_OK;
}


status_t
ZramDevice::Trim(fs_trim_data* trimData)
{
	uint64 trimmed = 0;
	for (uint32 i = 0; i < trimData->range_count; i++) {
		// only whole pages
		uint64 start = ROUNDUP(trimData->ranges[i].offset, B_PAGE_SIZE);
		uint64 end = ROUNDDOWN(
			trimData->ranges[i].offset + trimData->ranges[i].size,
			B_PAGE_SIZE);
		if (end > (uint64)fSize)
			end = fSize;

		MutexLocker locker(fLock);
		for (uint64 offset = start; offset < end; offset += B_PAGE_SIZE) {
			_FreePage(fPages[offset / B_PAGE_SIZE]);
			trimmed += B_PAGE_SIZE;
		}
	}
	trimData->trimmed_size = trimmed;
	return B_OK;
}


void
ZramDevice::GetInfo(zram_info& info)
{
	MutexLocker locker(fLock);
	info.size = fSize;
	info.filled_pages = fFilledPages;
	info.compressed_pages = fCompressedPages;
	info.stored_bytes = fStoredBytes;
	info.refused_writes = fRefusedWrites;
	info.failed_writes = fFailedWrites;
}


/*!	Drops the pages of a freed swap slot range: the swap code's hook (see
	<vm/swap_discard.h>), so it must not wait for memory.
*/
void
ZramDevice::Discard(off_t offset, off_t length)
{
	if (offset < 0 || offset >= fSize)
		return;
	const off_t end = std::min(offset + length, fSize);

	MutexLocker locker(fLock);
	for (off_t position = ROUNDUP(offset, B_PAGE_SIZE); position < end;
			position += B_PAGE_SIZE) {
		_FreePage(fPages[position / B_PAGE_SIZE]);
	}
}


/*static*/ void
ZramDevice::DiscardHook(void* cookie, off_t offset, off_t length)
{
	((ZramDevice*)cookie)->Discard(offset, length);
}


void
ZramDevice::Dump() const
{
	const uint64 used = (uint64)(fFilledPages + fCompressedPages)
		* B_PAGE_SIZE;
	kprintf("zram: %" B_PRIdOFF " MiB device, %" B_PRIu64 " KiB stored in %"
		B_PRIu64 " KiB\n", fSize / 1024 / 1024, used / 1024,
		fStoredBytes / 1024);
	kprintf("  pages: %" B_PRIuPHYSADDR " filled, %" B_PRIuPHYSADDR
		" compressed; %" B_PRIu64 " refused as incompressible, %" B_PRIu64
		" failed for lack of memory\n", fFilledPages, fCompressedPages,
		fRefusedWrites, fFailedWrites);
}


status_t
ZramDevice::_DoIO(IOOperation* operation)
{
	const off_t offset = operation->Offset();
	const generic_size_t length = operation->Length();
	if (offset % B_PAGE_SIZE != 0 || length % B_PAGE_SIZE != 0
		|| offset < 0 || offset + (off_t)length > fSize) {
		operation->SetStatus(B_BAD_VALUE, 0);
		return B_BAD_VALUE;
	}

	const generic_io_vec* vecs = operation->Vecs();
	generic_size_t vecOffset = 0;
	generic_size_t done = 0;
	status_t status = B_OK;
	while (done < length) {
		const page_num_t index = (offset + done) / B_PAGE_SIZE;
		status = operation->IsWrite()
			? _WritePage(index, vecs, vecOffset)
			: _ReadPage(index, vecs, vecOffset);
		if (status != B_OK)
			break;
		done += B_PAGE_SIZE;
	}

	// what was transferred before a page failed
	operation->SetStatus(status, done);
	return status;
}


status_t
ZramDevice::_WritePage(page_num_t index, const generic_io_vec*& vecs,
	generic_size_t& vecOffset)
{
	zram_buffers& buffers
		= fBuffers[smp_get_current_cpu() % fBufferCount];
	MutexLocker buffersLocker(buffers.lock);

	status_t status = _CopyVecs(buffers.page, vecs, vecOffset, true);
	if (status != B_OK)
		return status;

	zram_page page = {};
	page.stored = true;

	// One value all over: mostly zeros.
	const uint32* words = (const uint32*)buffers.page;
	bool filled = true;
	for (size_t i = 1; i < B_PAGE_SIZE / sizeof(uint32) && filled; i++)
		filled = words[i] == words[0];

	if (filled)
		page.fill = words[0];
	else {
		ssize_t compressedSize = lz4_compress(buffers.page, B_PAGE_SIZE,
			buffers.compressed, sizeof(buffers.compressed), buffers.work);
		if (compressedSize <= 0) {
			MutexLocker locker(fLock);
			fRefusedWrites++;
			return B_SWAP_PAGE_REFUSED;
		}
		page.size = compressedSize;

		// Paging out happens when memory is short: never wait for it, and
		// keep the page where it is if there is none. The reserve may be
		// used, as for any page-out, since storing the page frees a whole
		// one, but half of the system's share is left for the page writer
		// and the kernel: freeing comes after a whole batch is stored.
		page.data = NULL;
		if (vm_available_memory() > VM_MEMORY_RESERVE_SYSTEM / 2
			&& vm_page_num_free_pages() > VM_PAGE_RESERVE_SYSTEM / 2) {
			page.data = malloc_etc(page.size, HEAP_DONT_WAIT_FOR_MEMORY
				| HEAP_DONT_LOCK_KERNEL_SPACE | HEAP_PRIORITY_VIP);
		}
		if (page.data == NULL) {
			MutexLocker locker(fLock);
			fFailedWrites++;
			return B_NO_MEMORY;
		}
		memcpy(page.data, buffers.compressed, page.size);
	}
	buffersLocker.Unlock();

	MutexLocker locker(fLock);
	_FreePage(fPages[index]);
	fPages[index] = page;
	if (page.data == NULL)
		fFilledPages++;
	else
		fCompressedPages++;
	fStoredBytes += page.size;
	return B_OK;
}


status_t
ZramDevice::_ReadPage(page_num_t index, const generic_io_vec*& vecs,
	generic_size_t& vecOffset)
{
	zram_buffers& buffers
		= fBuffers[smp_get_current_cpu() % fBufferCount];
	MutexLocker buffersLocker(buffers.lock);

	{
		// The page can't be freed while we decompress it: the swap code
		// doesn't read and write a slot at once.
		MutexLocker locker(fLock);
		const zram_page& page = fPages[index];
		if (page.data == NULL) {
			uint32* words = (uint32*)buffers.page;
			for (size_t i = 0; i < B_PAGE_SIZE / sizeof(uint32); i++)
				words[i] = page.fill;
		} else if (lz4_decompress(page.data, page.size, buffers.page,
				B_PAGE_SIZE) != B_PAGE_SIZE) {
			dprintf("zram: page %" B_PRIuPHYSADDR " doesn't decompress\n",
				index);
			return B_IO_ERROR;
		}
	}

	return _CopyVecs(buffers.page, vecs, vecOffset, false);
}


void
ZramDevice::_FreePage(zram_page& page)
{
	if (page.data != NULL) {
		fCompressedPages--;
		fStoredBytes -= page.size;
		// Discard() runs with a cache locked.
		free_etc(page.data, HEAP_DONT_LOCK_KERNEL_SPACE);
	} else if (page.stored)
		fFilledPages--;
	page = zram_page();
}


/*!	Copies one page between \a buffer and the (physical) vectors. */
/*static*/ status_t
ZramDevice::_CopyVecs(uint8* buffer, const generic_io_vec*& vecs,
	generic_size_t& vecOffset, bool toBuffer)
{
	size_t length = B_PAGE_SIZE;
	while (length > 0) {
		const generic_size_t toCopy = std::min((generic_size_t)length,
			vecs->length - vecOffset);
		if (toCopy == 0) {
			vecs++;
			vecOffset = 0;
			continue;
		}

		const phys_addr_t address = vecs->base + vecOffset;
		status_t status = toBuffer
			? vm_memcpy_from_physical(buffer, address, toCopy, false)
			: vm_memcpy_to_physical(address, buffer, toCopy, false);
		if (status != B_OK)
			return status;

		buffer += toCopy;
		length -= toCopy;
		vecOffset += toCopy;
	}
	return B_OK;
}


static off_t
configured_size()
{
	off_t size = (off_t)vm_page_num_pages() * B_PAGE_SIZE / 4;
	if (size > kMaxDefaultSize)
		size = kMaxDefaultSize;

	if (void* handle = load_driver_settings("zram")) {
		const char* value = get_driver_parameter(handle, "size", NULL, NULL);
		if (value != NULL) {
			// in MiB; clamped first, so that it can't overflow
			size = std::min((off_t)strtoll(value, NULL, 10),
				kMaxSize / 1024 / 1024)
				* 1024 * 1024;
		}
		unload_driver_settings(handle);
	}
	// More than RAM can't be backed even if everything compressed well,
	// yet would count as swap, and its page table stays in RAM.
	const off_t ram = (off_t)vm_page_num_pages() * B_PAGE_SIZE;
	return std::min(std::min(size, ram), kMaxSize);
}


static int
dump_zram(int /*argc*/, char** /*argv*/)
{
	if (sDevice == NULL)
		kprintf("zram: no device\n");
	else
		sDevice->Dump();
	return 0;
}


//	#pragma mark - driver


/*!	Whether "zram true" is in the virtual_memory settings, where the swap
	code reads it: without it, there is no device to take memory or to show
	up as a disk.
*/
static bool
zram_enabled()
{
	void* settings = load_driver_settings("virtual_memory");
	if (settings == NULL)
		return false;
	const bool enabled = get_driver_boolean_parameter(settings, "zram", false,
		true);
	unload_driver_settings(settings);
	return enabled;
}


static float
zram_supports_device(device_node* parent)
{
	if (!zram_enabled())
		return -1;

	const char* bus = NULL;
	if (sDeviceManager->get_attr_string(parent, B_DEVICE_BUS, &bus, false)
			== B_OK
		&& strcmp(bus, "generic") == 0) {
		return 0.8;
	}
	return -1;
}


static status_t
zram_register_device(device_node* parent)
{
	device_attr attrs[] = {
		{B_DEVICE_PRETTY_NAME, B_STRING_TYPE,
			{.string = "Compressed RAM Disk"}},
		{NULL}
	};
	return sDeviceManager->register_node(parent, kDriverModuleName, attrs,
		NULL, NULL);
}


static status_t
zram_init_driver(device_node* node, void** _cookie)
{
	const off_t size = configured_size();
	if (size <= 0)
		return B_ERROR;

	ZramDevice* device = new(std::nothrow) ZramDevice(node);
	if (device == NULL)
		return B_NO_MEMORY;
	status_t status = device->Init(size);
	if (status != B_OK) {
		delete device;
		return status;
	}

	sDevice = device;
	add_debugger_command("zram", &dump_zram, "Shows what zram stores");
	dprintf("zram: %" B_PRIdOFF " MiB device\n", device->Size() / 1024 / 1024);
	*_cookie = device;
	return B_OK;
}


static void
zram_uninit_driver(void* cookie)
{
	remove_debugger_command("zram", &dump_zram);
	sDevice = NULL;
	delete (ZramDevice*)cookie;
}


static status_t
zram_register_child_devices(void* cookie)
{
	ZramDevice* device = (ZramDevice*)cookie;
	return sDeviceManager->publish_device(device->Node(), kDeviceName,
		kRawDeviceModuleName);
}


//	#pragma mark - device


static status_t
zram_init_device(void* driverCookie, void** _deviceCookie)
{
	*_deviceCookie = driverCookie;
	return B_OK;
}


static void
zram_uninit_device(void* /*deviceCookie*/)
{
}


static status_t
zram_open(void* deviceCookie, const char* /*path*/, int openMode,
	void** _cookie)
{
	// Writing over swapped pages would corrupt other teams' memory.
	ZramDevice* device = (ZramDevice*)deviceCookie;
	if ((openMode & O_RWMASK) != O_RDONLY && device->IsSwap())
		return B_BUSY;

	*_cookie = deviceCookie;
	return B_OK;
}


static status_t
zram_close(void* /*cookie*/)
{
	return B_OK;
}


static status_t
zram_free(void* /*cookie*/)
{
	return B_OK;
}


static status_t
zram_read_write(ZramDevice* device, off_t position, void* buffer,
	size_t* _length, bool write)
{
	size_t length = *_length;
	if (position < 0 || position >= device->Size())
		return B_BAD_VALUE;
	if (position + (off_t)length > device->Size())
		length = device->Size() - position;

	IORequest request;
	status_t status = request.Init(position, (addr_t)buffer, length, write, 0);
	if (status == B_OK)
		status = device->DoIO(&request);
	if (status == B_OK)
		status = request.Wait(0, 0);
	if (status == B_OK)
		*_length = length;
	return status;
}


static status_t
zram_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	return zram_read_write((ZramDevice*)cookie, position, buffer, _length,
		false);
}


static status_t
zram_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	return zram_read_write((ZramDevice*)cookie, position, (void*)buffer,
		_length, true);
}


static status_t
zram_io(void* cookie, io_request* request)
{
	return ((ZramDevice*)cookie)->DoIO(request);
}


static status_t
zram_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	ZramDevice* device = (ZramDevice*)cookie;

	switch (op) {
		case B_GET_DEVICE_SIZE:
		{
			size_t size = device->Size();
			return user_memcpy(buffer, &size, sizeof(size_t));
		}

		case B_GET_MEDIA_STATUS:
		{
			status_t status = B_OK;
			return user_memcpy(buffer, &status, sizeof(status_t));
		}

		case B_GET_GEOMETRY:
		{
			if (buffer == NULL || length > sizeof(device_geometry))
				return B_BAD_VALUE;
			device_geometry geometry = {};
			geometry.bytes_per_sector = B_PAGE_SIZE;
			geometry.sectors_per_track = 1;
			geometry.cylinder_count = device->Size() / B_PAGE_SIZE;
			geometry.head_count = 1;
			geometry.device_type = B_DISK;
			geometry.removable = false;
			geometry.read_only = false;
			geometry.write_once = false;
			geometry.bytes_per_physical_sector = B_PAGE_SIZE;
			return user_memcpy(buffer, &geometry, length);
		}

		case ZRAM_GET_INFO:
		{
			zram_info info;
			device->GetInfo(info);
			if (buffer == NULL || length < sizeof(info))
				return B_BAD_VALUE;
			return user_memcpy(buffer, &info, sizeof(info));
		}

		case B_GET_SWAP_DISCARD_HOOK:
		{
			// for the kernel's swap code only
			if (buffer == NULL || !IS_KERNEL_ADDRESS(buffer)
				|| length != sizeof(swap_discard_hook)) {
				return B_BAD_VALUE;
			}
			swap_discard_hook* hook = (swap_discard_hook*)buffer;
			hook->discard = &ZramDevice::DiscardHook;
			hook->cookie = device;
			device->SetIsSwap();
			return B_OK;
		}

		case B_TRIM_DEVICE:
		{
			// Dropping pages that are swapped out would lose them.
			if (device->IsSwap())
				return B_BUSY;
			// devfs already copied the trim data into the kernel.
			ASSERT(IS_KERNEL_ADDRESS(buffer));
			return device->Trim((fs_trim_data*)buffer);
		}
	}

	return B_DEV_INVALID_IOCTL;
}


module_dependency module_dependencies[] = {
	{B_DEVICE_MANAGER_MODULE_NAME, (module_info**)&sDeviceManager},
	{}
};


static const struct driver_module_info sZramDriverModule = {
	{
		kDriverModuleName,
		0,
		NULL
	},

	zram_supports_device,
	zram_register_device,
	zram_init_driver,
	zram_uninit_driver,
	zram_register_child_devices
};


static const struct device_module_info sZramRawDeviceModule = {
	{
		kRawDeviceModuleName,
		0,
		NULL
	},

	zram_init_device,
	zram_uninit_device,
	NULL,

	zram_open,
	zram_close,
	zram_free,

	zram_read,
	zram_write,
	zram_io,

	zram_control,

	NULL,	// select
	NULL	// deselect
};


const module_info* modules[] = {
	(module_info*)&sZramDriverModule,
	(module_info*)&sZramRawDeviceModule,
	NULL
};
