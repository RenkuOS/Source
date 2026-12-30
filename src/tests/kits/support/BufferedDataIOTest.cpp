/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <BufferedDataIO.h>
#include <DataIO.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <string.h>


//! A stream that reads from a fixed buffer, writes into a BMallocIO, and
//! fails either on demand.
class BufferedDataIOTestStream : public BDataIO {
public:
	BufferedDataIOTestStream(const char* data, size_t size)
		:
		fReadError(B_OK),
		fWriteError(B_OK),
		fData(data),
		fSize(size),
		fPosition(0)
	{
	}

	virtual ssize_t Read(void* buffer, size_t size)
	{
		if (fReadError != B_OK)
			return fReadError;
		if (size > fSize - fPosition)
			size = fSize - fPosition;
		memcpy(buffer, fData + fPosition, size);
		fPosition += size;
		return size;
	}

	virtual ssize_t Write(const void* buffer, size_t size)
	{
		if (fWriteError != B_OK)
			return fWriteError;
		return fWritten.Write(buffer, size);
	}

	const char* Written() const
	{
		return (const char*)fWritten.Buffer();
	}

	size_t WrittenLength() const
	{
		return fWritten.BufferLength();
	}

public:
	status_t	fReadError;
	status_t	fWriteError;

private:
	const char*	fData;
	size_t		fSize;
	size_t		fPosition;
	BMallocIO	fWritten;
};


static void
fill(char* buffer, size_t size)
{
	for (size_t i = 0; i < size; i++)
		buffer[i] = 'a' + i % 26;
}


class BufferedDataIOTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(BufferedDataIOTest);
	CPPUNIT_TEST(Flush_WriteError_IsReturned);
	CPPUNIT_TEST(Write_ErrorWithFullBuffer_Returns);
	CPPUNIT_TEST(Read_LargeAfterBuffered_ReturnsAllBytes);
	CPPUNIT_TEST(Read_ErrorAfterBuffered_ReturnsBufferedBytes);
	CPPUNIT_TEST(Read_AfterWrite_WritesPendingData);
	CPPUNIT_TEST(Read_AfterWriteFlushError_ReturnsError);
	CPPUNIT_TEST(Write_AfterReadAhead_KeepsUnreadData);
	CPPUNIT_TEST(Write_AfterReadAhead_WritesAtReadPosition);
	CPPUNIT_TEST(Write_AfterReadAheadAndSeek_WritesAtNewPosition);
	CPPUNIT_TEST(Write_EmptyAfterReadAhead_LeavesStream);
	CPPUNIT_TEST_SUITE_END();

public:
	void Flush_WriteError_IsReturned()
	{
		BufferedDataIOTestStream stream(NULL, 0);
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Write("0123456789", 10));
		stream.fWriteError = B_IO_ERROR;
		CPPUNIT_ASSERT_EQUAL(B_IO_ERROR, buffered.Flush());

		// the data is still there to be written later
		stream.fWriteError = B_OK;
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		CPPUNIT_ASSERT_EQUAL((size_t)10, stream.WrittenLength());
		CPPUNIT_ASSERT(memcmp(stream.Written(), "0123456789", 10) == 0);
	}

	void Write_ErrorWithFullBuffer_Returns()
	{
		BufferedDataIOTestStream stream(NULL, 0);
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		char data[600];
		fill(data, sizeof(data));
		stream.fWriteError = B_IO_ERROR;

		// this used to loop forever once the buffer was full
		CPPUNIT_ASSERT_EQUAL((ssize_t)300, buffered.Write(data, 300));
		CPPUNIT_ASSERT_EQUAL((ssize_t)212, buffered.Write(data + 300, 300));
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_IO_ERROR,
			buffered.Write(data + 512, 88));

		stream.fWriteError = B_OK;
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		CPPUNIT_ASSERT_EQUAL((size_t)512, stream.WrittenLength());
		CPPUNIT_ASSERT(memcmp(stream.Written(), data, 512) == 0);
	}

	void Read_LargeAfterBuffered_ReturnsAllBytes()
	{
		char data[2000];
		fill(data, sizeof(data));
		BufferedDataIOTestStream stream(data, sizeof(data));
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		char buffer[1200];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT(memcmp(buffer, data, 10) == 0);

		// 502 bytes come from the buffer, the rest straight from the stream
		CPPUNIT_ASSERT_EQUAL((ssize_t)1200, buffered.Read(buffer, 1200));
		CPPUNIT_ASSERT(memcmp(buffer, data + 10, 1200) == 0);
	}

	void Read_ErrorAfterBuffered_ReturnsBufferedBytes()
	{
		char data[2000];
		fill(data, sizeof(data));
		BufferedDataIOTestStream stream(data, sizeof(data));
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		char buffer[1200];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));

		stream.fReadError = B_IO_ERROR;
		CPPUNIT_ASSERT_EQUAL((ssize_t)502, buffered.Read(buffer, 1200));
		CPPUNIT_ASSERT(memcmp(buffer, data + 10, 502) == 0);
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_IO_ERROR, buffered.Read(buffer, 100));
	}

	void Read_AfterWrite_WritesPendingData()
	{
		char data[100];
		fill(data, sizeof(data));
		BufferedDataIOTestStream stream(data, sizeof(data));
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.Write("HELLO", 5));

		// the read comes from the stream, and the write goes out first
		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT(memcmp(buffer, data, 10) == 0);
		CPPUNIT_ASSERT_EQUAL((size_t)5, stream.WrittenLength());
		CPPUNIT_ASSERT(memcmp(stream.Written(), "HELLO", 5) == 0);
	}

	void Read_AfterWriteFlushError_ReturnsError()
	{
		char data[100];
		fill(data, sizeof(data));
		BufferedDataIOTestStream stream(data, sizeof(data));
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.Write("HELLO", 5));
		stream.fWriteError = B_IO_ERROR;

		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_IO_ERROR, buffered.Read(buffer, 10));

		// the data is still there to be written
		stream.fWriteError = B_OK;
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		CPPUNIT_ASSERT_EQUAL((size_t)5, stream.WrittenLength());
		CPPUNIT_ASSERT(memcmp(stream.Written(), "HELLO", 5) == 0);
	}

	void Write_AfterReadAhead_KeepsUnreadData()
	{
		char data[2000];
		fill(data, sizeof(data));
		BufferedDataIOTestStream stream(data, sizeof(data));
		BBufferedDataIO buffered(stream, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		// reads 512 bytes ahead from the stream
		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));

		// as on a socket, the reply to a request
		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.Write("HELLO", 5));
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		CPPUNIT_ASSERT_EQUAL((size_t)5, stream.WrittenLength());
		CPPUNIT_ASSERT(memcmp(stream.Written(), "HELLO", 5) == 0);

		// the data read ahead is still there
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT(memcmp(buffer, data + 10, 10) == 0);
	}

	void Write_AfterReadAhead_WritesAtReadPosition()
	{
		char data[2000];
		fill(data, sizeof(data));
		BMallocIO file;
		file.Write(data, sizeof(data));
		file.Seek(0, SEEK_SET);

		BBufferedDataIO buffered(file, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.Write("HELLO", 5));
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());

		// written right after what was read, and reading goes on behind it
		const char* written = (const char*)file.Buffer();
		CPPUNIT_ASSERT(memcmp(written + 10, "HELLO", 5) == 0);
		CPPUNIT_ASSERT(memcmp(written + 15, data + 15, 600) == 0);
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT(memcmp(buffer, data + 15, 10) == 0);
	}

	void Write_AfterReadAheadAndSeek_WritesAtNewPosition()
	{
		char data[2000];
		fill(data, sizeof(data));
		BMallocIO file;
		file.Write(data, sizeof(data));
		file.Seek(0, SEEK_SET);

		BBufferedDataIO buffered(file, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		// the caller moves the stream itself after a read
		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		file.Seek(1000, SEEK_SET);
		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.Write("HELLO", 5));
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());

		const char* written = (const char*)file.Buffer();
		CPPUNIT_ASSERT(memcmp(written, data, 1000) == 0);
		CPPUNIT_ASSERT(memcmp(written + 1000, "HELLO", 5) == 0);
		CPPUNIT_ASSERT_EQUAL((off_t)1005, file.Position());

		// and back to the start, before what was read ahead
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		file.Seek(0, SEEK_SET);
		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.Write("WORLD", 5));
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());

		written = (const char*)file.Buffer();
		CPPUNIT_ASSERT(memcmp(written, "WORLD", 5) == 0);
		CPPUNIT_ASSERT_EQUAL((off_t)5, file.Position());
		CPPUNIT_ASSERT_EQUAL((size_t)2000, file.BufferLength());
	}

	void Write_EmptyAfterReadAhead_LeavesStream()
	{
		char data[2000];
		fill(data, sizeof(data));
		BMallocIO file;
		file.Write(data, sizeof(data));
		file.Seek(0, SEEK_SET);

		BBufferedDataIO buffered(file, 512, false);
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.InitCheck());

		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT_EQUAL((ssize_t)0, buffered.Write("x", 0));
		CPPUNIT_ASSERT_EQUAL((off_t)512, file.Position());
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.Read(buffer, 10));
		CPPUNIT_ASSERT(memcmp(buffer, data + 10, 10) == 0);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(BufferedDataIOTest, getTestSuiteName());
