/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <DataIO.h>
#include <DataPositionIOWrapper.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <string.h>


//! A BMallocIO whose reads and writes are interrupted once each.
class InterruptedIO : public BMallocIO {
public:
	InterruptedIO()
		:
		fReadInterrupted(false),
		fWriteInterrupted(false)
	{
	}

	virtual ssize_t ReadAt(off_t position, void* buffer, size_t size)
	{
		if (!fReadInterrupted) {
			fReadInterrupted = true;
			return B_INTERRUPTED;
		}
		return BMallocIO::ReadAt(position, buffer, size);
	}

	virtual ssize_t WriteAt(off_t position, const void* buffer, size_t size)
	{
		if (!fWriteInterrupted) {
			fWriteInterrupted = true;
			return B_INTERRUPTED;
		}
		return BMallocIO::WriteAt(position, buffer, size);
	}

private:
	bool	fReadInterrupted;
	bool	fWriteInterrupted;
};


class PositionIOTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(PositionIOTest);
	CPPUNIT_TEST(WriteAtExactly_Interrupted_Retries);
	CPPUNIT_TEST(ReadAtExactly_Interrupted_Retries);
	CPPUNIT_TEST(DataPositionIOWrapper_Seek_ReturnsPosition);
	CPPUNIT_TEST_SUITE_END();

public:
	void WriteAtExactly_Interrupted_Retries()
	{
		InterruptedIO io;
		size_t bytesWritten = 0;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			io.WriteAtExactly(0, "0123456789", 10, &bytesWritten));
		CPPUNIT_ASSERT_EQUAL((size_t)10, bytesWritten);
		CPPUNIT_ASSERT_EQUAL((size_t)10, io.BufferLength());
		CPPUNIT_ASSERT(memcmp(io.Buffer(), "0123456789", 10) == 0);
	}

	void ReadAtExactly_Interrupted_Retries()
	{
		InterruptedIO io;
		io.BMallocIO::WriteAt(0, "0123456789", 10);

		char buffer[10];
		size_t bytesRead = 0;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			io.ReadAtExactly(0, buffer, sizeof(buffer), &bytesRead));
		CPPUNIT_ASSERT_EQUAL((size_t)10, bytesRead);
		CPPUNIT_ASSERT(memcmp(buffer, "0123456789", 10) == 0);
	}

	void DataPositionIOWrapper_Seek_ReturnsPosition()
	{
		BMallocIO data;
		BDataPositionIOWrapper wrapper(&data);
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, wrapper.Write("0123456789", 10));

		CPPUNIT_ASSERT_EQUAL((off_t)10, wrapper.Position());
		CPPUNIT_ASSERT_EQUAL((off_t)10, wrapper.Seek(0, SEEK_CUR));
		CPPUNIT_ASSERT_EQUAL((off_t)10, wrapper.Seek(10, SEEK_SET));
		CPPUNIT_ASSERT_EQUAL((off_t)B_NOT_SUPPORTED, wrapper.Seek(5, SEEK_SET));
		CPPUNIT_ASSERT_EQUAL((off_t)B_NOT_SUPPORTED, wrapper.Seek(1, SEEK_CUR));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(PositionIOTest, getTestSuiteName());
