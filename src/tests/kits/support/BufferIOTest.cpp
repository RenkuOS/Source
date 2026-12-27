/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <BufferIO.h>
#include <DataIO.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <stdlib.h>
#include <string.h>


//! A BMallocIO that can fail or shorten writes, and records their size.
class BufferIOTestStream : public BPositionIO {
public:
	BufferIOTestStream()
		:
		fMaxWrite(0),
		fWriteError(B_OK),
		fLargestWrite(0)
	{
	}

	virtual ssize_t ReadAt(off_t pos, void* buffer, size_t size)
	{
		return fData.ReadAt(pos, buffer, size);
	}

	virtual ssize_t WriteAt(off_t pos, const void* buffer, size_t size)
	{
		if (fWriteError != B_OK)
			return fWriteError;
		if (fMaxWrite != 0 && size > fMaxWrite)
			size = fMaxWrite;
		if (size > fLargestWrite)
			fLargestWrite = size;
		return fData.WriteAt(pos, buffer, size);
	}

	virtual off_t Seek(off_t position, uint32 seekMode)
	{
		return fData.Seek(position, seekMode);
	}

	virtual off_t Position() const
	{
		return fData.Position();
	}

	virtual status_t SetSize(off_t size)
	{
		return fData.SetSize(size);
	}

	virtual status_t GetSize(off_t* size) const
	{
		*size = fData.BufferLength();
		return B_OK;
	}

	const char* Data() const
	{
		return (const char*)fData.Buffer();
	}

	size_t Length() const
	{
		return fData.BufferLength();
	}

public:
	size_t		fMaxWrite;
	status_t	fWriteError;
	size_t		fLargestWrite;

private:
	BMallocIO	fData;
};


static void
fill(char* buffer, size_t size, char base)
{
	for (size_t i = 0; i < size; i++)
		buffer[i] = base + i % 26;
}


class BufferIOTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(BufferIOTest);
	CPPUNIT_TEST(WriteAt_PastBufferEnd_FlushesFirst);
	CPPUNIT_TEST(WriteAt_FarAway_DoesNotOverflow);
	CPPUNIT_TEST(WriteAt_Elsewhere_KeepsDirtyData);
	CPPUNIT_TEST(WriteAt_Gap_IsNotFilledFromBuffer);
	CPPUNIT_TEST(WriteAt_Large_IsNotOverwrittenByFlush);
	CPPUNIT_TEST(WriteAt_Negative_ReturnsBadValue);
	CPPUNIT_TEST(NoStream_ReturnsNoInit);
	CPPUNIT_TEST(Flush_ShortWrites_WritesEverything);
	CPPUNIT_TEST(Flush_Error_IsReturnedAndKeepsData);
	CPPUNIT_TEST(ReadAt_FlushError_IsReturned);
	CPPUNIT_TEST(Seek_End_AddsOffset);
	CPPUNIT_TEST(SetSize_Smaller_DropsPendingData);
	CPPUNIT_TEST(SetSize_Smaller_DropsCachedData);
	CPPUNIT_TEST_SUITE_END();

public:
	void WriteAt_PastBufferEnd_FlushesFirst()
	{
		BufferIOTestStream stream;
		char data[600];
		fill(data, sizeof(data), 'a');
		{
			BBufferIO buffered(&stream, 512, false);
			for (off_t pos = 0; pos < 600; pos += 100) {
				CPPUNIT_ASSERT_EQUAL((ssize_t)100,
					buffered.WriteAt(pos, data + pos, 100));
			}
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		// the buffer never holds more than its size
		CPPUNIT_ASSERT(stream.fLargestWrite <= 512);
		CPPUNIT_ASSERT_EQUAL((size_t)600, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data(), data, 600) == 0);
	}

	void WriteAt_FarAway_DoesNotOverflow()
	{
		BufferIOTestStream stream;
		char data[100];
		fill(data, sizeof(data), 'a');
		{
			BBufferIO buffered(&stream, 512, false);
			CPPUNIT_ASSERT_EQUAL((ssize_t)100,
				buffered.WriteAt(10000, data, sizeof(data)));
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		CPPUNIT_ASSERT(stream.fLargestWrite <= 512);
		CPPUNIT_ASSERT_EQUAL((size_t)10100, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data() + 10000, data, 100) == 0);
	}

	void WriteAt_Elsewhere_KeepsDirtyData()
	{
		BufferIOTestStream stream;
		char old[10000];
		memset(old, 'x', sizeof(old));
		stream.WriteAt(0, old, sizeof(old));

		char data[10];
		fill(data, sizeof(data), 'a');
		{
			BBufferIO buffered(&stream, 512, false);
			buffered.WriteAt(0, data, sizeof(data));
			buffered.WriteAt(5000, data, sizeof(data));
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		CPPUNIT_ASSERT(memcmp(stream.Data(), data, sizeof(data)) == 0);
		CPPUNIT_ASSERT(memcmp(stream.Data() + 5000, data, sizeof(data)) == 0);
		CPPUNIT_ASSERT_EQUAL('x', stream.Data()[10]);
	}

	void WriteAt_Gap_IsNotFilledFromBuffer()
	{
		BufferIOTestStream stream;

		// leave non-zero bytes in the heap block BBufferIO will likely get
		char* junk = (char*)malloc(512);
		memset(junk, 'x', 512);
		free(junk);

		char data[4] = { 'A', 'B', 'C', 'D' };
		BBufferIO* buffered = new BBufferIO(&stream, 512, false);
		buffered->WriteAt(0, data, sizeof(data));
		buffered->WriteAt(100, data, sizeof(data));
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered->Flush());
		delete buffered;

		// the gap was never written, so it reads as zeros
		CPPUNIT_ASSERT_EQUAL((size_t)104, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data(), data, sizeof(data)) == 0);
		for (int i = 4; i < 100; i++)
			CPPUNIT_ASSERT_EQUAL((char)0, stream.Data()[i]);
		CPPUNIT_ASSERT(memcmp(stream.Data() + 100, data, sizeof(data)) == 0);
	}

	void WriteAt_Large_IsNotOverwrittenByFlush()
	{
		BufferIOTestStream stream;
		char small[10];
		memset(small, 'a', sizeof(small));
		char large[1000];
		memset(large, 'b', sizeof(large));
		{
			BBufferIO buffered(&stream, 512, false);
			buffered.WriteAt(0, small, sizeof(small));
			CPPUNIT_ASSERT_EQUAL((ssize_t)sizeof(large),
				buffered.WriteAt(0, large, sizeof(large)));
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		CPPUNIT_ASSERT_EQUAL((size_t)1000, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data(), large, sizeof(large)) == 0);
	}

	void WriteAt_Negative_ReturnsBadValue()
	{
		BufferIOTestStream stream;
		BBufferIO buffered(&stream, 512, false);
		char data[4] = { 'A', 'B', 'C', 'D' };
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_BAD_VALUE,
			buffered.WriteAt(-5, data, sizeof(data)));
	}

	void NoStream_ReturnsNoInit()
	{
		BBufferIO buffered(NULL, 512, false);
		char data[4] = { 'A', 'B', 'C', 'D' };
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_NO_INIT,
			buffered.ReadAt(0, data, sizeof(data)));
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_NO_INIT,
			buffered.WriteAt(0, data, sizeof(data)));
		CPPUNIT_ASSERT_EQUAL((off_t)B_NO_INIT, buffered.Seek(0, SEEK_SET));
		CPPUNIT_ASSERT_EQUAL(B_NO_INIT, buffered.SetSize(0));
		CPPUNIT_ASSERT_EQUAL((off_t)B_NO_INIT, buffered.Position());
	}

	void Flush_ShortWrites_WritesEverything()
	{
		BufferIOTestStream stream;
		stream.fMaxWrite = 7;
		char data[100];
		fill(data, sizeof(data), 'a');
		{
			BBufferIO buffered(&stream, 512, false);
			buffered.WriteAt(0, data, sizeof(data));
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		CPPUNIT_ASSERT_EQUAL((size_t)100, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data(), data, sizeof(data)) == 0);
	}

	void Flush_Error_IsReturnedAndKeepsData()
	{
		BufferIOTestStream stream;
		char data[100];
		fill(data, sizeof(data), 'a');
		{
			BBufferIO buffered(&stream, 512, false);
			buffered.WriteAt(0, data, sizeof(data));
			stream.fWriteError = B_IO_ERROR;
			CPPUNIT_ASSERT_EQUAL(B_IO_ERROR, buffered.Flush());

			stream.fWriteError = B_OK;
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		CPPUNIT_ASSERT_EQUAL((size_t)100, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data(), data, sizeof(data)) == 0);
	}

	void ReadAt_FlushError_IsReturned()
	{
		BufferIOTestStream stream;
		char old[2000];
		memset(old, 'x', sizeof(old));
		stream.WriteAt(0, old, sizeof(old));

		char data[100];
		fill(data, sizeof(data), 'a');
		char readBuffer[16];
		char largeBuffer[1000];

		BBufferIO buffered(&stream, 512, false);
		buffered.WriteAt(0, data, sizeof(data));
		stream.fWriteError = B_IO_ERROR;

		// reading elsewhere must not drop the pending data silently
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_IO_ERROR,
			buffered.ReadAt(1500, readBuffer, sizeof(readBuffer)));
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_IO_ERROR,
			buffered.ReadAt(0, largeBuffer, sizeof(largeBuffer)));

		stream.fWriteError = B_OK;
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		CPPUNIT_ASSERT(memcmp(stream.Data(), data, sizeof(data)) == 0);
	}

	void Seek_End_AddsOffset()
	{
		BufferIOTestStream stream;
		char data[100];
		fill(data, sizeof(data), 'a');
		stream.WriteAt(0, data, sizeof(data));

		BBufferIO buffered(&stream, 512, false);
		CPPUNIT_ASSERT_EQUAL((off_t)100, buffered.Seek(0, SEEK_END));
		CPPUNIT_ASSERT_EQUAL((off_t)90, buffered.Seek(-10, SEEK_END));
		CPPUNIT_ASSERT_EQUAL((off_t)110, buffered.Seek(10, SEEK_END));
		CPPUNIT_ASSERT_EQUAL((off_t)110, buffered.Position());
	}

	void SetSize_Smaller_DropsPendingData()
	{
		BufferIOTestStream stream;
		char data[100];
		fill(data, sizeof(data), 'a');
		{
			BBufferIO buffered(&stream, 512, false);
			buffered.WriteAt(0, data, sizeof(data));
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.SetSize(10));
			CPPUNIT_ASSERT_EQUAL(B_OK, buffered.Flush());
		}

		// the flush must not grow the stream again
		CPPUNIT_ASSERT_EQUAL((size_t)10, stream.Length());
		CPPUNIT_ASSERT(memcmp(stream.Data(), data, 10) == 0);
	}

	void SetSize_Smaller_DropsCachedData()
	{
		BufferIOTestStream stream;
		char data[100];
		fill(data, sizeof(data), 'a');
		stream.WriteAt(0, data, sizeof(data));

		BBufferIO buffered(&stream, 512, false);
		char buffer[10];
		CPPUNIT_ASSERT_EQUAL((ssize_t)10, buffered.ReadAt(0, buffer, 10));
		CPPUNIT_ASSERT_EQUAL(B_OK, buffered.SetSize(20));

		// nothing behind the new end, and a short read across it
		CPPUNIT_ASSERT_EQUAL((ssize_t)0, buffered.ReadAt(50, buffer, 10));
		CPPUNIT_ASSERT_EQUAL((ssize_t)5, buffered.ReadAt(15, buffer, 10));
		CPPUNIT_ASSERT(memcmp(buffer, data + 15, 5) == 0);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(BufferIOTest, getTestSuiteName());
