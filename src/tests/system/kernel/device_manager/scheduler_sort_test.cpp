/*
 * SPDX-License-Identifier: MIT
 * RenkuOS device manager, scheduler_sort_test.cpp
 * Check ordering and cursor progress with mixed completion states.
 * Use the kernel list and a simulated request. No device I/O.
 */

#include <algorithm>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(_WIN32)
#	define off_t int64_t
#else
#	include <sys/types.h>
#endif

typedef int32_t int32;
#include <util/DoublyLinkedList.h>
const int B_OK = 0;


static void
check(bool ok, const char* reason)
{
	if (!ok) {
		fprintf(stderr, "%s\n", reason);
		exit(1);
	}
}


struct IOOperation : DoublyLinkedListLinkImpl<IOOperation> {
	off_t offset = 0;
	off_t length = 0;
	int status = B_OK;

	int Status() const { return status; }

	off_t Offset() const
	{
		check(status > B_OK, "sorting consulted a rejected offset");
		return offset;
	}

	off_t Length() const
	{
		check(status > B_OK, "sorting counted a failed transfer");
		return length;
	}
};


typedef DoublyLinkedList<IOOperation> IOOperationList;


struct IOSchedulerSimple {
	IOOperation* fOperationArray[4] = {};
	void _SortOperations(IOOperationList& operations, off_t& lastOffset);
};


#include "sort.inc"


int
main()
{
	IOSchedulerSimple scheduler;
	IOOperationList list;
	off_t cursor = 512;
	IOOperation failed = {{}, -1, 512, -1};
	list.Add(&failed);
	scheduler._SortOperations(list, cursor);
	check(cursor == 512 && list.RemoveHead() == &failed && list.IsEmpty(),
		"failure changed the cursor or disappeared");

	IOOperation low = {{}, 0, 512, 1};
	IOOperation high = {{}, 1024, 512, 1};
	IOOperation next = {{}, 512, 512, 1};
	list.Add(&low);
	list.Add(&high);
	list.Add(&failed);
	list.Add(&next);
	scheduler._SortOperations(list, cursor);
	check(list.RemoveHead() == &failed, "missing error completion");
	check(list.RemoveHead() == &next && list.RemoveHead() == &high
		&& list.RemoveHead() == &low, "incorrect elevator order");
	check(cursor == 512 && list.IsEmpty(),
		"incorrect final cursor or duplicate operation");
	return 0;
}

/* end of scheduler_sort_test.cpp */
