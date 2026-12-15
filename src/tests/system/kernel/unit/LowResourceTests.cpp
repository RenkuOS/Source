/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "LowResourceTests.h"

#include <KernelExport.h>

#include <low_resource_manager.h>

#include "Test.h"


static int32 sHandlerCalls;


static void
count_handler_call(void* data, uint32 resources, int32 level)
{
	atomic_add(&sHandlerCalls, 1);
}


class LowResourceTest : public StandardTestDelegate {
public:
	LowResourceTest()
	{
	}

	/*!	A thread that asks for pages must reach the pages handlers, even when
		the low resource manager's last measurement found enough free pages:
		they may be counted free but be taken by other waiting threads.
	*/
	bool TestRequestCallsHandlers(TestContext& context)
	{
		sHandlerCalls = 0;
		TEST_ASSERT(register_low_resource_handler(&count_handler_call, NULL,
			B_KERNEL_RESOURCE_PAGES, 0) == B_OK);

		// low_resource() returns once the manager has called the handlers,
		// or after the timeout. Ask more than once, in case the manager
		// was just finishing an iteration when we asked.
		for (int32 i = 0; i < 3 && atomic_get(&sHandlerCalls) == 0; i++)
			low_resource(B_KERNEL_RESOURCE_PAGES, 1, B_RELATIVE_TIMEOUT,
				2000000);

		const int32 calls = atomic_get(&sHandlerCalls);
		unregister_low_resource_handler(&count_handler_call, NULL);

		TEST_ASSERT_PRINT(calls > 0, "the pages handler wasn't called");
		return true;
	}
};


TestSuite*
create_low_resource_test_suite()
{
	TestSuite* suite = new(std::nothrow) TestSuite("low_resource");

	ADD_STANDARD_TEST(suite, LowResourceTest, TestRequestCallsHandlers);

	return suite;
}
