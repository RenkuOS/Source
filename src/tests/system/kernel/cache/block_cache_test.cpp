/*
 * Copyright 2008-2012, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#define write_pos	block_cache_write_pos
#define read_pos	block_cache_read_pos
#define writev_pos	block_cache_writev_pos

#include "block_cache.cpp"


// block_cache.cpp's prefetcher uses the kernel I/O request API. These tests
// never prefetch, so the API only has to link; any use is a test failure.
IORequestChunk::IORequestChunk() {}
IORequestChunk::~IORequestChunk() {}
IORequest::IORequest() { panic("IORequest used in block_cache_test"); }
IORequest::~IORequest() {}

status_t
IORequest::Init(off_t, generic_size_t, generic_size_t, const generic_io_vec*,
	size_t, generic_size_t, bool, uint32)
{
	panic("IORequest::Init() used in block_cache_test");
	return B_NOT_SUPPORTED;
}

void
IORequest::SetFinishedCallback(io_request_finished_callback, void*)
{
	panic("IORequest::SetFinishedCallback() used in block_cache_test");
}

status_t
do_fd_io(int, io_request*)
{
	panic("do_fd_io() used in block_cache_test");
	return B_NOT_SUPPORTED;
}

#undef write_pos
#undef read_pos


#define MAX_BLOCKS					100
#define BLOCK_CHANGED_IN_MAIN		(1L << 16)
#define BLOCK_CHANGED_IN_SUB		(2L << 16)
#define BLOCK_CHANGED_IN_PREVIOUS	(4L << 16)

#define TEST_BLOCKS(number, count) \
	test_blocks(number, count, __LINE__)
#define TEST_TRANSACTION(id, num, mainNum, subNum) \
	test_transaction(id, num, mainNum, subNum, __LINE__)

#define TEST_BLOCK_DATA(block, number, type) \
	if ((block)->type ## _data != NULL && gBlocks[(number)]. type == 0) \
		error(line, "Block %lld: " #type " should be NULL!", (number)); \
	if ((block)->type ## _data != NULL && gBlocks[(number)]. type != 0 \
		&& *(int32*)(block)->type ## _data != gBlocks[(number)]. type) { \
		error(line, "Block %lld: " #type " wrong (0x%lx should be 0x%lx)!", \
			(number), *(int32*)(block)->type ## _data, \
			gBlocks[(number)]. type); \
	}

#define TEST_ASSERT(statement) \
	if (!(statement)) { \
		error(__LINE__, "Assertion failed: " #statement); \
	}


struct test_block {
	int32	current;
	int32	original;
	int32	parent;
	int32	previous_transaction;
	int32	transaction;
	bool	unused;
	bool	is_dirty;
	bool	discard;

	bool	write;

	bool	read;
	bool	written;
	int32	on_disk;
	bool	present;
};

test_block gBlocks[MAX_BLOCKS];
block_cache* gCache;
size_t gBlockSize;
int32 gTest;
int32 gSubTest;
const char* gTestName;
bool gFailWrites;


void
dump_cache()
{
	char cacheString[32];
	sprintf(cacheString, "%p", gCache);
	char* argv[4];
	argv[0] = "dump";
	argv[1] = "-bt";
	argv[2] = cacheString;
	argv[3] = NULL;
	dump_cache(3, argv);
}


void
error(int32 line, const char* format, ...)
{
	va_list args;
	va_start(args, format);

	fprintf(stderr, "ERROR IN TEST LINE %ld: ", line);
	vfprintf(stderr, format, args);
	fprintf(stderr, "\n");

	va_end(args);

	dump_cache();

	exit(1);
}


void
or_block(void* block, int32 value)
{
	int32* data = (int32*)block;
	*data |= value;
}


void
set_block(void* block, int32 value)
{
	int32* data = (int32*)block;
	*data = value;
}


void
reset_block(void* block, int32 index)
{
	int32* data = (int32*)block;
	*data = index + 1;
}


ssize_t
block_cache_write_pos(int fd, off_t offset, const void* buffer, size_t size)
{
	int32 index = offset / gBlockSize;

	gBlocks[index].written = true;
	gBlocks[index].on_disk = *(const int32*)buffer;
	if (!gBlocks[index].write)
		error(__LINE__, "Block %ld should not be written!\n", index);

	return size;
}


ssize_t
block_cache_read_pos(int fd, off_t offset, void* buffer, size_t size)
{
	int32 index = offset / gBlockSize;

	memset(buffer, 0xcc, size);
	reset_block(buffer, index);
	if (!gBlocks[index].read)
		error(__LINE__, "Block %ld should not be read!\n", index);

	return size;
}


ssize_t
block_cache_writev_pos(int fd, off_t offset, const struct iovec* vecs,
	int count)
{
	if (gFailWrites) {
		errno = B_DEVICE_FULL;
		return -1;
	}

	// BlockWriter writes runs of blocks at once: check them block by block
	ssize_t total = 0;
	for (int i = 0; i < count; i++) {
		for (size_t done = 0; done < vecs[i].iov_len; done += gBlockSize) {
			block_cache_write_pos(fd, offset + total,
				(uint8*)vecs[i].iov_base + done, gBlockSize);
			total += gBlockSize;
		}
	}
	return total;
}


void
init_test_blocks()
{
	memset(gBlocks, 0, sizeof(test_block) * MAX_BLOCKS);

	for (uint32 i = 0; i < MAX_BLOCKS; i++) {
		gBlocks[i].current = i + 1;
		gBlocks[i].unused = true;
	}
}


void
test_transaction(int32 id, int32 numBlocks, int32 numMainBlocks,
	int32 numSubBlocks, int32 line)
{
	WriteLocker locker(&gCache->lock);
	cache_transaction* transaction = lookup_transaction(gCache, id);

	if (numBlocks != transaction->num_blocks) {
		error(line, "Transaction %d has wrong num_blocks (is %d, should be "
			"%d)!", id, transaction->num_blocks, numBlocks);
	}
	if (numMainBlocks != transaction->main_num_blocks) {
		error(line, "Transaction %d has wrong num_blocks (is %d, should be "
			"%d)!", id, transaction->main_num_blocks, numMainBlocks);
	}
	if (numSubBlocks != transaction->sub_num_blocks) {
		error(line, "Transaction %d has wrong num_blocks (is %d, should be "
			"%d)!", id, transaction->sub_num_blocks, numSubBlocks);
	}
}


void
test_blocks(off_t number, int32 count, int32 line)
{
	printf("  %ld\n", gSubTest++);

	for (int32 i = 0; i < count; i++, number++) {
		WriteLocker locker(&gCache->lock);

		cached_block* block = gCache->hash.Lookup(number);
		if (block == NULL) {
			if (gBlocks[number].present)
				error(line, "Block %lld not found!", number);
			continue;
		}
		if (!gBlocks[number].present)
			error(line, "Block %lld is present, but should not!", number);

		if (block->is_dirty != gBlocks[number].is_dirty) {
			error(line, "Block %lld: dirty bit differs (is %d should be %d)!",
				number, block->is_dirty, gBlocks[number].is_dirty);
		}
#if 0
		if (block->unused != gBlocks[number].unused) {
			error("Block %ld: unused bit differs (%d should be %d)!", number,
				block->unused, gBlocks[number].unused);
		}
#endif
		if (block->discard != gBlocks[number].discard) {
			error(line, "Block %lld: discard bit differs (is %d should be %d)!",
				number, block->discard, gBlocks[number].discard);
		}
		if (gBlocks[number].write && !gBlocks[number].written)
			error(line, "Block %lld: has not been written yet!", number);

		TEST_BLOCK_DATA(block, number, current);
		TEST_BLOCK_DATA(block, number, original);
		TEST_BLOCK_DATA(block, number, parent);
	}
}


void
stop_test(void)
{
	if (gCache == NULL)
		return;
	TEST_BLOCKS(0, MAX_BLOCKS);

//	dump_cache();
	block_cache_delete(gCache, true);
	gCache = NULL;
}


void
start_test(const char* name, bool init = true)
{
	if (init) {
		stop_test();

		gBlockSize = 2048;
		gCache = (block_cache*)block_cache_create(-1, MAX_BLOCKS, gBlockSize,
			false);

		init_test_blocks();
	}

	gTest++;
	gTestName = name;
	gSubTest = 1;

	printf("----------- Test %ld%s%s -----------\n", gTest,
		gTestName[0] ? " - " : "", gTestName);
}


/*!	Changes block 1 in main, block 2 if touchedInMain is \c true.
	Changes block 0 in sub, discards block 2.
	Performs two block tests.
*/
void
basic_test_discard_in_sub(int32 id, bool touchedInMain)
{
	gBlocks[1].present = true;
	gBlocks[1].read = true;
	gBlocks[1].is_dirty = true;
	gBlocks[1].original = gBlocks[1].current;
	gBlocks[1].current |= BLOCK_CHANGED_IN_MAIN;

	void* block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);
	block_cache_put(gCache, 1);

	TEST_BLOCKS(0, 2);

	if (touchedInMain) {
		gBlocks[2].present = true;
		gBlocks[2].is_dirty = true;
		gBlocks[2].current |= BLOCK_CHANGED_IN_MAIN;

		block = block_cache_get_empty(gCache, 2, id);
		reset_block(block, 2);
		or_block(block, BLOCK_CHANGED_IN_MAIN);
		block_cache_put(gCache, 2);
	}

	cache_start_sub_transaction(gCache, id);

	gBlocks[0].present = true;
	gBlocks[0].read = true;
	gBlocks[0].is_dirty = true;
	if ((gBlocks[0].current & BLOCK_CHANGED_IN_MAIN) != 0)
		gBlocks[0].parent = gBlocks[0].current;
	else
		gBlocks[0].original = gBlocks[0].current;
	gBlocks[0].current |= BLOCK_CHANGED_IN_SUB;

	gBlocks[1].parent = gBlocks[1].current;
	if (touchedInMain)
		gBlocks[2].parent = gBlocks[2].current;

	block = block_cache_get_writable(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_SUB);
	block_cache_put(gCache, 0);

	gBlocks[2].discard = true;

	block_cache_discard(gCache, 2, 1);

	TEST_BLOCKS(0, 2);

	gBlocks[0].is_dirty = false;
	gBlocks[0].write = true;
	gBlocks[1].is_dirty = false;
	gBlocks[1].write = true;
	gBlocks[2].present = false;
	gBlocks[2].write = touchedInMain;
	gBlocks[2].is_dirty = false;
}


// #pragma mark - Tests


void
test_abort_transaction()
{
	start_test("Abort main");

	int32 id = cache_start_transaction(gCache);

	gBlocks[0].present = true;
	gBlocks[0].read = false;
	gBlocks[0].write = false;
	gBlocks[0].is_dirty = true;
	gBlocks[1].present = true;
	gBlocks[1].read = true;
	gBlocks[1].write = false;
	gBlocks[1].is_dirty = true;

	void* block = block_cache_get_empty(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_PREVIOUS);
	gBlocks[0].current = BLOCK_CHANGED_IN_PREVIOUS;

	block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_PREVIOUS);
	gBlocks[1].original = gBlocks[1].current;
	gBlocks[1].current |= BLOCK_CHANGED_IN_PREVIOUS;

	block_cache_put(gCache, 0);
	block_cache_put(gCache, 1);

	cache_end_transaction(gCache, id, NULL, NULL);
	TEST_BLOCKS(0, 2);

	id = cache_start_transaction(gCache);

	block = block_cache_get_writable(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);

	block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);

	block_cache_put(gCache, 0);
	block_cache_put(gCache, 1);

	cache_abort_transaction(gCache, id);

	gBlocks[0].write = true;
	gBlocks[0].is_dirty = false;
	gBlocks[1].write = true;
	gBlocks[1].is_dirty = false;
	cache_sync_transaction(gCache, id);
}


void
test_abort_sub_transaction()
{
	start_test("Abort sub");

	int32 id = cache_start_transaction(gCache);

	gBlocks[0].present = true;
	gBlocks[0].read = false;
	gBlocks[0].write = false;
	gBlocks[0].is_dirty = true;
	gBlocks[1].present = true;
	gBlocks[1].read = true;
	gBlocks[1].write = false;
	gBlocks[1].is_dirty = true;

	void* block = block_cache_get_empty(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_PREVIOUS);
	gBlocks[0].current = BLOCK_CHANGED_IN_PREVIOUS;

	block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_PREVIOUS);
	gBlocks[1].original = gBlocks[1].current;
	gBlocks[1].current |= BLOCK_CHANGED_IN_PREVIOUS;

	block_cache_put(gCache, 0);
	block_cache_put(gCache, 1);

	cache_start_sub_transaction(gCache, id);

	gBlocks[0].parent = gBlocks[0].current;
	gBlocks[1].parent = gBlocks[1].current;
	TEST_BLOCKS(0, 2);

	block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);

	block_cache_put(gCache, 1);

	TEST_TRANSACTION(id, 2, 2, 1);
	cache_abort_sub_transaction(gCache, id);
	TEST_TRANSACTION(id, 2, 2, 0);

	gBlocks[0].write = true;
	gBlocks[0].is_dirty = false;
	gBlocks[1].write = true;
	gBlocks[1].is_dirty = false;

	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	start_test("Abort sub with empty block");
	id = cache_start_transaction(gCache);

	gBlocks[1].present = true;
	gBlocks[1].read = true;

	block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_PREVIOUS);
	gBlocks[1].original = gBlocks[1].current;
	gBlocks[1].current |= BLOCK_CHANGED_IN_PREVIOUS;

	block_cache_put(gCache, 1);

	gBlocks[1].is_dirty = true;
	TEST_BLOCKS(1, 1);

	TEST_TRANSACTION(id, 1, 0, 0);
	cache_start_sub_transaction(gCache, id);
	TEST_TRANSACTION(id, 1, 1, 0);

	gBlocks[0].present = true;

	block = block_cache_get_empty(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_SUB);
	gBlocks[0].current = BLOCK_CHANGED_IN_SUB;

	block_cache_put(gCache, 0);

	TEST_TRANSACTION(id, 2, 1, 1);
	cache_abort_sub_transaction(gCache, id);
	TEST_TRANSACTION(id, 1, 1, 0);

	gBlocks[0].write = false;
	gBlocks[0].is_dirty = false;
	gBlocks[0].parent = 0;
	gBlocks[0].original = 0;
	TEST_BLOCKS(0, 1);

	gBlocks[1].write = true;
	gBlocks[1].is_dirty = false;
	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);
}


/*!	Changes block 1 in a transaction that is ended, but not written back yet.
	Then starts a new transaction that changes block 0, and changes block 1 in a
	sub transaction of it that is aborted.
	Returns the ID of the new transaction.
*/
int32
basic_test_abort_sub_pending()
{
	int32 id = cache_start_transaction(gCache);

	gBlocks[1].present = true;
	gBlocks[1].read = true;
	gBlocks[1].is_dirty = true;
	gBlocks[1].current |= BLOCK_CHANGED_IN_PREVIOUS;

	void* block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_PREVIOUS);
	block_cache_put(gCache, 1);

	cache_end_transaction(gCache, id, NULL, NULL);
	TEST_BLOCKS(0, 2);

	id = cache_start_transaction(gCache);

	gBlocks[0].present = true;
	gBlocks[0].read = true;
	gBlocks[0].is_dirty = true;
	gBlocks[0].original = gBlocks[0].current;
	gBlocks[0].current |= BLOCK_CHANGED_IN_MAIN;

	block = block_cache_get_writable(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);
	block_cache_put(gCache, 0);

	cache_start_sub_transaction(gCache, id);
	gBlocks[0].parent = gBlocks[0].current;

	block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_SUB);
	block_cache_put(gCache, 1);

	TEST_TRANSACTION(id, 2, 1, 1);
	cache_abort_sub_transaction(gCache, id);
	TEST_TRANSACTION(id, 1, 1, 0);

	return id;
}


void
test_abort_sub_pending_written()
{
	start_test("Abort sub, block pending from previous");

	int32 id = basic_test_abort_sub_pending();
	int32 changedInPrevious = gBlocks[1].current;

	// Block 1 is only part of the previous transaction again, and must not
	// have any original data left
	TEST_BLOCKS(0, 2);

	gBlocks[0].write = true;
	gBlocks[0].is_dirty = false;
	gBlocks[1].write = true;
	gBlocks[1].is_dirty = false;
	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);
	TEST_BLOCKS(0, 2);
	TEST_ASSERT(gBlocks[1].on_disk == changedInPrevious);
}


void
test_abort_sub_pending_changed()
{
	start_test("Abort sub, block pending from previous, changed again");

	int32 id = basic_test_abort_sub_pending();
	int32 changedInPrevious = gBlocks[1].current;

	gBlocks[1].original = gBlocks[1].current;
	gBlocks[1].current |= BLOCK_CHANGED_IN_MAIN;

	void* block = block_cache_get_writable(gCache, 1, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);
	block_cache_put(gCache, 1);
	TEST_BLOCKS(0, 2);

	// This only writes back what the previous transaction changed
	gBlocks[1].write = true;
	cache_sync_transaction(gCache, id);
	TEST_ASSERT(gBlocks[1].written);
	TEST_ASSERT(gBlocks[1].on_disk == changedInPrevious);

	gBlocks[0].write = true;
	gBlocks[0].is_dirty = false;
	gBlocks[1].is_dirty = false;
	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);
	TEST_ASSERT(gBlocks[1].on_disk == gBlocks[1].current);
}


void
test_abort_sub_pending_deleted()
{
	start_test("Abort sub, block pending from previous, delete cache");

	int32 id = basic_test_abort_sub_pending();
	cache_abort_transaction(gCache, id);

	// As when unmounting a volume whose device is gone: block 1 is never
	// written back
	block_cache_delete(gCache, false);
	gCache = NULL;
}


void
test_block_cache_discard()
{
	// Test transactions and block caches

	start_test("Discard in main");

	int32 id = cache_start_transaction(gCache);

	gBlocks[0].present = true;
	gBlocks[0].read = true;

	block_cache_get(gCache, 0);
	block_cache_put(gCache, 0);

	gBlocks[1].present = true;
	gBlocks[1].read = true;
	gBlocks[1].write = true;

	void* block = block_cache_get_writable(gCache, 1, id);
	block_cache_put(gCache, 1);

	gBlocks[2].present = false;

	TEST_TRANSACTION(id, 1, 0, 0);
	block = block_cache_get_empty(gCache, 2, id);
	TEST_TRANSACTION(id, 2, 0, 0);
	block_cache_discard(gCache, 2, 1);
	block_cache_put(gCache, 2);

	cache_end_transaction(gCache, id, NULL, NULL);
	TEST_TRANSACTION(id, 1, 0, 0);
	cache_sync_transaction(gCache, id);

	start_test("Discard in sub");

	id = cache_start_transaction(gCache);

	basic_test_discard_in_sub(id, false);
	TEST_ASSERT(cache_blocks_in_sub_transaction(gCache, id) == 1);

	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	gBlocks[0].is_dirty = false;
	gBlocks[1].is_dirty = false;

	start_test("Discard in sub, present in main");

	id = cache_start_transaction(gCache);

	basic_test_discard_in_sub(id, true);

	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	gBlocks[0].is_dirty = false;
	gBlocks[1].is_dirty = false;

	start_test("Discard in sub, changed in main, abort sub");

	id = cache_start_transaction(gCache);

	basic_test_discard_in_sub(id, true);
	TEST_ASSERT(cache_blocks_in_sub_transaction(gCache, id) == 1);

	gBlocks[0].current &= ~BLOCK_CHANGED_IN_SUB;
	gBlocks[0].is_dirty = false;
	gBlocks[0].write = false;
	gBlocks[1].write = false;
	gBlocks[1].is_dirty = true;
	gBlocks[2].present = true;
	gBlocks[2].is_dirty = true;
	gBlocks[2].write = false;
	gBlocks[2].discard = false;
	cache_abort_sub_transaction(gCache, id);
	TEST_BLOCKS(0, 2);

	gBlocks[1].is_dirty = false;
	gBlocks[1].write = true;
	gBlocks[2].is_dirty = false;
	gBlocks[2].write = true;
	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	start_test("Discard in sub, changed in main, new sub");

	id = cache_start_transaction(gCache);

	basic_test_discard_in_sub(id, true);

	cache_start_sub_transaction(gCache, id);
	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	start_test("Discard in sub, changed in main, detach sub");

	id = cache_start_transaction(gCache);

	basic_test_discard_in_sub(id, true);

	id = cache_detach_sub_transaction(gCache, id, NULL, NULL);

	gBlocks[0].is_dirty = true;
	gBlocks[0].write = false;
	gBlocks[1].is_dirty = true;
	gBlocks[1].write = false;

	TEST_BLOCKS(0, 2);

	gBlocks[0].is_dirty = false;
	gBlocks[0].write = true;
	gBlocks[1].is_dirty = false;
	gBlocks[1].write = true;

	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	start_test("Discard in sub, all changed in main, detach sub");

	id = cache_start_transaction(gCache);

	gBlocks[0].present = true;
	gBlocks[0].read = true;
	gBlocks[0].is_dirty = true;
	gBlocks[0].original = gBlocks[0].current;
	gBlocks[0].current |= BLOCK_CHANGED_IN_MAIN;

	block = block_cache_get_writable(gCache, 0, id);
	or_block(block, BLOCK_CHANGED_IN_MAIN);
	block_cache_put(gCache, 0);

	basic_test_discard_in_sub(id, true);

	id = cache_detach_sub_transaction(gCache, id, NULL, NULL);

	gBlocks[0].is_dirty = true;
	gBlocks[0].write = false;
	gBlocks[0].original |= BLOCK_CHANGED_IN_MAIN;
	gBlocks[1].is_dirty = true;
	gBlocks[1].write = false;

	TEST_BLOCKS(0, 2);

	gBlocks[0].is_dirty = false;
	gBlocks[0].write = true;
	gBlocks[1].is_dirty = false;
	gBlocks[1].write = true;

	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	stop_test();
}


bool
transaction_exists(int32 id)
{
	WriteLocker locker(&gCache->lock);
	return lookup_transaction(gCache, id) != NULL;
}


void
count_written(int32 id, int32 event, void* data)
{
	if (event == TRANSACTION_WRITTEN)
		(*(int32*)data)++;
}


void
change_block(int32 id, int32 index, int32 value, bool empty)
{
	gBlocks[index].present = true;
	gBlocks[index].read = !empty;
	gBlocks[index].write = true;
	gBlocks[index].current |= value;

	void* block;
	if (empty) {
		block = block_cache_get_empty(gCache, index, id);
		reset_block(block, index);
	} else
		block = block_cache_get_writable(gCache, index, id);
	or_block(block, value);
	block_cache_put(gCache, index);
}


/*!	Detaches the sub transaction, and makes sure that both transactions have the
	right number of blocks, and are gone when their blocks have been written.
*/
void
detach_and_finish(int32 id, int32 mainBlocks, int32 subBlocks)
{
	int32 newID = cache_detach_sub_transaction(gCache, id, NULL, NULL);
	TEST_TRANSACTION(id, mainBlocks, mainBlocks, 0);
	TEST_TRANSACTION(newID, subBlocks, 0, 0);

	cache_end_transaction(gCache, newID, NULL, NULL);
	cache_sync_transaction(gCache, newID);
	TEST_ASSERT(!transaction_exists(id));
	TEST_ASSERT(!transaction_exists(newID));
}


void
test_detach_sub_transaction()
{
	start_test("Detach sub, empty block in main");

	int32 id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	change_block(id, 2, BLOCK_CHANGED_IN_MAIN, true);
	cache_start_sub_transaction(gCache, id);
	change_block(id, 0, BLOCK_CHANGED_IN_SUB, false);
	detach_and_finish(id, 2, 1);

	start_test("Detach sub, empty block in main, changed in sub");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	change_block(id, 2, BLOCK_CHANGED_IN_MAIN, true);
	cache_start_sub_transaction(gCache, id);
	change_block(id, 2, BLOCK_CHANGED_IN_SUB, false);
	detach_and_finish(id, 2, 1);

	start_test("Detach sub, empty block in sub");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	cache_start_sub_transaction(gCache, id);
	change_block(id, 0, BLOCK_CHANGED_IN_SUB, false);
	change_block(id, 2, BLOCK_CHANGED_IN_SUB, true);
	detach_and_finish(id, 1, 2);

	start_test("Detach sub, block changed and discarded in sub");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	cache_start_sub_transaction(gCache, id);
	change_block(id, 0, BLOCK_CHANGED_IN_SUB, false);
	change_block(id, 2, BLOCK_CHANGED_IN_SUB, false);
	block_cache_discard(gCache, 2, 1);
	gBlocks[2].present = false;
	gBlocks[2].write = false;
	detach_and_finish(id, 1, 1);

	start_test("Detach sub, block discarded in main, changed in sub");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	change_block(id, 2, BLOCK_CHANGED_IN_MAIN, false);
	cache_start_sub_transaction(gCache, id);
	block_cache_discard(gCache, 2, 1);
	gBlocks[2].current &= ~BLOCK_CHANGED_IN_MAIN;
	cache_start_sub_transaction(gCache, id);
	change_block(id, 2, BLOCK_CHANGED_IN_SUB, false);
	detach_and_finish(id, 1, 1);

	start_test("End transaction, all blocks discarded");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	block_cache_discard(gCache, 1, 1);
	gBlocks[1].present = false;
	gBlocks[1].write = false;
	int32 ended = 0;
	cache_end_transaction(gCache, id, &count_written, &ended);
	TEST_ASSERT(!transaction_exists(id));
	cache_sync_transaction(gCache, id);
	TEST_ASSERT(ended == 1);

	start_test("Detach sub, all blocks of main discarded");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	cache_start_sub_transaction(gCache, id);
	change_block(id, 0, BLOCK_CHANGED_IN_SUB, false);
	block_cache_discard(gCache, 1, 1);
	gBlocks[1].present = false;
	gBlocks[1].write = false;
	int32 written = 0;
	int32 newID = cache_detach_sub_transaction(gCache, id, &count_written,
		&written);
	TEST_ASSERT(!transaction_exists(id));
	TEST_TRANSACTION(newID, 1, 0, 0);
	cache_end_transaction(gCache, newID, NULL, NULL);
	cache_sync_transaction(gCache, newID);
	TEST_ASSERT(!transaction_exists(newID));
	TEST_ASSERT(written == 1);

	start_test("Discard in sub, changed in main and sub");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	change_block(id, 2, BLOCK_CHANGED_IN_MAIN, false);
	cache_start_sub_transaction(gCache, id);
	change_block(id, 2, BLOCK_CHANGED_IN_SUB, false);
	TEST_ASSERT(block_cache_discard(gCache, 2, 1) == B_BAD_DATA);
	gBlocks[2].current &= ~BLOCK_CHANGED_IN_SUB;
	cache_abort_sub_transaction(gCache, id);
	TEST_TRANSACTION(id, 2, 2, 0);
	cache_end_transaction(gCache, id, NULL, NULL);
	cache_sync_transaction(gCache, id);

	start_test("Discard fails, block cannot be written");

	id = cache_start_transaction(gCache);
	change_block(id, 1, BLOCK_CHANGED_IN_MAIN, false);
	int32 notified = 0;
	gFailWrites = true;
	cache_end_transaction(gCache, id, &count_written, &notified);

	int32 nextID = cache_start_transaction(gCache);
	change_block(nextID, 2, BLOCK_CHANGED_IN_MAIN, false);
	TEST_ASSERT(block_cache_discard(gCache, 0, 3) == B_IO_ERROR);
	TEST_ASSERT(transaction_exists(id));
	TEST_ASSERT(notified == 0);

	// no block may have been discarded, both must still be written
	cache_end_transaction(gCache, nextID, NULL, NULL);
	gBlocks[1].written = false;
	gBlocks[2].written = false;
	gFailWrites = false;
	cache_sync_transaction(gCache, nextID);
	TEST_ASSERT(gBlocks[1].written);
	TEST_ASSERT(gBlocks[2].written);
	TEST_ASSERT(!transaction_exists(id));
	TEST_ASSERT(!transaction_exists(nextID));
	wait_for_notifications(gCache);
	TEST_ASSERT(notified == 1);

	stop_test();
}


// #pragma mark -


int
main(int argc, char** argv)
{
	block_cache_init();

	// TODO: test transaction-less block caches
	// TODO: test read-only block caches
	test_abort_transaction();
	test_abort_sub_transaction();
	test_abort_sub_pending_written();
	test_abort_sub_pending_changed();
	test_abort_sub_pending_deleted();
	test_block_cache_discard();
	test_detach_sub_transaction();
	return 0;
}
